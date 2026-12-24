// C and C++ source as tokens: the scanner (translation phases 1 to 3), the preprocessor (phase 4)
// and `forge tokens`. Nothing here compiles: `--reference` runs the pinned clang's preprocessor,
// and a gcc outside the repository is asked which directories it searches (`askGcc`).
#include "forge.h"

#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <thread>

namespace {

// The canonical spelling of each Punctuator, by its value.
constexpr std::string_view punctuatorSpellings[] = { "", "{", "}", "[", "]", "(", ")", ";", ":", "...", "?", "::", ".", ".*",
                                                     "->", "->*", "~", "!", "+", "-", "*", "/", "%", "^", "&", "|", "=", "+=",
                                                     "-=", "*=", "/=", "%=", "^=", "&=", "|=", "==", "!=", "<", ">", "<=", ">=",
                                                     "<=>", "&&", "||", "<<", "<<=", ">>", ">>=", "++", "--", ",", "#", "##" };
static_assert(std::size(punctuatorSpellings) == static_cast<std::size_t>(Punctuator::hashHash) + 1);

// The digraphs, numbered after the punctuators in this order.
struct Digraph {
    std::string_view text;
    Punctuator punctuator;
};
constexpr Digraph digraphs[] = { { "<%", Punctuator::leftBrace }, { "%>", Punctuator::rightBrace }, { "<:", Punctuator::leftBracket }, { ":>", Punctuator::rightBracket }, { "%:", Punctuator::hash }, { "%:%:", Punctuator::hashHash } };
constexpr std::uint32_t firstDigraph = static_cast<std::uint32_t>(std::size(punctuatorSpellings));

// A word the scanner knows: a keyword of C, of C++ or of both, an alternative token of C++ (in C
// those are macros of <iso646.h>, so names), or a literal.
struct Word {
    std::string_view text;
    std::uint8_t keywordIn = 0; // inC, inCxx or both
    Punctuator alternative = Punctuator::none;
    LiteralClass literal = LiteralClass::none;
};
constexpr std::uint8_t inC = 1;
constexpr std::uint8_t inCxx = 2;
constexpr std::uint8_t inBoth = inC | inCxx;

// Numbered after the digraphs in this order. The keywords are those of C++23 and C23: a C23 keyword
// that an earlier C has as a macro of a standard header (`bool`, `alignas`, `static_assert`,
// `thread_local`) means the same either way, and no header is read to tell.
constexpr Word words[] = {
    { "alignas", inBoth }, { "alignof", inBoth }, { "asm", inCxx }, { "auto", inBoth }, { "bool", inBoth }, { "break", inBoth }, { "case", inBoth }, { "catch", inCxx }, { "char", inBoth }, { "char8_t", inCxx }, { "char16_t", inCxx }, { "char32_t", inCxx }, { "class", inCxx }, { "co_await", inCxx }, { "co_return", inCxx }, { "co_yield", inCxx }, { "concept", inCxx }, { "const", inBoth }, { "consteval", inCxx }, { "constexpr", inBoth }, { "constinit", inCxx }, { "const_cast", inCxx }, { "continue", inBoth }, { "decltype", inCxx }, { "default", inBoth }, { "delete", inCxx }, { "do", inBoth }, { "double", inBoth }, { "dynamic_cast", inCxx }, { "else", inBoth }, { "enum", inBoth }, { "explicit", inCxx }, { "export", inCxx }, { "extern", inBoth }, { "float", inBoth }, { "for", inBoth }, { "friend", inCxx }, { "goto", inBoth }, { "if", inBoth }, { "inline", inBoth }, { "int", inBoth }, { "long", inBoth }, { "mutable", inCxx }, { "namespace", inCxx }, { "new", inCxx }, { "noexcept", inCxx }, { "operator", inCxx }, { "private", inCxx }, { "protected", inCxx }, { "public", inCxx }, { "register", inBoth }, { "reinterpret_cast", inCxx }, { "requires", inCxx }, { "restrict", inC }, { "return", inBoth }, { "short", inBoth }, { "signed", inBoth }, { "sizeof", inBoth }, { "static", inBoth }, { "static_assert", inBoth }, { "static_cast", inCxx }, { "struct", inBoth }, { "switch", inBoth }, { "template", inCxx }, { "this", inCxx }, { "thread_local", inBoth }, { "throw", inCxx }, { "try", inCxx }, { "typedef", inBoth }, { "typeid", inCxx }, { "typename", inCxx }, { "typeof", inC }, { "typeof_unqual", inC }, { "union", inBoth }, { "unsigned", inBoth }, { "using", inCxx }, { "virtual", inCxx }, { "void", inBoth }, { "volatile", inBoth }, { "wchar_t", inCxx }, { "while", inBoth }, { "_Alignas", inC }, { "_Alignof", inC }, { "_Atomic", inC }, { "_BitInt", inC }, { "_Bool", inC }, { "_Complex", inC }, { "_Decimal128", inC }, { "_Decimal32", inC }, { "_Decimal64", inC }, { "_Generic", inC }, { "_Imaginary", inC }, { "_Noreturn", inC }, { "_Static_assert", inC }, { "_Thread_local", inC }, { "and", 0, Punctuator::ampAmp }, { "and_eq", 0, Punctuator::ampEqual }, { "bitand", 0, Punctuator::amp }, { "bitor", 0, Punctuator::pipe }, { "compl", 0, Punctuator::tilde }, { "not", 0, Punctuator::exclaim }, { "not_eq", 0, Punctuator::exclaimEqual }, { "or", 0, Punctuator::pipePipe }, { "or_eq", 0, Punctuator::pipeEqual }, { "xor", 0, Punctuator::caret }, { "xor_eq", 0, Punctuator::caretEqual }, { "true", 0, Punctuator::none, LiteralClass::trueValue }, { "false", 0, Punctuator::none, LiteralClass::falseValue }, { "nullptr", 0, Punctuator::none, LiteralClass::null }, { "NULL", 0, Punctuator::none, LiteralClass::null }
};
constexpr std::uint32_t firstWord = firstDigraph + static_cast<std::uint32_t>(std::size(digraphs));

bool isDecimalDigit(char c)
{
    return c >= '0' && c <= '9';
}

// An ASCII byte an identifier starts with: a letter, `_` or `$` (which clang, gcc and MSVC all
// take). What a character beyond ASCII may do is `isIdentifierCharacter`'s to say.
bool isIdentifierStart(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

bool isIdentifierByte(char c)
{
    return isIdentifierStart(c) || isDecimalDigit(c);
}

// The value of c as a digit in base (2, 8, 10 or 16), or -1.
int digitValue(char c, int base)
{
    const int value = isDecimalDigit(c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                : c >= 'A' && c <= 'F'   ? c - 'A' + 10
                                                                         : 99;
    return value < base ? value : -1;
}

// Whether text is lower but for the case of its ASCII letters. lower: in lower case.
bool sameIgnoringCase(std::string_view text, std::string_view lower)
{
    return text.size() == lower.size() &&
           std::equal(text.begin(), text.end(), lower.begin(), [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; });
}

// What a dialect has that decides where a token ends. Each is what clang 23.1.1 does, read off its
// tokens for the same lines under every standard (the `lexedAs` cases of fixtures/tokens).
bool cxxFrom(const SourceMode& mode, std::uint32_t standard)
{
    return !mode.c && mode.standard >= standard;
}
bool cFrom(const SourceMode& mode, std::uint32_t standard)
{
    return mode.c && mode.standard >= standard;
}
// `//` comments and digraphs: not in the strict C of 1990; digraphs came with its 1994 amendment.
bool hasLineComments(const SourceMode& mode)
{
    return !mode.c || mode.gnu || mode.standard >= 199901;
}
bool hasDigraphs(const SourceMode& mode)
{
    return !mode.c || mode.gnu || mode.standard >= 199409;
}
// `R"(...)"`: C++11, and gcc's C from C99 on.
bool hasRawStrings(const SourceMode& mode)
{
    return cxxFrom(mode, 201103) || (mode.gnu && cFrom(mode, 199901));
}
// `u8"..."`, `u"..."`, `U"..."`, `u'.'` and `U'.'`: C++11 and C11. `u8'.'`: C++17 and C23.
bool hasUnicodeLiterals(const SourceMode& mode)
{
    return cxxFrom(mode, 201103) || cFrom(mode, 201112);
}
bool hasUtf8Characters(const SourceMode& mode)
{
    return cxxFrom(mode, 201703) || cFrom(mode, 202311);
}
bool hasUserLiterals(const SourceMode& mode)
{
    return cxxFrom(mode, 201103);
}
// `1'000`: C++14 and C23. Before, the quote starts a character literal.
bool hasDigitSeparators(const SourceMode& mode)
{
    return cxxFrom(mode, 201402) || cFrom(mode, 202311);
}

// The lines of unicode.txt under heading, which is written there between brackets.
std::string_view unicodeSection(std::string_view heading)
{
    const std::string_view data(unicodeText, unicodeSize);
    for (std::size_t at = data.find("\n["); at != std::string_view::npos; at = data.find("\n[", at + 1)) {
        const std::string_view rest = data.substr(at + 2);
        if (!rest.starts_with(heading) || !rest.substr(heading.size()).starts_with("]\n"))
            continue;
        const std::size_t begin = at + heading.size() + 4;
        // From the line end before a heading, so that a section without lines is empty.
        return data.substr(begin, std::min(data.find("\n[", begin - 1), data.size() - 1) + 1 - begin);
    }
    return {};
}

// Calls each(line) for the lines of text.
template <typename Each>
void eachLine(std::string_view text, Each each)
{
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        each(text.substr(at, end - at));
        at = end + 1;
    }
}

// The number text spells in hexadecimal, or nothing when it spells none that 32 bits hold.
std::optional<std::uint32_t> hexadecimal(std::string_view text)
{
    std::uint32_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    return !text.empty() && error == std::errc() && end == text.data() + text.size() ? std::optional(value) : std::nullopt;
}

// Whether the character code, one beyond ASCII, can start an identifier of the dialect (start) or
// go on one: the sets clang has, in unicode.txt. C++ and C from C23 share one, C11 and C17 have the
// ranges of C11's Annex D, older C those of C99's.
bool isIdentifierCharacter(std::uint32_t code, const SourceMode& mode, bool start)
{
    struct Range {
        std::uint32_t first = 0;
        std::uint32_t last = 0;
    };
    // By family, then start and continue. Read when the first character beyond ASCII is met.
    static const std::array<std::vector<Range>, 6> sets = [] {
        constexpr std::string_view headings[] = { "start xid", "continue xid", "start c11", "continue c11", "start c99", "continue c99" };
        std::array<std::vector<Range>, 6> read;
        for (std::size_t set = 0; set < 6; ++set)
            eachLine(unicodeSection(headings[set]), [&](std::string_view line) {
                const std::size_t dash = line.find('-');
                const std::uint32_t first = hexadecimal(line.substr(0, dash)).value_or(0);
                read[set].push_back(Range{ first, dash == std::string_view::npos ? first : hexadecimal(line.substr(dash + 1)).value_or(first) });
            });
        return read;
    }();
    const std::size_t family = !mode.c || mode.standard >= 202311 ? 0 : mode.standard >= 201112 ? 1
                                                                                                : 2;
    const std::vector<Range>& ranges = sets[2 * family + (start ? 0 : 1)];
    const auto after = std::upper_bound(ranges.begin(), ranges.end(), code, [](std::uint32_t value, const Range& range) { return value < range.first; });
    return after != ranges.begin() && code <= (after - 1)->last;
}

// The character the Unicode standard names name, a name or an alias spelled exactly as there, as
// clang takes it for `\N{name}`; nothing for a name that is none.
std::optional<std::uint32_t> namedCharacter(std::string_view name)
{
    constexpr std::size_t none = std::string_view::npos;
    // unicode.txt's lines `NAME;CODE`, sorted by name. Read when the first `\N{` is met.
    static const std::vector<std::string_view> lines = [] {
        std::vector<std::string_view> read;
        eachLine(unicodeSection("names"), [&](std::string_view line) { read.push_back(line); });
        return read;
    }();
    const auto found =
        std::lower_bound(lines.begin(), lines.end(), name, [](std::string_view line, std::string_view wanted) { return line.substr(0, line.find(';')) < wanted; });
    if (found != lines.end() && found->size() > name.size() && found->starts_with(name) && (*found)[name.size()] == ';')
        return hexadecimal(found->substr(name.size() + 1));
    // A character of a range is named by the range's prefix and its own code, as `%04X` prints it.
    std::optional<std::uint32_t> ranged;
    eachLine(unicodeSection("ranges"), [&](std::string_view line) {
        const std::size_t first = line.find(';');
        const std::size_t last = line.find(';', first + 1);
        if (first == none || last == none || !name.starts_with(line.substr(0, first)))
            return;
        const std::string_view digits = name.substr(first);
        const std::optional<std::uint32_t> code = hexadecimal(digits);
        const bool canonical = digits.size() >= 4 && (digits.size() == 4 || digits[0] != '0') &&
                               std::none_of(digits.begin(), digits.end(), [](char c) { return c >= 'a' && c <= 'f'; });
        if (code && canonical && *code >= hexadecimal(line.substr(first + 1, last - first - 1)).value_or(1) && *code <= hexadecimal(line.substr(last + 1)).value_or(0))
            ranged = code;
    });
    if (ranged)
        return ranged;
    // A Hangul syllable is named by the sounds it is made of (the Unicode standard's section 3.12):
    // one of 19 leading consonants, one of 21 vowels and one of 28 endings, the first of them none.
    constexpr std::string_view syllable = "HANGUL SYLLABLE ";
    constexpr std::string_view leads[] = { "G", "GG", "N", "D", "DD", "R", "M", "B", "BB", "S", "SS", "", "J", "JJ", "C", "K", "T", "P", "H" };
    constexpr std::string_view vowels[] = { "A", "AE", "YA", "YAE", "EO", "E", "YEO", "YE", "O", "WA", "WAE", "OE", "YO", "U", "WEO", "WE", "WI", "YU", "EU", "YI", "I" };
    constexpr std::string_view ends[] = { "", "G", "GG", "GS", "N", "NJ", "NH", "D", "L", "LG", "LM", "LB", "LS", "LT",
                                          "LP", "LH", "M", "B", "BS", "S", "SS", "NG", "J", "C", "K", "T", "P", "H" };
    if (!name.starts_with(syllable))
        return std::nullopt;
    const std::string_view sounds = name.substr(syllable.size());
    for (std::uint32_t lead = 0; lead < std::size(leads); ++lead) {
        if (!sounds.starts_with(leads[lead]))
            continue;
        for (std::uint32_t vowel = 0; vowel < std::size(vowels); ++vowel) {
            if (!sounds.substr(leads[lead].size()).starts_with(vowels[vowel]))
                continue;
            const std::string_view end = sounds.substr(leads[lead].size() + vowels[vowel].size());
            if (const auto last = std::find(std::begin(ends), std::end(ends), end); last != std::end(ends))
                return 0xAC00 + (lead * 21 + vowel) * 28 + static_cast<std::uint32_t>(last - std::begin(ends));
        }
    }
    return std::nullopt;
}

// The UTF-8 character at `at` of text: its code and its bytes. No bytes when what stands there is
// none: a byte that starts none, a character cut short or written longer than it needs, a
// surrogate, a code beyond U+10FFFF.
struct Decoded {
    std::uint32_t code = 0;
    std::size_t length = 0;
};
Decoded decodeUtf8(std::string_view text, std::size_t at)
{
    const unsigned char lead = static_cast<unsigned char>(text[at]);
    const std::size_t length = lead < 0x80 ? 1 : lead < 0xC2 ? 0
                                             : lead < 0xE0   ? 2
                                             : lead < 0xF0   ? 3
                                             : lead < 0xF5   ? 4
                                                             : 0;
    if (length == 0 || at + length > text.size())
        return {};
    std::uint32_t code = length == 1 ? lead : lead & (0xFFu >> (length + 1));
    for (std::size_t i = 1; i < length; ++i) {
        const unsigned char next = static_cast<unsigned char>(text[at + i]);
        if ((next & 0xC0) != 0x80)
            return {};
        code = (code << 6) | (next & 0x3Fu);
    }
    constexpr std::uint32_t least[] = { 0, 0, 0x80, 0x800, 0x10000 };
    if (code < least[length] || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
        return {};
    return { code, length };
}

// A universal character name at `at` of text, where a backslash stands: `\uXXXX`, `\UXXXXXXXX`,
// `\u{X...}` or `\N{name}`. length: its bytes, 0 when what stands there is none of them (digits
// missing, a brace that does not close). code: the character it names, nothing for a name that
// names none and for digits beyond 32 bits.
struct UniversalName {
    std::size_t length = 0;
    std::optional<std::uint32_t> code;
};
UniversalName universalName(std::string_view text, std::size_t at)
{
    UniversalName name;
    const char kind = at + 1 < text.size() ? text[at + 1] : '\0';
    const std::size_t from = at + 2;
    const bool braced = from < text.size() && text[from] == '{';
    if (kind == 'N' || (kind == 'u' && braced)) {
        const std::size_t close = braced ? text.find_first_of("}\n'\"", from + 1) : std::string_view::npos;
        if (close == std::string_view::npos || text[close] != '}' || close == from + 1)
            return name;
        const std::string_view inside = text.substr(from + 1, close - from - 1);
        if (kind == 'u' && !std::all_of(inside.begin(), inside.end(), [](char c) { return digitValue(c, 16) >= 0; }))
            return name;
        name.length = close + 1 - at;
        name.code = kind == 'N' ? namedCharacter(inside) : hexadecimal(inside.substr(std::min(inside.find_first_not_of('0'), inside.size() - 1)));
        return name;
    }
    const std::size_t digits = kind == 'u' ? 4 : kind == 'U' ? 8
                                                             : 0;
    if (digits == 0 || from + digits > text.size())
        return name;
    const std::string_view written = text.substr(from, digits);
    if (!std::all_of(written.begin(), written.end(), [](char c) { return digitValue(c, 16) >= 0; }))
        return name;
    name.length = 2 + digits;
    name.code = hexadecimal(written);
    return name;
}

// Whether a universal character name may name code in the dialect: a character of Unicode that is
// no surrogate, and in C none below U+00A0 but `$`, `@` and the grave accent (C's 6.4.3).
bool isNameable(std::uint32_t code, const SourceMode& mode)
{
    if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
        return false;
    return !mode.c || code >= 0xA0 || code == 0x24 || code == 0x40 || code == 0x60;
}

// The value of digits, which are of base and may hold separators, or nothing beyond 64 bits or with
// a digit the base lacks.
std::optional<std::uint64_t> digitsValue(std::string_view digits, int base)
{
    // Without the zeros in front and the separators: 64 digits hold any 64-bit value in base 2.
    char plain[64];
    std::size_t count = 0;
    for (char c : digits) {
        if (c == '\'' || (count == 0 && c == '0'))
            continue;
        if (count == sizeof plain)
            return std::nullopt;
        plain[count++] = c;
    }
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(plain, plain + count, value, base);
    return count == 0 || (error == std::errc() && end == plain + count) ? std::optional(value) : std::nullopt;
}

// Whether suffix is one the standard library defines, which alone may do without a `_` in front:
// those of <chrono> and <complex> from C++14, `d` and `y` from C++20, and after a string `sv` too.
// clang takes exactly these (the `numerals` cases).
bool isLibrarySuffix(std::string_view suffix, const SourceMode& mode, bool afterString)
{
    constexpr std::string_view since14[] = { "h", "min", "s", "ms", "us", "ns", "il", "i", "if" };
    if (!cxxFrom(mode, 201402))
        return false;
    if (std::find(std::begin(since14), std::end(since14), suffix) != std::end(since14) || (afterString && suffix == "sv"))
        return true;
    return cxxFrom(mode, 202002) && (suffix == "d" || suffix == "y");
}

// Whether suffix is one the languages build in, for a floating literal (floating) or an integer:
// `u`, `l`, `ll` in one case, C++'s `z`, C's `wb`, `f`, `f16`, gcc's `q`, `i` and `j`, and with
// Microsoft's extensions `i8` to `i64`, each once and in the combinations clang 23.1.1 takes (the
// `numerals` cases; `f32`, `bf16` and `df` it does not take for the targets it was asked about).
// isUnsigned: set when the suffix has `u`.
bool isBuiltInSuffix(std::string_view suffix, bool floating, const SourceMode& mode, bool& isUnsigned)
{
    bool u = false, l = false, z = false, bits = false, f = false, q = false, imaginary = false, sized = false;
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        const char c = suffix[i];
        const char next = i + 1 < suffix.size() ? suffix[i + 1] : '\0';
        switch (c) {
        case 'u':
        case 'U':
            if (floating || u)
                return false;
            u = true;
            break;
        case 'l':
        case 'L':
            if (l || z || bits || f || q || sized)
                return false;
            l = true;
            if (next == c) {
                if (floating)
                    return false;
                ++i;
            }
            break;
        case 'z':
        case 'Z':
            if (floating || mode.c || l || z || bits || sized)
                return false;
            z = true;
            break;
        case 'w':
        case 'W':
            if (floating || !mode.c || l || z || bits || sized || next != (c == 'w' ? 'b' : 'B'))
                return false;
            bits = true;
            ++i;
            break;
        case 'f':
        case 'F':
            if (!floating || f || l || q)
                return false;
            f = true;
            if (suffix.substr(i + 1).starts_with("16"))
                i += 2;
            break;
        case 'q':
        case 'Q':
            if (!floating || f || l || q)
                return false;
            q = true;
            break;
        case 'i':
        case 'I':
            if (mode.microsoft && !floating && !l && !z && !bits && !sized) {
                for (std::string_view width : { "8", "16", "32", "64" })
                    if (!sized && suffix.substr(i + 1).starts_with(width)) {
                        sized = true;
                        i += width.size();
                    }
                if (sized)
                    break;
            }
            [[fallthrough]];
        case 'j':
        case 'J':
            if (imaginary)
                return false;
            imaginary = true;
            break;
        default: return false;
        }
    }
    isUnsigned = u;
    return true;
}

// What a preprocessing number is. literal: its class, none when it is no integer or floating
// literal. isUnsigned: its suffix has `u`. value: an integer's value. suffixLength: the bytes of
// its suffix, the end of the spelling. userSuffix: the suffix is not one the languages define, so
// it is a user-defined literal's.
struct Number {
    LiteralClass literal = LiteralClass::none;
    bool isUnsigned = false;
    bool userSuffix = false;
    std::uint64_t value = 0;
    std::size_t suffixLength = 0;
};

// Reads s, a preprocessing number, as a literal of the dialect, as clang 23.1.1 does (the
// `numerals` cases). No literal: an integer beyond 64 bits, a digit its base lacks (`08`, `0b12`),
// a prefix without digits, a separator that does not stand between two digits, a hexadecimal
// fraction without an exponent, an exponent without digits, a suffix that is neither built in nor,
// from C++11, a user's (`_x`, but not `__x`) or the library's. Whether a floating literal is zero
// or one is decided on its digits, exactly: a conversion would round `1.00000000000000000001` to
// one.
Number parseNumber(std::string_view s, const SourceMode& mode)
{
    Number number;
    int base = 10;
    std::size_t at = 0;
    const char second = s.size() > 1 && s[0] == '0' ? static_cast<char>(s[1] | 0x20) : '\0';
    if (second == 'x' || second == 'b' || second == 'o')
        base = second == 'x' ? 16 : second == 'b' ? 2
                                                  : 8,
        at = 2;
    const std::size_t first = at;
    // The mantissa: how many digits, how many of them not zero, and the first of those with the
    // number of digits before it.
    std::size_t count = 0, nonZero = 0, loneIndex = 0;
    int lone = 0;
    bool misplaced = false; // a separator stands where no two digits have it between them
    // Passes the digits of radix at `at`, with their separators.
    auto digits = [&](int radix, bool mantissa) {
        const std::size_t begin = at;
        for (; at < s.size() && (s[at] == '\'' || digitValue(s[at], radix) >= 0); ++at) {
            if (s[at] == '\'') {
                misplaced = misplaced || at == begin || s[at - 1] == '\'' || at + 1 == s.size() || digitValue(s[at + 1], radix) < 0;
            } else if (mantissa) {
                if (s[at] != '0' && nonZero++ == 0)
                    lone = digitValue(s[at], radix), loneIndex = count;
                ++count;
            }
        }
        return at - begin;
    };
    digits(base, true);
    const std::size_t integerEnd = at;
    const std::size_t integerDigits = count;
    bool point = false, exponent = false;
    // The exponent, kept within 2^40: a mantissa is shorter than 2^32 digits, so one beyond that
    // cannot bring the value to one, and the sum below cannot overflow.
    long long power = 0;
    if ((base == 10 || base == 16) && at < s.size() && s[at] == '.') {
        point = true;
        ++at;
        digits(base, true);
    }
    if (at < s.size() && (base == 16 ? s[at] == 'p' || s[at] == 'P' : base == 10 && (s[at] == 'e' || s[at] == 'E'))) {
        exponent = true;
        ++at;
        const bool negative = at < s.size() && s[at] == '-';
        if (at < s.size() && (s[at] == '+' || s[at] == '-'))
            ++at;
        const std::size_t digit = at;
        if (digits(10, false) == 0)
            return number;
        power = static_cast<long long>(std::min<std::uint64_t>(digitsValue(s.substr(digit, at - digit), 10).value_or(1ULL << 40), 1ULL << 40));
        if (negative)
            power = -power;
    }
    const std::string_view suffix = s.substr(at);
    if (count == 0 || misplaced || (base == 16 && point && !exponent))
        return number;
    const bool floating = point || exponent;
    if (!isBuiltInSuffix(suffix, floating, mode, number.isUnsigned)) {
        // A user's suffix is an identifier; one beyond ASCII starts with whatever byte it likes.
        const bool identifier = isIdentifierStart(suffix[0]) || static_cast<unsigned char>(suffix[0]) >= 0x80 || suffix[0] == '\\';
        if (!hasUserLiterals(mode) || !identifier || suffix.starts_with("__") || suffix.find_first_of(".+-'") != std::string_view::npos ||
            (suffix[0] != '_' && isIdentifierStart(suffix[0]) && !isLibrarySuffix(suffix, mode, false)))
            return number;
        number.userSuffix = true;
    }
    number.suffixLength = suffix.size();
    if (floating) {
        // With one digit that is not zero, d, standing `place` digits before the point, the value
        // is d * base^place * (10 or 2)^power: one when d is 1 and the exponents cancel, or in
        // hexadecimal when d is a power of two whose bits cancel them.
        const long long place = static_cast<long long>(integerDigits) - 1 - static_cast<long long>(loneIndex);
        const bool one = nonZero == 1 && (base == 10 ? lone == 1 && place + power == 0
                                                     : std::has_single_bit(static_cast<unsigned>(lone)) &&
                                                           4 * place + std::countr_zero(static_cast<unsigned>(lone)) + power == 0);
        number.literal = nonZero == 0 ? LiteralClass::floatZero : one ? LiteralClass::floatOne
                                                                      : LiteralClass::floating;
        return number;
    }
    // A decimal integer that starts with 0 is octal, whose digits end at 7.
    if (base == 10 && s[first] == '0' && integerDigits > 1)
        base = 8;
    const std::optional<std::uint64_t> value = digitsValue(s.substr(first, integerEnd - first), base);
    if (!value)
        return number;
    number.value = *value;
    number.literal = number.value == 0 ? LiteralClass::zero : number.value == 1 ? LiteralClass::one
                                                                                : LiteralClass::integer;
    return number;
}

// How a character or string literal is encoded, by its prefix: none, `u8`, `u`, `U` or `L`.
enum class Encoding : std::uint8_t { plain,
                                     utf8,
                                     utf16,
                                     utf32,
                                     wide };

// The encoding of the literal spelled text, which starts with its prefix.
Encoding encodingOf(std::string_view text)
{
    return text.starts_with("u8") ? Encoding::utf8 : text.starts_with('u') ? Encoding::utf16
                                                 : text.starts_with('U')   ? Encoding::utf32
                                                 : text.starts_with('L')   ? Encoding::wide
                                                                           : Encoding::plain;
}

// The code of the character a simple escape `\c` stands for (`\e` is GNU's escape character), -1
// for a c after which a backslash makes no simple escape.
int simpleEscape(char c)
{
    constexpr std::string_view simple = "ntrabfv\\'\"?eE";
    constexpr char codes[] = { '\n', '\t', '\r', '\a', '\b', '\f', '\v', '\\', '\'', '"', '?', 27, 27 };
    const std::size_t found = simple.find(c);
    return found != std::string_view::npos ? codes[found] : -1;
}

// What stands between the quotes of a character or string literal that is not raw, read as clang
// 23.1.1 reads it (the `characters` cases). valid: every escape is one, has its digits and its
// closing brace, names a character there is, and gives a value the literal's element holds; a
// character literal has one character, or without a prefix up to several of one byte each, of which
// clang keeps the last four. code: a character literal's value, each character a byte of it when
// there are several (`'ab'` is 0x6162). An escape of no meaning is its own character, as in clang
// (`\q`). body: between the quotes. character: of a character literal, each of whose characters
// must fit one element; a string holds any character, as several elements.
struct Elements {
    bool valid = true;
    std::uint64_t code = 0;
};
Elements literalElements(std::string_view body, Encoding encoding, bool character, const SourceMode& mode)
{
    Elements elements;
    const unsigned bits = encoding == Encoding::utf16 ? 16 : encoding == Encoding::utf32 ? 32
                                                         : encoding == Encoding::wide    ? mode.wideBits
                                                                                         : 8;
    const std::uint64_t most = (std::uint64_t{ 1 } << bits) - 1;
    // The last character one element of a character literal holds: a byte of UTF-8 is ASCII.
    const std::uint32_t lastCharacter = bits == 8 ? 0x7F : bits == 16 ? 0xFFFF
                                                                      : 0x10FFFF;
    std::size_t count = 0;
    bool wideElement = false; // some character of the literal is more than a byte
    for (std::size_t at = 0; at < body.size(); ++count) {
        std::uint64_t element = 0;
        bool isCharacter = false; // a character of Unicode, not a number an escape gives
        const unsigned char lead = static_cast<unsigned char>(body[at]);
        const char escape = lead == '\\' && at + 1 < body.size() ? body[at + 1] : '\0';
        if (lead == '\\' && (escape == 'u' || escape == 'U' || escape == 'N')) {
            const UniversalName name = universalName(body, at);
            if (name.length == 0 || !name.code || !isNameable(*name.code, mode))
                elements.valid = false;
            element = name.code.value_or(0);
            isCharacter = true;
            at += std::max<std::size_t>(name.length, 2);
        } else if (lead == '\\' && (escape == 'x' || (escape == 'o' && at + 2 < body.size() && body[at + 2] == '{') || digitValue(escape, 8) >= 0)) {
            // A number: `\x` and hexadecimal digits, up to three octal digits, or either between
            // braces. One beyond 64 bits is beyond every element.
            const int base = escape == 'x' ? 16 : 8;
            std::size_t digit = at + (digitValue(escape, 8) >= 0 ? 1 : 2);
            const bool braced = digit < body.size() && body[digit] == '{';
            digit += braced;
            std::size_t end = digit;
            const std::size_t longest = !braced && base == 8 ? 3 : body.size();
            bool beyond = false;
            for (; end < body.size() && end - digit < longest && digitValue(body[end], base) >= 0; ++end) {
                beyond = beyond || (element >> 60) != 0;
                element = element * static_cast<std::uint64_t>(base) + static_cast<std::uint64_t>(digitValue(body[end], base));
            }
            const bool closed = !braced || (end < body.size() && body[end] == '}');
            if (end == digit || !closed || beyond || element > most)
                elements.valid = false;
            at = end + (braced && closed);
        } else if (lead == '\\' && at + 1 < body.size() && static_cast<unsigned char>(escape) < 0x80) {
            const int code = simpleEscape(escape);
            element = static_cast<std::uint64_t>(code >= 0 ? code : escape);
            at += 2;
        } else if (lead == '\\') {
            // Before a character beyond ASCII, or at the body's end: the backslash is itself.
            element = lead;
            ++at;
        } else if (lead < 0x80) {
            element = lead;
            ++at;
        } else if (const Decoded decoded = decodeUtf8(body, at); decoded.length != 0) {
            element = decoded.code;
            isCharacter = true;
            at += decoded.length;
        } else {
            // Bytes that are no UTF-8: clang warns in a string and refuses a character literal.
            elements.valid = elements.valid && !character;
            element = lead;
            ++at;
        }
        if (character && isCharacter && element > lastCharacter)
            elements.valid = false;
        wideElement = wideElement || element > 0xFF;
        elements.code = count == 0 ? element : ((elements.code << 8) | (element & 0xFF)) & 0xFFFFFFFFu;
    }
    if (character && (count == 0 || (count > 1 && (encoding != Encoding::plain || wideElement))))
        elements.valid = false;
    return elements;
}

// The punctuator text starts with: its length, which one, and its spelling's id. Length 0 when text
// starts with none. C lacks `.*`, `->*` and `<=>`, and has `::` as clang has it there, in every
// standard.
struct PunctuatorMatch {
    std::size_t length = 0;
    Punctuator punctuator = Punctuator::none;
    std::uint32_t spelling = 0;
};
PunctuatorMatch matchPunctuator(std::string_view text, const SourceMode& mode)
{
    auto plain = [](std::size_t length, Punctuator punctuator) { return PunctuatorMatch{ length, punctuator, static_cast<std::uint32_t>(punctuator) }; };
    auto digraph = [](std::size_t index) { return PunctuatorMatch{ digraphs[index].text.size(), digraphs[index].punctuator, firstDigraph + static_cast<std::uint32_t>(index) }; };
    const bool c = mode.c;
    const bool two = hasDigraphs(mode);
    const char second = text.size() > 1 ? text[1] : '\0';
    const char third = text.size() > 2 ? text[2] : '\0';
    switch (text[0]) {
    case '{': return plain(1, Punctuator::leftBrace);
    case '}': return plain(1, Punctuator::rightBrace);
    case '[': return plain(1, Punctuator::leftBracket);
    case ']': return plain(1, Punctuator::rightBracket);
    case '(': return plain(1, Punctuator::leftParen);
    case ')': return plain(1, Punctuator::rightParen);
    case ';': return plain(1, Punctuator::semicolon);
    case '?': return plain(1, Punctuator::question);
    case '~': return plain(1, Punctuator::tilde);
    case ',': return plain(1, Punctuator::comma);
    case ':':
        if (second == ':')
            return plain(2, Punctuator::colonColon);
        return second == '>' && two ? digraph(3) : plain(1, Punctuator::colon);
    case '.':
        if (second == '.' && third == '.')
            return plain(3, Punctuator::ellipsis);
        return second == '*' && !c ? plain(2, Punctuator::dotStar) : plain(1, Punctuator::dot);
    case '-':
        if (second == '>')
            return third == '*' && !c ? plain(3, Punctuator::arrowStar) : plain(2, Punctuator::arrow);
        return second == '-' ? plain(2, Punctuator::minusMinus) : second == '=' ? plain(2, Punctuator::minusEqual)
                                                                                : plain(1, Punctuator::minus);
    case '+': return second == '+' ? plain(2, Punctuator::plusPlus) : second == '=' ? plain(2, Punctuator::plusEqual)
                                                                                    : plain(1, Punctuator::plus);
    case '!': return second == '=' ? plain(2, Punctuator::exclaimEqual) : plain(1, Punctuator::exclaim);
    case '*': return second == '=' ? plain(2, Punctuator::starEqual) : plain(1, Punctuator::star);
    case '/': return second == '=' ? plain(2, Punctuator::slashEqual) : plain(1, Punctuator::slash);
    case '^': return second == '=' ? plain(2, Punctuator::caretEqual) : plain(1, Punctuator::caret);
    case '=': return second == '=' ? plain(2, Punctuator::equalEqual) : plain(1, Punctuator::equal);
    case '&': return second == '&' ? plain(2, Punctuator::ampAmp) : second == '=' ? plain(2, Punctuator::ampEqual)
                                                                                  : plain(1, Punctuator::amp);
    case '|': return second == '|' ? plain(2, Punctuator::pipePipe) : second == '=' ? plain(2, Punctuator::pipeEqual)
                                                                                    : plain(1, Punctuator::pipe);
    case '%':
        if (second == ':' && two)
            return third == '%' && text.size() > 3 && text[3] == ':' ? digraph(5) : digraph(4);
        return second == '>' && two ? digraph(1) : second == '=' ? plain(2, Punctuator::percentEqual)
                                                                 : plain(1, Punctuator::percent);
    case '<':
        if (second == '<')
            return third == '=' ? plain(3, Punctuator::lessLessEqual) : plain(2, Punctuator::lessLess);
        if (second == '=')
            return third == '>' && cxxFrom(mode, 202002) ? plain(3, Punctuator::spaceship) : plain(2, Punctuator::lessEqual);
        // From C++11 `<::` is `<` and `::` unless `:` or `>` follows, so that `a<::b>` needs no
        // space; before, and in C, it is `<:` and `:`.
        if (second == ':' && two && (!cxxFrom(mode, 201103) || third != ':' || (text.size() > 3 && (text[3] == ':' || text[3] == '>'))))
            return digraph(2);
        return second == '%' && two ? digraph(0) : plain(1, Punctuator::less);
    case '>':
        if (second == '>')
            return third == '=' ? plain(3, Punctuator::greaterGreaterEqual) : plain(2, Punctuator::greaterGreater);
        return second == '=' ? plain(2, Punctuator::greaterEqual) : plain(1, Punctuator::greater);
    case '#': return second == '#' ? plain(2, Punctuator::hashHash) : plain(1, Punctuator::hash);
    default:  return {};
    }
}

// Where the `(` that ends the delimiter of a raw string stands in text, whose opening quote is at
// quote; none when the delimiter is longer than 16 characters or holds one the language does not
// allow there (a space, a parenthesis, a backslash, a line end).
std::size_t rawDelimiterEnd(std::string_view text, std::size_t quote)
{
    constexpr std::string_view allowed = "_{}[]#<>%:;.?*+-/^&|~!=,\"'$@`";
    std::size_t paren = quote + 1;
    while (paren < text.size() && paren - quote <= 16 && (isIdentifierByte(text[paren]) || allowed.find(text[paren]) != std::string_view::npos))
        ++paren;
    return paren < text.size() && text[paren] == '(' ? paren : std::string_view::npos;
}

} // namespace

bool hasSourceExtension(std::string_view path)
{
    constexpr std::string_view extensions[] = { ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl" };
    const std::size_t dot = path.rfind('.');
    return dot != std::string_view::npos &&
           std::any_of(std::begin(extensions), std::end(extensions), [&](std::string_view extension) { return sameIgnoringCase(path.substr(dot), extension); });
}

bool isCSource(std::string_view path)
{
    return path.size() > 1 && path[path.size() - 2] == '.' && (path.back() == 'c' || path.back() == 'C');
}

// The target of a unit whose command names none: the one forge was built for, as predefines.txt
// names it.
#if defined(_WIN32) && defined(_M_ARM64)
constexpr std::string_view hostTarget = "aarch64-pc-windows-msvc";
#elif defined(_WIN32)
constexpr std::string_view hostTarget = "x86_64-pc-windows-msvc";
#elif defined(__APPLE__) && defined(__aarch64__)
constexpr std::string_view hostTarget = "arm64-apple-darwin";
#elif defined(__APPLE__)
constexpr std::string_view hostTarget = "x86_64-apple-darwin";
#elif defined(__aarch64__)
constexpr std::string_view hostTarget = "aarch64-unknown-linux-gnu";
#else
constexpr std::string_view hostTarget = "x86_64-unknown-linux-gnu";
#endif

// The C++ standard library of a unit, as `SourceMode` says it: none for C, the one -stdlib asks
// for, else Microsoft's for a cl-style command, else the target's as clang chooses it: libc++ for
// Darwin and Apple's other systems, FreeBSD, Android and OpenBSD, Microsoft's for Windows with
// Microsoft's environment (`windows`, `windows-msvc`), libstdc++ for any other. c: the unit is C.
// cl: its command is cl-style. target: its --target as written, `hostTarget` without one. stdlib:
// the value of its -stdlib, empty for none. Returns no library for an -stdlib that clang does not
// take.
std::optional<SourceLibrary> libraryOf(bool c, bool cl, std::string_view target, std::string_view stdlib)
{
    if (c)
        return SourceLibrary::none;
    if (stdlib == "libc++")
        return SourceLibrary::libcxx;
    if (stdlib == "libstdc++")
        return SourceLibrary::libstdcxx;
    if (!stdlib.empty() && stdlib != "platform")
        return std::nullopt;
    const std::size_t windows = target.find("-windows");
    const std::string_view environment = windows == std::string_view::npos ? std::string_view() : target.substr(windows + 8);
    if (cl || (windows != std::string_view::npos && (environment.empty() || environment.starts_with("-msvc"))))
        return SourceLibrary::microsoftStl;
    for (const std::string_view system : { "-apple-", "darwin", "macos", "freebsd", "android", "openbsd" })
        if (target.find(system) != std::string_view::npos)
            return SourceLibrary::libcxx;
    return SourceLibrary::libstdcxx;
}

SourceMode newestMode(bool c)
{
    return SourceMode{ .c = c, .library = *libraryOf(c, false, hostTarget, {}), .standard = c ? 202311u : 202302u };
}

// What a place of SourceNames holds when no id does.
constexpr std::uint32_t freePlace = 0xFFFFFFFFu;

SourceNames::SourceNames()
    : places(std::size_t{ 1 } << 12, freePlace)
{
    for (std::string_view spelling : punctuatorSpellings)
        id(spelling);
    for (const Digraph& digraph : digraphs)
        id(digraph.text);
    for (const Word& word : words)
        id(word.text);
}

std::uint32_t SourceNames::id(std::string_view spelling)
{
    const std::uint64_t full = TextHash{}(spelling);
    const std::uint32_t hash = static_cast<std::uint32_t>(full ^ (full >> 32));
    std::size_t at = hash & (places.size() - 1);
    for (; places[at] != freePlace; at = (at + 1) & (places.size() - 1))
        if (hashes[places[at]] == hash && texts[places[at]] == spelling)
            return places[at];
    // The bytes go to blocks that never move, so the views in texts stay valid. A long spelling (a
    // raw string holding a fixture) gets a block of its own, put before the open one.
    constexpr std::size_t blockSize = 1 << 16;
    char* place = nullptr;
    if (spelling.size() > blockSize / 4) {
        blocks.push_back(std::make_unique<char[]>(spelling.size()));
        place = blocks.back().get();
        if (blocks.size() > 1)
            std::swap(blocks.back(), blocks[blocks.size() - 2]);
        else
            blockUsed = blockSize;
    } else {
        if (blocks.empty() || blockSize - blockUsed < spelling.size()) {
            blocks.push_back(std::make_unique<char[]>(blockSize));
            blockUsed = 0;
        }
        place = blocks.back().get() + blockUsed;
        blockUsed += spelling.size();
    }
    std::memcpy(place, spelling.data(), spelling.size());
    const std::string_view kept(place, spelling.size());
    const std::uint32_t number = static_cast<std::uint32_t>(texts.size());
    texts.push_back(kept);
    hashes.push_back(hash);
    places[at] = number;
    // Half full: twice the places, each id put again by the hash kept for it.
    if (texts.size() * 2 > places.size()) {
        places.assign(places.size() * 2, freePlace);
        for (std::uint32_t id = 0; id < texts.size(); ++id) {
            std::size_t again = hashes[id] & (places.size() - 1);
            while (places[again] != freePlace)
                again = (again + 1) & (places.size() - 1);
            places[again] = id;
        }
    }
    return number;
}

void lexSource(std::string_view original, std::uint32_t file, const SourceMode& mode, SourceNames& names, std::vector<SourceToken>& tokens)
{
    constexpr std::size_t none = std::string_view::npos;
    const bool c = mode.c;
    // Phase 2: each backslash that only blanks stand between it and a line end goes, with them and
    // the line end (clang and gcc take the blanks, which the standards did not before C++23). A cut
    // is where one stood, as an offset in the joined text, with the bytes gone up to and with it: a
    // token's offset in the original is its offset there plus those of the last cut at or before
    // it.
    struct Cut {
        std::size_t at = 0;
        std::size_t removed = 0;
    };
    std::string joined;
    std::vector<Cut> cuts;
    std::string_view text = original;
    for (std::size_t from = 0, removed = 0, slash = original.find('\\');; slash = original.find('\\', slash + 1)) {
        if (slash == none) {
            if (!cuts.empty()) {
                joined.append(original, from);
                text = joined;
            }
            break;
        }
        std::size_t end = slash + 1;
        while (end < original.size() && (original[end] == ' ' || original[end] == '\t' || original[end] == '\v' || original[end] == '\f'))
            ++end;
        if (end == original.size() || original[end] != '\n')
            continue;
        joined.append(original, from, slash - from);
        removed += end + 1 - slash;
        cuts.push_back(Cut{ joined.size(), removed });
        from = end + 1;
        slash = end;
    }
    std::size_t cut = 0; // the cuts at or before the scan's place
    auto removedBefore = [&](std::size_t index) { return index == 0 ? 0 : cuts[index - 1].removed; };
    auto origin = [&](std::size_t at) {
        while (cut < cuts.size() && cuts[cut].at <= at)
            ++cut;
        return at + removedBefore(cut);
    };

    const std::size_t size = text.size();
    std::size_t at = 0;
    std::uint8_t pending = tokenLineStart; // the flags of the next token
    // 1 after the `#` that starts a line, 2 after `include` there: a header name follows. On the
    // line of an `#if` or `#elif`, 3 after a word that asks for a file and 4 after its `(`: a
    // header name in angle brackets may follow. A macro's body has none: a parameter may stand in
    // it.
    int directive = 0;
    bool conditionLine = false;
    // From C++20: 1 after `export` at a line's start, 2 after `import` there or after that
    // `export`: a header name may follow, as after `#include`.
    int import = 0;
    // From C++20: where among the tokens the word `import` or `module` stands that starts its line,
    // alone or after `export`, until the token after it is read: the word is then a keyword when
    // that token stands on its line and is a word or a `:`, or after `import` a header's name or a
    // `<`, or after `module` a `;`. So clang's lexer has them (23.1.1, measured line by line:
    // `import x;` `import :p;` `module;` are keywords, `import = 3;` `import (x);` `import;`
    // `module = 1;` and an `import` a macro gave are names).
    std::size_t moduleWord = none;
    auto settleModuleWord = [&] {
        if (moduleWord != none && moduleWord + 1 < tokens.size()) {
            const SourceToken& after = tokens[moduleWord + 1];
            const bool isImport = names.text(tokens[moduleWord].spelling) == "import";
            if ((after.flags & tokenWord) || after.punctuator == Punctuator::colon ||
                (isImport ? after.kind == TokenKind::header || after.punctuator == Punctuator::less : after.punctuator == Punctuator::semicolon))
                tokens[moduleWord].kind = TokenKind::keyword;
        }
        moduleWord = none;
    };
    std::string built; // a spelling that is not the text's own bytes

    // Appends the token text[start, end) and returns it for its kind's fields.
    auto push = [&](std::size_t start, std::size_t end, TokenKind kind, std::uint32_t spelling) -> SourceToken& {
        // The token before this one has its fields now.
        if (moduleWord != none && moduleWord + 1 < tokens.size())
            settleModuleWord();
        SourceToken token;
        token.spelling = spelling;
        token.file = file;
        token.offset = static_cast<std::uint32_t>(origin(start));
        token.kind = kind;
        token.flags = pending;
        if (cut < cuts.size() && cuts[cut].at < end)
            token.flags |= tokenSpliced;
        pending = 0;
        at = end;
        tokens.push_back(token);
        return tokens.back();
    };
    // The bytes at `from` that an identifier can start with (start) or go on with, 0 for none: an
    // ASCII letter, digit, `_` or `$`, a character beyond ASCII that the dialect's identifiers
    // hold, or a universal character name of one. universal: set when it is such a name.
    auto identifierBytes = [&](std::size_t from, bool start, bool& universal) -> std::size_t {
        if (from >= size)
            return 0;
        const unsigned char lead = static_cast<unsigned char>(text[from]);
        if (lead < 0x80 && lead != '\\')
            return start ? isIdentifierStart(text[from]) : isIdentifierByte(text[from]);
        if (lead == '\\') {
            const UniversalName name = universalName(text, from);
            if (name.length == 0 || !name.code || !isIdentifierCharacter(*name.code, mode, start))
                return 0;
            universal = true;
            return name.length;
        }
        const Decoded decoded = decodeUtf8(text, from);
        return decoded.length != 0 && isIdentifierCharacter(decoded.code, mode, start) ? decoded.length : 0;
    };
    // One past the identifier characters from `from` on.
    auto identifierEnd = [&](std::size_t from, bool& universal) {
        for (;;) {
            while (from < size && isIdentifierByte(text[from]))
                ++from;
            const std::size_t more = identifierBytes(from, false, universal);
            if (more == 0)
                return from;
            from += more;
        }
    };
    // Appends text[start, end) to `built`, each universal character name as the character it names:
    // `café` is the identifier `café`.
    auto appendNamed = [&](std::size_t start, std::size_t end) {
        for (std::size_t i = start; i < end;) {
            const UniversalName name = text[i] == '\\' ? universalName(text, i) : UniversalName{};
            if (name.length != 0 && name.code)
                appendUtf8(built, *name.code);
            else
                built += text[i];
            i += std::max<std::size_t>(name.length, 1);
        }
    };
    // One past the quote that closes the literal whose quote is at open, or none when the line ends
    // first.
    auto quotedEnd = [&](std::size_t open) {
        std::size_t close = open + 1;
        while (close < size && text[close] != text[open] && text[close] != '\n')
            close += text[close] == '\\' ? 2 : 1;
        return close < size && text[close] == text[open] ? close + 1 : none;
    };
    // One past the suffix of the literal that ends at `from`; `from` itself without one. From
    // C++11, an identifier there is the literal's suffix when it starts with `_` or a character
    // beyond ASCII, or after a string is one of the library's; any other is a token of its own, so
    // that `"%"PRIu64` stays a string and a macro, as in clang.
    auto suffixEnd = [&](std::size_t from, bool afterString, bool& universal) {
        bool named = false;
        const std::size_t first = hasUserLiterals(mode) ? identifierBytes(from, true, named) : 0;
        if (first == 0)
            return from;
        const std::size_t end = identifierEnd(from + first, named);
        if (text[from] != '_' && isIdentifierStart(text[from]) && !(afterString && isLibrarySuffix(text.substr(from, end - from), mode, true)))
            return from;
        universal = named;
        return end;
    };
    // Appends a token for what the scanner cannot make a literal of, text[start, end): a quote, a
    // raw string or a block comment without its end, a character literal with nothing in it.
    auto pushFault = [&](std::size_t start, std::size_t end, std::string_view spelled) -> SourceToken& {
        SourceToken& token = push(start, end, TokenKind::other, names.id(spelled));
        token.flags |= tokenFault;
        return token;
    };
    // Appends a string or character literal with its suffix. start: where its prefix starts; quote:
    // its opening quote; close: one past its closing quote, all in the joined text. rawOpen,
    // rawLast: for a raw string, its opening quote and one past its closing one in the original
    // text, which it is read from; rawLast 0 for any other literal.
    auto pushLiteral = [&](std::size_t start, std::size_t quote, std::size_t close, std::size_t rawOpen, std::size_t rawLast) -> SourceToken& {
        const bool raw = rawLast != 0;
        const bool isString = text[quote] == '"';
        bool universal = false;
        const std::size_t end = suffixEnd(close, isString, universal);
        std::uint32_t suffix = 0;
        if (end > close && universal) {
            built.clear();
            appendNamed(close, end);
            suffix = names.id(built);
        } else if (end > close) {
            suffix = names.id(text.substr(close, end - close));
        }
        // A raw string is its bytes in the original, where no line is spliced; its prefix and its
        // suffix are theirs in the joined text.
        std::string_view spelled = text.substr(start, end - start);
        if ((raw && !cuts.empty()) || universal) {
            built.assign(text, start, quote - start);
            if (raw)
                built.append(original, rawOpen, rawLast - rawOpen);
            else
                built.append(text, quote, close - quote);
            appendNamed(close, end);
            spelled = built;
        }
        const Encoding encoding = encodingOf(text.substr(start, quote - start));
        const std::string_view body = text.substr(quote + 1, close - quote - 2);
        Elements elements;
        if (!isString || (!raw && body.find('\\') != none))
            elements = literalElements(body, encoding, !isString, mode);
        SourceToken& token = push(start, end, TokenKind::literal, names.id(spelled));
        if (universal)
            token.flags |= tokenSpliced;
        token.suffix = suffix;
        // A string's value is for its pieces, and only a literal the language takes has one.
        token.value = isString || !elements.valid ? 0 : elements.code;
        token.literal = !elements.valid ? LiteralClass::none : isString         ? LiteralClass::string
                                                           : elements.code == 0 ? LiteralClass::nul
                                                                                : LiteralClass::character;
        return token;
    };
    // Appends the string or character literal whose prefix starts at start and whose opening quote
    // is at quote, or a fault for one whose line ends before it closes and for `''`: the token
    // clang makes of those too, the rest of the line and the two quotes.
    auto quoted = [&](std::size_t start, std::size_t quote) {
        const std::size_t close = quotedEnd(quote);
        if (close == none) {
            const std::size_t lineEnd = std::min(text.find('\n', quote), size);
            pushFault(start, lineEnd, text.substr(start, lineEnd - start));
        } else if (text[quote] == '\'' && close == quote + 2) {
            pushFault(start, close, text.substr(start, close - start));
        } else {
            pushLiteral(start, quote, close, 0, 0);
        }
    };
    // Appends the raw string whose prefix starts at start and whose opening quote is at quote:
    // R"delimiter( ... )delimiter", read in the original text, since phase 2 is undone inside one.
    // One that never closes is a fault to the text's end, and one whose delimiter is none a fault
    // through the next quote, as clang has them.
    auto rawString = [&](std::size_t start, std::size_t quote) {
        const std::size_t offset = origin(start);
        const bool prefixSpliced = cut < cuts.size() && cuts[cut].at <= quote;
        const std::size_t open = origin(quote);
        const std::size_t paren = rawDelimiterEnd(original, open);
        std::size_t last = none;
        if (paren != none) {
            const std::string_view delimiter = original.substr(open + 1, paren - open - 1);
            // The first `)` that the delimiter and a quote follow closes it. Each `)` is looked at
            // once, and a string that never closes takes the rest of the text: the scan is linear.
            std::size_t close = original.find(')', paren + 1);
            while (close != none && !(original.substr(close + 1).starts_with(delimiter) && original.size() > close + 1 + delimiter.size() &&
                                      original[close + 1 + delimiter.size()] == '"'))
                close = original.find(')', close + 1);
            last = close == none ? none : close + delimiter.size() + 2;
        }
        const bool closes = last != none;
        if (paren == none) {
            const std::size_t next = original.find('"', open + 1);
            last = next == none ? original.size() : next + 1;
        } else if (!closes) {
            last = original.size();
        }
        while (cut < cuts.size() && cuts[cut].at + removedBefore(cut) < last)
            ++cut;
        const std::size_t close = last - removedBefore(cut);
        if (closes) {
            SourceToken& token = pushLiteral(start, quote, close, open, last);
            token.offset = static_cast<std::uint32_t>(offset);
            // Its place and its text are the original's but for a splice in its prefix or suffix.
            if (!prefixSpliced && !(cut < cuts.size() && cuts[cut].at < at))
                token.flags &= static_cast<std::uint8_t>(~tokenSpliced);
            return;
        }
        std::string_view spelled = text.substr(start, close - start);
        if (!cuts.empty()) {
            built.assign(text, start, quote - start).append(original, open, last - open);
            spelled = built;
        }
        SourceToken& token = pushFault(start, close, spelled);
        token.offset = static_cast<std::uint32_t>(offset);
    };

    while (at < size) {
        const char ch = text[at];
        const char next = at + 1 < size ? text[at + 1] : '\0';
        if (ch == '\n') {
            settleModuleWord();
            pending = tokenLineStart;
            directive = 0;
            import = 0;
            conditionLine = false;
            ++at;
            continue;
        }
        if (ch == ' ' || (ch >= '\t' && ch <= '\r')) {
            pending |= tokenSpaceBefore;
            ++at;
            continue;
        }
        if (ch == '/' && next == '/' && hasLineComments(mode)) {
            pending |= tokenSpaceBefore;
            at = std::min(text.find('\n', at), size);
            continue;
        }
        // A block comment is one space, so a line end inside it starts no line. One that never
        // closes is the rest of the text, as in clang, and a fault where it starts.
        if (ch == '/' && next == '*') {
            const std::size_t close = text.find("*/", at + 2);
            if (close == none) {
                pushFault(at, at + 2, "/*");
                break;
            }
            pending |= tokenSpaceBefore;
            at = close + 2;
            continue;
        }

        const std::size_t start = at;
        const int wasDirective = std::exchange(directive, 0);
        const int wasImport = std::exchange(import, 0);
        if (((wasDirective == 2 || wasImport == 2) && (ch == '<' || ch == '"')) || (wasDirective == 4 && ch == '<')) {
            const std::size_t close = text.find_first_of(ch == '<' ? ">\n" : "\"\n", start + 1);
            if (close != none && text[close] != '\n') {
                push(start, close + 1, TokenKind::header, names.id(text.substr(start, close + 1 - start)));
                continue;
            }
        }
        bool universal = false;
        if (const std::size_t first = identifierBytes(start, true, universal); first != 0) {
            const std::size_t end = identifierEnd(start + first, universal);
            std::string_view word = text.substr(start, end - start);
            if (end < size && (text[end] == '"' || text[end] == '\'') && !universal) {
                const bool isString = text[end] == '"';
                if (isString && hasRawStrings(mode) && (word == "R" || word == "LR" || (hasUnicodeLiterals(mode) && (word == "u8R" || word == "uR" || word == "UR")))) {
                    rawString(start, end);
                    continue;
                }
                if (word == "L" || (hasUnicodeLiterals(mode) && (word == "u" || word == "U" || (word == "u8" && (isString || hasUtf8Characters(mode)))))) {
                    quoted(start, end);
                    continue;
                }
            }
            if (universal) {
                built.clear();
                appendNamed(start, end);
                word = built;
            }
            const std::uint32_t id = names.id(word);
            SourceToken& token = push(start, end, TokenKind::name, id);
            token.flags |= tokenWord;
            if (universal)
                token.flags |= tokenSpliced;
            if (id >= firstWord && id < firstWord + std::size(words)) {
                const Word& known = words[id - firstWord];
                if (known.alternative != Punctuator::none && !c) {
                    token.kind = TokenKind::punctuator;
                    token.punctuator = known.alternative;
                    token.flags &= static_cast<std::uint8_t>(~tokenWord);
                } else if (known.literal != LiteralClass::none) {
                    token.kind = TokenKind::literal;
                    token.literal = known.literal;
                } else if (known.keywordIn & (c ? inC : inCxx)) {
                    token.kind = TokenKind::keyword;
                }
            }
            const bool lineStart = (token.flags & tokenLineStart) != 0;
            if (wasDirective == 1 && (word == "include" || word == "include_next" || word == "import"))
                directive = 2;
            else if (wasDirective == 1 && (word == "if" || word == "elif"))
                conditionLine = true;
            else if (conditionLine && (word == "__has_include" || word == "__has_include_next" || word == "__has_embed"))
                directive = 3;
            else if (cxxFrom(mode, 202002) && word == "import" && (lineStart || wasImport == 1))
                import = 2;
            else if (cxxFrom(mode, 202002) && word == "export" && lineStart)
                import = 1;
            if (cxxFrom(mode, 202002) && (word == "import" || word == "module") && (lineStart || wasImport == 1))
                moduleWord = tokens.size() - 1;
            continue;
        }
        if (isDecimalDigit(ch) || (ch == '.' && isDecimalDigit(next))) {
            // A preprocessing number: digits, letters, points, a sign after an exponent letter, and
            // from C++14 and C23 a digit separator before one of those. The sign after `e` ends a
            // hexadecimal number under Microsoft's extensions; the one after `p` goes on any number
            // from C99 and elsewhere only a hexadecimal one, before C++17 one without a `_`.
            const bool hexadecimal = ch == '0' && (next == 'x' || next == 'X');
            bool underscore = false;
            bool named = false;
            std::size_t end = start + 1;
            while (end < size) {
                const char d = text[end];
                const char before = text[end - 1];
                if (isIdentifierByte(d) || d == '.') {
                    underscore = underscore || d == '_';
                    ++end;
                } else if ((d == '+' || d == '-') && (before == 'e' || before == 'E') && !(mode.microsoft && hexadecimal)) {
                    ++end;
                } else if ((d == '+' || d == '-') && (before == 'p' || before == 'P') &&
                           (cFrom(mode, 199901) || (hexadecimal && (cxxFrom(mode, 201703) || !underscore)))) {
                    ++end;
                } else if (d == '\'' && hasDigitSeparators(mode) && end + 1 < size && isIdentifierByte(text[end + 1])) {
                    end += 2;
                } else if (const std::size_t more = identifierBytes(end, false, named); more != 0) {
                    end += more;
                } else {
                    break;
                }
            }
            const std::string_view spelled = text.substr(start, end - start);
            const Number number = parseNumber(spelled, mode);
            SourceToken& token = push(start, end, TokenKind::literal, names.id(spelled));
            token.literal = number.literal;
            token.value = number.value;
            if (number.userSuffix)
                token.suffix = names.id(spelled.substr(spelled.size() - number.suffixLength));
            continue;
        }
        if (ch == '"' || ch == '\'') {
            quoted(start, start);
            continue;
        }
        if (const PunctuatorMatch match = matchPunctuator(text.substr(start), mode); match.length != 0) {
            SourceToken& token = push(start, start + match.length, TokenKind::punctuator, match.spelling);
            token.punctuator = match.punctuator;
            if (match.punctuator == Punctuator::hash && (token.flags & tokenLineStart))
                directive = 1;
            else if (match.punctuator == Punctuator::leftParen && wasDirective == 3)
                directive = 4;
            continue;
        }
        // What starts no token: one character, or a universal character name that no identifier can
        // hold where it stands.
        const std::size_t length = ch == '\\' ? universalName(text, start).length : decodeUtf8(text, start).length;
        push(start, start + std::max<std::size_t>(length, 1), TokenKind::other, names.id(text.substr(start, std::max<std::size_t>(length, 1))));
    }
    settleModuleWord();
}

// The strings mergeAdjacentStrings has open, of the program and of the inactive branches: where
// each stands among the kept tokens, its text and its pieces once a second piece came, and whether
// the pieces go together: one encoding prefix among those that have one, and one suffix likewise.
// The two are open at once, so each holds its pieces until it closes. Kept by the caller from call
// to call: made for each, they allocated 9,411 times in `Ipopt`'s 390 units after the first 20, in
// 372 of them (2026-12-19).
struct StringJoins {
    struct Open {
        std::size_t at = std::string_view::npos;
        std::string joined;
        std::vector<SourceToken> held;
        Encoding encoding = Encoding::plain;
        bool mismatched = false;
    };
    Open open[2];
};

void mergeAdjacentStrings(std::vector<SourceToken>& tokens, SourceNames& names, std::vector<SourceToken>& pieces, StringJoins& joins, std::span<std::uint32_t* const> marks)
{
    constexpr std::size_t none = std::string_view::npos;
    using Open = StringJoins::Open;
    Open* open = joins.open; // each closed, as each call leaves them
    auto close = [&](Open& string) {
        if (string.at != none && !string.joined.empty()) {
            SourceToken& merged = tokens[string.at];
            merged.spelling = names.id(string.joined);
            merged.value = (std::uint64_t{ pieces.size() } << 32) | string.held.size();
            pieces.insert(pieces.end(), string.held.begin(), string.held.end());
            if (string.mismatched)
                merged.literal = LiteralClass::none;
        }
        string.at = none;
        string.joined.clear();
        string.held.clear();
        string.mismatched = false;
    };
    std::size_t kept = 0;
    std::size_t mark = 0;
    std::size_t nextMark = marks.empty() ? none : *marks[0];
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (i >= nextMark) {
            for (; mark < marks.size() && *marks[mark] <= i; ++mark)
                *marks[mark] = static_cast<std::uint32_t>(kept);
            nextMark = mark < marks.size() ? *marks[mark] : none;
        }
        // Most tokens are no string and follow none: such a one is read once and, while nothing was
        // joined before it, not written. This loop is a pass over every token of every unit: with
        // this, the fold spared (`Preprocessor::importSeen`) and the words' kinds and the problems
        // found in one pass, all of nektar++ 5.0.3 took 5.72 s where it took 6.64 s (interleaved
        // runs on a loaded machine, the fastest of 7, 2026-12-13).
        const SourceToken& token = tokens[i];
        const bool inactive = (token.flags & tokenInactive) != 0;
        Open& string = open[inactive];
        if (token.literal != LiteralClass::string && string.at == none) {
            if (kept != i)
                tokens[kept] = token;
            ++kept;
            continue;
        }
        if (token.literal == LiteralClass::string && string.at != none && (!inactive || tokens[string.at].branch == token.branch)) {
            SourceToken& first = tokens[string.at];
            if (string.joined.empty()) {
                string.joined = names.text(first.spelling);
                string.held.push_back(first);
            }
            string.held.push_back(token);
            const std::string_view text = names.text(token.spelling);
            string.joined += ' ';
            string.joined += text;
            const Encoding encoding = encodingOf(text);
            if (string.encoding == Encoding::plain)
                string.encoding = encoding;
            string.mismatched = string.mismatched || (encoding != Encoding::plain && encoding != string.encoding) ||
                                (token.suffix != 0 && first.suffix != 0 && token.suffix != first.suffix);
            if (first.suffix == 0)
                first.suffix = token.suffix;
            continue;
        }
        close(string);
        if (token.literal == LiteralClass::string) {
            string.at = kept;
            string.encoding = encodingOf(names.text(token.spelling));
        }
        // Most files join nothing: no token is written before the first pair.
        if (kept != i)
            tokens[kept] = token;
        ++kept;
    }
    close(open[0]);
    close(open[1]);
    for (; mark < marks.size(); ++mark)
        *marks[mark] = static_cast<std::uint32_t>(kept);
    tokens.resize(kept);
}

std::span<const SourceToken> stringPieces(const SourceToken& token, std::span<const SourceToken> pieces)
{
    // Of the literals of these two classes only a joined string has a value.
    if (token.kind != TokenKind::literal || (token.literal != LiteralClass::string && token.literal != LiteralClass::none) || token.value == 0)
        return {};
    return pieces.subspan(static_cast<std::size_t>(token.value >> 32), static_cast<std::size_t>(token.value & 0xFFFFFFFFu));
}

// How many bytes one entry of `blocks` stands for. A line takes a byte at least, so no more line
// starts than that are read to find a line; the table is a sixteenth of the text.
constexpr std::uint32_t lineBlock = 64;

SourceLines::SourceLines(std::string_view text)
{
    starts.push_back(0);
    lineWidths.push_back(0);
    blocks.reserve(text.size() / lineBlock + 1);
    for (std::size_t at = 0; at < text.size(); ++at) {
        if (at % lineBlock == 0)
            blocks.push_back(static_cast<std::uint32_t>(starts.size()));
        const unsigned char c = static_cast<unsigned char>(text[at]);
        if (c == '\n') {
            starts.push_back(static_cast<std::uint32_t>(at + 1));
            lineWidths.push_back(static_cast<std::uint32_t>(continued.size()));
        } else if ((c & 0xC0) == 0x80) {
            continued.push_back(static_cast<std::uint32_t>(at));
        }
    }
    // The end of the text is a place too.
    if (text.size() % lineBlock == 0)
        blocks.push_back(static_cast<std::uint32_t>(starts.size()));
    lineWidths.push_back(static_cast<std::uint32_t>(continued.size()));
}

std::uint32_t SourceLines::line(std::uint32_t offset) const
{
    std::uint32_t line = blocks[offset / lineBlock];
    while (line < starts.size() && starts[line] <= offset)
        ++line;
    return line;
}

std::uint32_t SourceLines::column(std::uint32_t offset) const
{
    const std::uint32_t index = line(offset) - 1;
    const auto first = continued.begin() + lineWidths[index];
    const auto last = continued.begin() + lineWidths[index + 1];
    const std::uint32_t wide = first == last ? 0 : static_cast<std::uint32_t>(std::lower_bound(first, last, offset) - first);
    return offset - starts[index] - wide + 1;
}

SourcePlace SourceUnit::place(const SourceToken& token) const
{
    if (!(token.flags & tokenBody) || token.invocation == 0)
        return { token.file, token.offset, token.offset };
    const SourceInvocation& call = invocations[invocations[token.invocation].written];
    return { call.file, call.begin, call.end };
}

std::span<const SourceToken> SourceUnit::slice(std::uint32_t file, std::uint32_t begin, std::uint32_t end) const
{
    const auto reading = std::ranges::find(readings, file, &SourceReading::file);
    if (reading == readings.end())
        return {};
    const std::uint32_t own = static_cast<std::uint32_t>(reading - readings.begin());
    // Where the token numbered index stands in the reading's file: itself, the call in that text it
    // comes from, or the `#include` that brought it.
    auto position = [&](std::uint32_t index) {
        // The innermost reading that holds it started last of those that started at or before it,
        // or is one that includes that one.
        std::uint32_t inner = static_cast<std::uint32_t>(std::upper_bound(readings.begin(), readings.end(), index, [](std::uint32_t at, const SourceReading& entry) {
                                                             return at < entry.firstToken;
                                                         }) -
                                                         readings.begin()) -
                              1;
        while (index >= readings[inner].endToken)
            inner = readings[inner].parent;
        if (inner != own) {
            while (readings[inner].parent != own)
                inner = readings[inner].parent;
            return readings[inner].at;
        }
        const SourceToken& token = tokens[index];
        return token.invocation == 0 ? token.offset : invocations[invocations[token.invocation].outer].begin;
    };
    auto firstAt = [&](std::uint32_t offset) {
        std::uint32_t low = reading->firstToken;
        std::uint32_t high = reading->endToken;
        while (low < high) {
            const std::uint32_t middle = low + (high - low) / 2;
            if (position(middle) < offset)
                low = middle + 1;
            else
                high = middle;
        }
        return low;
    };
    const std::uint32_t first = firstAt(begin);
    return std::span<const SourceToken>(tokens).subspan(first, firstAt(std::max(begin, end)) - first);
}

namespace {

// The 1-based line and column of offset in the text that lines is of.
std::pair<int, int> lineAndColumn(const SourceLines& lines, std::uint32_t offset)
{
    return { static_cast<int>(lines.line(offset)), static_cast<int>(lines.column(offset)) };
}

std::string_view kindName(TokenKind kind)
{
    constexpr std::string_view kindNames[] = { "name", "keyword", "literal", "operator", "header", "pragma", "other" };
    return kindNames[static_cast<std::size_t>(kind)];
}

// The name `forge tokens` prints for a literal's class, or empty for none.
std::string_view className(LiteralClass literal)
{
    constexpr std::string_view classNames[] = { "", "NULL", "ZERO", "ONE", "INT", "FLOAT", "FLOAT", "FLOAT", "NUL", "CHAR", "true", "false", "STR" };
    return classNames[static_cast<std::size_t>(literal)];
}

// Whether a literal of this class has a value to print: an integer's, a character's code, and the 0
// and 1 of a floating literal that is one of them.
std::optional<std::uint64_t> printedValue(const SourceToken& token)
{
    switch (token.literal) {
    case LiteralClass::integer:
    case LiteralClass::character: return token.value;
    case LiteralClass::floatZero: return 0;
    case LiteralClass::floatOne:  return 1;
    default:                      return std::nullopt;
    }
}

// Appends value in decimal to text.
void appendNumber(std::string& text, std::uint64_t value)
{
    char digits[20];
    text.append(digits, std::to_chars(digits, digits + sizeof digits, value).ptr);
}

// Appends the column of `forge tokens` that says what a token is beyond its kind: a literal's class
// with its value and user-defined suffix (`INT=100+ms`), the punctuator a digraph or alternative
// token stands for, or `-`.
void appendClass(std::string& row, const SourceToken& token, const SourceNames& names)
{
    const std::string_view literal = className(token.literal);
    if (token.kind == TokenKind::punctuator && static_cast<std::uint32_t>(token.punctuator) != token.spelling)
        row += punctuatorSpellings[static_cast<std::size_t>(token.punctuator)];
    else
        row += literal.empty() ? "-" : literal;
    if (const auto value = printedValue(token)) {
        row += '=';
        appendNumber(row, *value);
    }
    if (token.suffix != 0) {
        row += '+';
        row += names.text(token.suffix);
    }
}

// --- The preprocessor (translation phase 4) ---

// Where the reading of a unit stops, so that no input hangs forge or exhausts memory; a unit that
// reaches one is marked truncated and named. clang gives up at 200 nested includes too. A call
// written by hand nests a few deep in its arguments, and 200 bounds the stack the expansion of one
// takes. 2^22 tokens are 168 MB of SourceToken; the same number bounds each buffer an expansion
// fills, a unit's macro calls (one that leaves no token is the only kind a unit can have more of
// than tokens), the arguments of its calls and the readings of its files (a file without tokens,
// included again and again, adds readings and no token). What the units of this repository and of
// nektar++ 5.0.3 reach at most, measured 2026-12-13: 1697 and 2504 calls, 553 and 858 arguments.
constexpr std::size_t includeDepthLimit = 200;
constexpr int argumentDepthLimit = 200;
constexpr std::size_t expandedTokenLimit = std::size_t{ 1 } << 22;
// How many replacements may be open at once, each macro's inside the one before it: a chain of
// macros that each name the next is as deep as it is long, and the limit on tokens alone would let
// it open 4194304 contexts. The units of this repository go 4 deep and those of nektar++ 5.0.3 19
// (measured 2026-12-13), so 2^16 stops no unit that was written and is a knob, not a rule.
constexpr std::size_t replacementDepthLimit = std::size_t{ 1 } << 16;
// How many bytes of text the `#` and `##` of one unit may make. A macro that pastes or stringifies
// its argument twice doubles a text at each level while the tokens stay few, so the limit on tokens
// does not hold it: 4 bytes for each token of that limit. A unit of this repository makes 68,550
// bytes at most (the checks of its tests, which `#` their condition) and one of nektar++ 5.0.3
// 1,079, counted as `textRoom` counts them (measured 2026-12-13).
constexpr std::size_t madeTextLimit = std::size_t{ 1 } << 24;

constexpr std::uint32_t none32 = std::numeric_limits<std::uint32_t>::max();

bool isPunctuator(const SourceToken& token, Punctuator punctuator)
{
    return token.kind == TokenKind::punctuator && token.punctuator == punctuator;
}

// What a directive is. other: none forge knows, or a `#define` the language does not allow.
// ignored: one that does nothing, `#ident`, `#sccs` and a `#` alone. line: `#line`, and the `# 12
// "file"` a preprocessor writes.
enum class DirectiveKind : std::uint8_t { other,
                                          define,
                                          undef,
                                          include,
                                          includeNext,
                                          import,
                                          ifCondition,
                                          ifdef,
                                          ifndef,
                                          elif,
                                          elifdef,
                                          elifndef,
                                          elseArm,
                                          endif,
                                          pragma,
                                          line,
                                          error,
                                          warning,
                                          ignored };

// One directive of a file. first, end: its tokens, from the `#` to one past the line's last.
// operand: the macro's index in the file's `macros` for a define; the name's id for undef, ifdef,
// ifndef, elifdef and elifndef, 0 when the line has none. next: for an arm of a conditional (if,
// elif, else), the directive that ends the arm; the file's directive count when nothing does.
// fault: what is wrong with the line as it is written, empty when nothing is; a unit that obeys the
// line has it as a problem, with the name `operand` is after it.
struct Directive {
    std::string_view fault;
    std::uint32_t first = 0;
    std::uint32_t end = 0;
    std::uint32_t operand = 0;
    std::uint32_t next = 0;
    DirectiveKind kind = DirectiveKind::other;
};

struct SourceFile;

// One `#define`. place: its name where it is defined, a token of file. body, bodyEnd: its
// replacement list, tokens of file. firstParameter, parameterCount: its parameters' names in file's
// `parameters`, the last one `__VA_ARGS__` or the name before `...` when variadic. bodyParameters:
// where file's `bodyParameters` has, for each token of the body of a macro with parameters, the
// number of the parameter it names or none32: found once here, not at each replacement.
struct Macro {
    const SourceFile* file = nullptr;
    std::uint32_t name = 0;
    std::uint32_t place = 0;
    std::uint32_t body = 0;
    std::uint32_t bodyEnd = 0;
    std::uint32_t firstParameter = 0;
    std::uint32_t parameterCount = 0;
    std::uint32_t bodyParameters = 0;
    bool functionLike = false;
    bool variadic = false;
};

// A file as every unit that includes it reads it: its text, its tokens as written and what its
// directives say, found once. path: the file's own (`SourceFiles::resolve`), absolute with '/'
// separators, or a name in angle brackets for text forge made. error: why it has no text. table:
// where the lines of text are, made when first asked for. guard: the macro of its include guard, 0
// without one. once: it has `#pragma once`.
// mode: the dialect it was scanned in. unclosedComment: where a block comment that never closes
// starts, none32 for none; the scanner's token for it is not among the tokens. hasImport: the word
// `import` is among its tokens.
struct SourceFile {
    std::string path;
    std::string text;
    std::string error;
    std::vector<SourceToken> tokens;
    SourceLines table;
    std::vector<Directive> directives;
    std::vector<Macro> macros;
    std::vector<std::uint32_t> parameters;
    std::vector<std::uint32_t> bodyParameters;
    std::uint32_t id = 0;
    std::uint32_t guard = 0;
    std::uint32_t unclosedComment = none32;
    bool hasImport = false;
    SourceMode mode;
    std::vector<std::uint32_t> words; // its distinct words, once `Preprocessor::wordsOf` found them
    bool wordsFound = false;

    const SourceLines& lines()
    {
        if (table.count() == 0)
            table = SourceLines(text);
        return table;
    }
};

// The built-in macros that ask the compiler what it has, by a name between parentheses. forge has
// no compiler to ask: the answers are the pinned clang's, in predefines.txt. The four about an
// attribute, which expand their operand, stand together from `firstAttributeQuery` on.
// `__building_module`, which clang's own headers ask (stddef.h's), is 0: it is 1 only for the
// module clang is building, and forge builds none (clang 23.1.1 says 0 also with `-fmodules
// -fmodule-name=` of the name asked).
constexpr std::string_view compilerQueries[] = { "__has_feature", "__has_extension", "__has_builtin", "__has_constexpr_builtin", "__has_attribute",
                                                 "__has_cpp_attribute", "__has_c_attribute", "__has_declspec_attribute", "__has_warning", "__is_identifier",
                                                 "__is_target_arch", "__is_target_vendor", "__is_target_os", "__is_target_environment", "__is_target_variant_os",
                                                 "__is_target_variant_environment", "__building_module" };
constexpr std::uint32_t firstAttributeQuery = 4;
static_assert(compilerQueries[1] == "__has_extension" && compilerQueries[firstAttributeQuery] == "__has_attribute" &&
              compilerQueries[firstAttributeQuery + 3] == "__has_declspec_attribute");

// What clang answers a unit's questions: `answerKey` of a question and its operand to the id of the
// answer as clang spells it (`1`, `201907L`). A question that is not there is answered 0.
using Answers = std::unordered_map<std::uint64_t, std::uint32_t>;

// The key in Answers of the question named query (an id of SourceNames) about operand (the id of
// what stands between its parentheses, without spaces).
constexpr std::uint64_t answerKey(std::uint32_t query, std::uint32_t operand)
{
    return (std::uint64_t{ query } << 32) | operand;
}

// The ids of the words the preprocessor knows.
struct SpecialNames {
    std::uint32_t define, undef, include, ifWord, ifdef, ifndef, elif, elifdef, elifndef, elseWord, endif, pragma, once, error;
    std::uint32_t defined, hasInclude, vaArgs, vaOpt, line, file, counter, date, time, zero, one, pragmaOperator, microsoftPragma, microsoftVersion, strict, cVersion, charUnsigned, wcharUnsigned,
        wcharWidth, char8, hasIncludeNext, hasEmbed, keyword, lineWord, includeNext, importWord, warning, embed, ident, sccs, pushMacro, popMacro, baseFile,
        fileName, includeLevel, timestamp, firstQuery, isIdentifier, hasWarning, cppAttribute, cAttribute, nullWord, exportWord, moduleWord, atSign, buildingModule;

    explicit SpecialNames(SourceNames& names)
        : define(names.id("define")), undef(names.id("undef")), include(names.id("include")), ifWord(names.id("if")), ifdef(names.id("ifdef")),
          ifndef(names.id("ifndef")), elif (names.id("elif")), elifdef(names.id("elifdef")), elifndef(names.id("elifndef")), elseWord(names.id("else")),
          endif(names.id("endif")), pragma(names.id("pragma")), once(names.id("once")), error(names.id("error")), defined(names.id("defined")),
          hasInclude(names.id("__has_include")), vaArgs(names.id("__VA_ARGS__")), vaOpt(names.id("__VA_OPT__")), line(names.id("__LINE__")),
          file(names.id("__FILE__")), counter(names.id("__COUNTER__")), date(names.id("__DATE__")), time(names.id("__TIME__")), zero(names.id("0")),
          one(names.id("1")), pragmaOperator(names.id("_Pragma")), microsoftPragma(names.id("__pragma")), microsoftVersion(names.id("_MSC_VER")), strict(names.id("__STRICT_ANSI__")), cVersion(names.id("__STDC_VERSION__")), charUnsigned(names.id("__CHAR_UNSIGNED__")), wcharUnsigned(names.id("__WCHAR_UNSIGNED__")),
          wcharWidth(names.id("__WCHAR_WIDTH__")), char8(names.id("__cpp_char8_t")), hasIncludeNext(names.id("__has_include_next")), hasEmbed(names.id("__has_embed")),
          keyword(names.id("keyword")), lineWord(names.id("line")), includeNext(names.id("include_next")), importWord(names.id("import")),
          warning(names.id("warning")), embed(names.id("embed")), ident(names.id("ident")), sccs(names.id("sccs")), pushMacro(names.id("push_macro")),
          popMacro(names.id("pop_macro")), baseFile(names.id("__BASE_FILE__")), fileName(names.id("__FILE_NAME__")), includeLevel(names.id("__INCLUDE_LEVEL__")),
          timestamp(names.id("__TIMESTAMP__")), firstQuery(names.id(compilerQueries[0]))
    {
        // New spellings one after another, so their ids are firstQuery and the next ones.
        for (std::string_view query : compilerQueries)
            names.id(query);
        isIdentifier = names.id("__is_identifier");
        buildingModule = names.id("__building_module");
        hasWarning = names.id("__has_warning");
        cppAttribute = names.id("__has_cpp_attribute");
        cAttribute = names.id("__has_c_attribute");
        nullWord = names.id("NULL");
        exportWord = names.id("export");
        moduleWord = names.id("module");
        atSign = names.id("@");
    }

    // Whether hash and at, two tokens of a macro's body, are Microsoft's `#@`: a `@` right after a
    // `#`.
    bool isCharize(const SourceToken& hash, const SourceToken& at) const
    {
        return isPunctuator(hash, Punctuator::hash) && at.kind == TokenKind::other && at.spelling == atSign && !(at.flags & (tokenSpaceBefore | tokenLineStart));
    }

    // Whether name is one of `compilerQueries`.
    bool isQuery(std::uint32_t name) const { return name >= firstQuery && name < firstQuery + std::size(compilerQueries); }

    // Whether name is one of them that expands what it is asked about, as a macro's argument is.
    bool expandsOperand(std::uint32_t name) const { return name >= firstQuery + firstAttributeQuery && name < firstQuery + firstAttributeQuery + 4; }

    // Whether name, one of them, takes `__unused__` for `unused`: those about a feature, an
    // extension or an attribute.
    bool stripsUnderscores(std::uint32_t name) const { return name < firstQuery + 2 || expandsOperand(name); }

    // Whether name is a built-in macro that asks for a file.
    bool isFileQuestion(std::uint32_t name) const { return name == hasInclude || name == hasIncludeNext || name == hasEmbed; }
};

double secondsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// The separator a compiler built for this machine puts between a directory and a header's name,
// which `__FILE__` then holds, and what it takes for one in a path.
#ifdef _WIN32
constexpr char hostSeparator = '\\';
#else
constexpr char hostSeparator = '/';
#endif
constexpr bool isSeparator(char c)
{
    return c == '/' || c == hostSeparator;
}

// The separator between the directories of PATH.
#ifdef _WIN32
constexpr char pathListSeparator = ';';
#else
constexpr char pathListSeparator = ':';
#endif

// Calls visit(entry) for each entry of list (a value of PATH or INCLUDE) in order: what lies
// between two of separator, an empty one passed over, as clang's `StringRef::split` without
// `KeepEmpty` gives them.
template <typename Visit>
void eachListEntry(std::string_view list, char separator, Visit&& visit)
{
    for (std::string_view rest = list; !rest.empty();) {
        const std::size_t end = std::min(rest.find(separator), rest.size());
        if (end > 0)
            visit(rest.substr(0, end));
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
}

// directory as clang names a directory it searches (`FileManager::getDirectoryRef`): without one
// separator at its end, unless it is a root (`/`, `C:\`). `clang-cl -v` lists `/I a\\\` and an
// INCLUDE of `a\\\` as `a\\`.
std::string_view directoryNamed(std::string_view directory)
{
    if (directory.size() > 1 && isSeparator(directory.back()) && directory[directory.size() - 2] != ':')
        directory.remove_suffix(1);
    return directory;
}

// The files of one run, each read and scanned once for each dialect a unit reads it in.
class SourceFiles
{
public:
    explicit SourceFiles(SourceNames& names)
        : special(names), names(names)
    {
    }

    // Says where the repository is. root: its top as paths under it are written. The path that
    // every other name of that directory comes to is found here, once.
    void within(std::string_view root)
    {
        this->root = root;
        std::error_code error;
        const std::filesystem::path real = std::filesystem::canonical(pathFromUtf8(root), error);
        realRoot = error ? this->root : slashes(pathToUtf8(real));
    }

    // The file a path names. path: its own path, the same through whatever links, `.` and `..` and,
    // on a disk that ignores case, whatever case it is named: so two names of one file are one file
    // to a `#pragma once` and to an include guard, as they are to a compiler. A file of the
    // repository has it under the repository's top as that is written.
    struct Resolved {
        std::string path;
    };

    // What path names, null when that is no file. path: absolute. The listing of its directory
    // answers for every name in a directory that does not exist, for a name that stands there as it
    // is written, a plain file, and for a name the directory has in no case; the file system is
    // asked about every other: a name in another case, a link, a name the file system may read as
    // another (`isPlainName`), a directory with a name outside ASCII, whose cases this code does
    // not know. Each answer, a miss too, is kept: the tree does not change during a run, and a
    // search asks again for the same paths unit after unit (`rocksdb` without a database: 1,258,692
    // questions to the file system for 5,634 paths, every one a miss).
    const Resolved* resolve(std::string_view path)
    {
        if (const auto known = resolved.find(path); known != resolved.end())
            return known->second.path.empty() ? nullptr : &known->second;
        std::size_t split = path.size();
        while (split > 0 && !isSeparator(path[split - 1]))
            --split;
        const std::string_view name = path.substr(split);
        Resolved made;
        bool ask = true; // the listing does not answer
        if (split > 0) {
            const Listing& directory = listing(path.substr(0, split));
            if (directory.absent) {
                ask = false;
            } else if (isPlainName(name) && !directory.real.empty() && directory.plain) {
                folded.assign(name);
                lowerAscii(folded);
                const auto found = directory.names.find(folded);
                ask = found != directory.names.end() && !(found->second.file && !found->second.several && found->second.exact == name);
                if (found != directory.names.end() && !ask)
                    made.path.assign(directory.real).append(directory.real.ends_with('/') ? "" : "/").append(name);
            }
        }
        if (ask) {
            std::error_code error;
            const std::filesystem::path given = pathFromUtf8(path);
            ++queries;
            if (std::filesystem::is_regular_file(given, error)) {
                const std::filesystem::path real = std::filesystem::canonical(given, error);
                if (!error)
                    made.path = slashes(pathToUtf8(real));
            }
        }
        if (made.path.size() > realRoot.size() && isPathUnderRoot(made.path, realRoot))
            made.path.replace(0, realRoot.size(), root);
        const Resolved& kept = resolved.emplace(std::string(path), std::move(made)).first->second;
        return kept.path.empty() ? nullptr : &kept;
    }

    // The file at path scanned in the dialect mode; its `error` says so when it cannot be read.
    SourceFile& open(std::string_view path, const SourceMode& mode)
    {
        const Resolved* real = resolve(path);
        return read(real != nullptr ? std::string_view(real->path) : path, mode);
    }

    // The same for a file named by its own path, as `resolve` gives it.
    SourceFile& read(std::string_view path, const SourceMode& mode)
    {
        auto found = byPath.find(path);
        for (std::uint32_t id : found != byPath.end() ? std::span<const std::uint32_t>(found->second) : std::span<const std::uint32_t>())
            if (files[id]->mode == mode)
                return *files[id];
        SourceFile& file = add(path, mode);
        if (found == byPath.end())
            found = byPath.emplace(file.path, std::vector<std::uint32_t>()).first;
        found->second.push_back(file.id);
        const auto start = std::chrono::steady_clock::now();
        if (auto bytes = readFile(file.path); !bytes) {
            file.error = bytes.error();
        } else if (auto valid = validateUtf8(std::string_view(*bytes).substr(bytes->starts_with("\xEF\xBB\xBF") ? 3 : 0)); !valid) {
            file.error = file.path + ": " + valid.error();
        } else {
            // In the read buffer itself, one pass, no second string: the byte order mark is
            // dropped, a CR and LF pair becomes its LF, and a carriage return that no line feed
            // follows ends a line too, as in clang: `int b;` after `// c\r` is code. Before,
            // `decodeSource` counted line endings, copied the text a byte at a time, and a third
            // pass replaced each CR.
            std::string& text = *bytes;
            const std::size_t first = text.starts_with("\xEF\xBB\xBF") ? 3 : 0;
            std::size_t kept = 0;
            for (std::size_t at = first; at < text.size(); ++at) {
                const char c = text[at];
                if (c != '\r')
                    text[kept++] = c;
                else if (at + 1 == text.size() || text[at + 1] != '\n')
                    text[kept++] = '\n';
            }
            text.resize(kept);
            if (text.size() > none32)
                file.error = file.path + ": larger than the 4 GiB a token's offset can address";
            else
                file.text = std::move(text);
        }
        readSeconds += secondsSince(start);
        scan(file);
        return file;
    }

    // The file that text is: macros a unit starts with, by `#define` lines. One file for one text,
    // which holds the standard's macro and so is of one dialect.
    SourceFile& predefined(std::string_view text, const SourceMode& mode)
    {
        if (auto found = byText.find(text); found != byText.end())
            return *files[found->second];
        SourceFile& file = add("<predefined>", mode);
        file.text = text;
        byText.emplace(file.text, file.id);
        scan(file);
        return file;
    }

    SourceFile& at(std::uint32_t id) { return *files[id]; }

    // Whether some file read so far defines the macro.
    bool definesSomewhere(std::uint32_t name) const { return name < defined.size() && defined[name]; }

    const SpecialNames special;
    double readSeconds = 0;
    double scanSeconds = 0;
    std::size_t queries = 0; // `SourceSession::fileQueries`

private:
    // What a directory holds, read once: a search asks most directories for a header they do not
    // have, and one question to the file system for each candidate cost more than every listing
    // (3000 one-line files in one directory: 1.03 s asked one by one, 0.49 s listed; interleaved
    // runs, the fastest of 5, 2026-12-13). real: the directory's own path, as `Resolved` has a
    // file's, empty for one that cannot be listed. absent: it does not exist (nor does a directory
    // above it), so no name under it is a file. plain: every name in it is ASCII. names: each name
    // with its ASCII letters lowered, to the name as it stands (exact), whether that is a file and
    // no link, and whether several names of the directory differ in case only.
    struct Listing {
        struct Name {
            std::string exact;
            bool file = false;
            bool several = false;
        };
        std::string real;
        bool absent = false;
        bool plain = true;
        std::unordered_map<std::string, Name, TextHash, std::equal_to<>> names;
    };

    std::string root;
    std::string realRoot;
    std::unordered_map<std::string, Resolved, TextHash, std::equal_to<>> resolved; // a path that names a file to what it names
    std::unordered_map<std::string, Listing, TextHash, std::equal_to<>> listings;  // a directory as it is named, with its last separator
    std::string folded;                                                             // a name being looked up in a listing

    // Whether a file system reads name as that name and no other: letters, digits, `_`, `$`, `-`,
    // `+`, `.` of ASCII, not ending in a dot. Windows drops a dot or a blank at a name's end, takes
    // what follows a colon for a stream of the file and a name with a tilde for a short name.
    static bool isPlainName(std::string_view name)
    {
        const auto plain = [](char c) { return isIdentifierByte(c) || c == '-' || c == '+' || c == '.'; };
        return !name.empty() && name.back() != '.' && std::ranges::all_of(name, plain);
    }

    // Puts the ASCII capitals of text in lower case.
    static void lowerAscii(std::string& text)
    {
        for (char& c : text)
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
    }

    // The listing of directory, which is named with its last separator.
    const Listing& listing(std::string_view directory)
    {
        if (const auto known = listings.find(directory); known != listings.end())
            return known->second;
        Listing made;
        std::error_code error;
        std::error_code failed;
        const std::filesystem::path given = pathFromUtf8(directory);
        const std::filesystem::path real = std::filesystem::canonical(given, error);
        made.absent = error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory;
        for (std::filesystem::directory_iterator entry(given, failed), end; !error && !failed && entry != end; entry.increment(failed)) {
            Listing::Name name{ pathToUtf8(entry->path().filename()) };
            name.file = entry->symlink_status(error).type() == std::filesystem::file_type::regular;
            made.plain = made.plain && std::ranges::all_of(name.exact, [](char c) { return static_cast<unsigned char>(c) < 0x80; });
            folded.assign(name.exact);
            lowerAscii(folded);
            if (const auto [place, added] = made.names.try_emplace(folded, std::move(name)); !added)
                place->second.several = true;
        }
        if (!error && !failed)
            made.real = slashes(pathToUtf8(real));
        return listings.emplace(std::string(directory), std::move(made)).first->second;
    }

    SourceFile& add(std::string_view path, const SourceMode& mode)
    {
        files.push_back(std::make_unique<SourceFile>());
        SourceFile& file = *files.back();
        file.path = path;
        file.id = static_cast<std::uint32_t>(files.size() - 1);
        file.mode = mode;
        return file;
    }

    // What the language does not allow in the body of macro, a macro of file; empty when it allows
    // all of it.
    std::string_view bodyFault(const SourceFile& file, const Macro& macro) const
    {
        const SourceToken* body = file.tokens.data();
        auto isPaste = [&](std::uint32_t at) { return isPunctuator(body[at], Punctuator::hashHash); };
        auto isOptional = [&](std::uint32_t at) { return (body[at].flags & tokenWord) && body[at].spelling == special.vaOpt; };
        if (macro.body < macro.bodyEnd && (isPaste(macro.body) || isPaste(macro.bodyEnd - 1)))
            return "## at an end of the body of macro";
        std::uint32_t close = 0; // of the `__VA_OPT__(` at hand
        for (std::uint32_t at = macro.body; at < macro.bodyEnd && macro.functionLike; ++at) {
            const std::span<const std::uint32_t> parameters(file.parameters.data() + macro.firstParameter, macro.parameterCount);
            // Microsoft's `#@parameter` makes a character of it.
            const std::uint32_t named = at + 2 < macro.bodyEnd && file.mode.microsoft && special.isCharize(body[at], body[at + 1]) ? at + 2 : at + 1;
            if (isPunctuator(body[at], Punctuator::hash) && !(named < macro.bodyEnd && ((at >= close && named == at + 1 && isOptional(named)) ||
                                                                                        ((body[named].flags & tokenWord) && std::ranges::find(parameters, body[named].spelling) != parameters.end()))))
                return "# without a parameter after it in the body of macro";
            if (!isOptional(at))
                continue;
            if (at < close)
                return "__VA_OPT__ inside a __VA_OPT__ in the body of macro";
            if (at + 1 == macro.bodyEnd || !isPunctuator(body[at + 1], Punctuator::leftParen))
                return "__VA_OPT__ without a parenthesis after it in the body of macro";
            close = at + 2;
            for (int nesting = 0; close < macro.bodyEnd && (nesting > 0 || !isPunctuator(body[close], Punctuator::rightParen)); ++close)
                nesting += isPunctuator(body[close], Punctuator::leftParen) - isPunctuator(body[close], Punctuator::rightParen);
            if (close == macro.bodyEnd)
                return "__VA_OPT__ without its closing parenthesis in the body of macro";
            if (close > at + 2 && (isPaste(at + 2) || isPaste(close - 1)))
                return "## at an end of what a __VA_OPT__ holds in the body of macro";
        }
        return {};
    }

    // Reads the `#define` at directive of file: into the file's macros, the macro's index then
    // directive's operand, when the language allows the definition. One it does not allow defines
    // nothing, as in clang, and directive's fault says what is wrong with it.
    void readMacro(SourceFile& file, Directive& directive)
    {
        const std::vector<SourceToken>& tokens = file.tokens;
        Macro macro;
        macro.file = &file;
        std::uint32_t at = directive.first + 2;
        if (directive.operand == 0 || directive.operand == special.defined) {
            directive.fault = directive.operand == 0 ? "#define without a macro name" : "the operator that cannot be a macro name:";
            return;
        }
        macro.place = at;
        macro.name = tokens[at++].spelling;
        macro.firstParameter = static_cast<std::uint32_t>(file.parameters.size());
        // A parenthesis right after the name, with no space, starts the parameters: names with
        // commas between them, the last one `...` or a name with `...` after it.
        if (at < directive.end && isPunctuator(tokens[at], Punctuator::leftParen) && !(tokens[at].flags & tokenSpaceBefore)) {
            macro.functionLike = true;
            enum { name,
                   separator,
                   close } want = name;
            bool closed = false;
            for (++at; at < directive.end && directive.fault.empty() && !closed; ++at) {
                const SourceToken& token = tokens[at];
                const std::span<const std::uint32_t> before(file.parameters.data() + macro.firstParameter, file.parameters.size() - macro.firstParameter);
                if (isPunctuator(token, Punctuator::rightParen) && (want != name || before.empty())) {
                    closed = true;
                } else if (want == close) {
                    directive.fault = "`...` that is not the last parameter of macro";
                } else if (isPunctuator(token, Punctuator::ellipsis)) {
                    // `...` alone is `__VA_ARGS__`; after a name (gcc's `args...`) it is that name.
                    if (want == name)
                        file.parameters.push_back(special.vaArgs);
                    macro.variadic = true;
                    want = close;
                } else if (want == name && (token.flags & tokenWord)) {
                    if (std::ranges::find(before, token.spelling) != before.end())
                        directive.fault = "a parameter name twice in macro";
                    file.parameters.push_back(token.spelling);
                    want = separator;
                } else if (want == separator && isPunctuator(token, Punctuator::comma)) {
                    want = name;
                } else {
                    directive.fault = "parameters that are not names with commas between them in macro";
                }
            }
            if (directive.fault.empty() && !closed)
                directive.fault = "no closing parenthesis after the parameters of macro";
        }
        macro.parameterCount = static_cast<std::uint32_t>(file.parameters.size()) - macro.firstParameter;
        macro.body = at;
        macro.bodyEnd = directive.end;
        if (directive.fault.empty())
            directive.fault = bodyFault(file, macro);
        if (!directive.fault.empty()) {
            file.parameters.resize(macro.firstParameter);
            return;
        }
        macro.bodyParameters = static_cast<std::uint32_t>(file.bodyParameters.size());
        const std::span<const std::uint32_t> parameters(file.parameters.data() + macro.firstParameter, macro.parameterCount);
        for (std::uint32_t body = macro.body; body < macro.bodyEnd && macro.parameterCount != 0; ++body) {
            const auto found = tokens[body].flags & tokenWord ? std::ranges::find(parameters, tokens[body].spelling) : parameters.end();
            file.bodyParameters.push_back(found == parameters.end() ? none32 : static_cast<std::uint32_t>(found - parameters.begin()));
        }
        if (macro.name >= defined.size())
            defined.resize(macro.name + 1);
        defined[macro.name] = true;
        file.macros.push_back(macro);
        directive.kind = DirectiveKind::define;
        directive.operand = static_cast<std::uint32_t>(file.macros.size() - 1);
    }

    // Scans file's text and finds its directives, macros and include guard.
    void scan(SourceFile& file)
    {
        const auto start = std::chrono::steady_clock::now();
        file.tokens.reserve(file.text.size() / 4);
        lexSource(file.text, file.id, file.mode, names, file.tokens);
        // clang makes no token of a block comment that never closes: the file ends where it starts.
        if (!file.tokens.empty() && (file.tokens.back().flags & tokenFault) && names.text(file.tokens.back().spelling) == "/*") {
            file.unclosedComment = file.tokens.back().offset;
            file.tokens.pop_back();
        }
        const std::vector<SourceToken>& tokens = file.tokens;
        const std::uint32_t count = static_cast<std::uint32_t>(tokens.size());
        unclosed.clear();
        for (std::uint32_t at = 0; at < count; ++at) {
            file.hasImport = file.hasImport || ((tokens[at].flags & tokenWord) && tokens[at].spelling == special.importWord);
            if (!(tokens[at].flags & tokenLineStart) || !isPunctuator(tokens[at], Punctuator::hash))
                continue;
            Directive directive;
            directive.first = at;
            for (directive.end = at + 1; directive.end < count && !(tokens[directive.end].flags & tokenLineStart);)
                ++directive.end;
            auto word = [&](std::uint32_t index) { return index < directive.end && (tokens[index].flags & tokenWord) ? tokens[index].spelling : 0; };
            const std::uint32_t name = word(at + 1);
            const std::uint32_t index = static_cast<std::uint32_t>(file.directives.size());
            directive.operand = word(at + 2);
            if (name == special.define) {
                readMacro(file, directive);
            } else if (name == special.undef) {
                directive.kind = DirectiveKind::undef;
                if (directive.operand == 0)
                    directive.fault = "#undef without a macro name";
                else if (directive.operand == special.defined)
                    directive.fault = "the operator that cannot be a macro name:";
            } else if (name == special.include || name == special.includeNext || name == special.importWord) {
                directive.kind = name == special.include ? DirectiveKind::include : name == special.includeNext ? DirectiveKind::includeNext
                                                                                                                : DirectiveKind::import;
            } else if (name == special.ifWord || name == special.ifdef || name == special.ifndef) {
                directive.kind = name == special.ifWord ? DirectiveKind::ifCondition : name == special.ifdef ? DirectiveKind::ifdef
                                                                                                             : DirectiveKind::ifndef;
                unclosed.push_back(index);
            } else if (name == special.elif || name == special.elifdef || name == special.elifndef || name == special.elseWord) {
                directive.kind = name == special.elif       ? DirectiveKind::elif
                                 : name == special.elifdef  ? DirectiveKind::elifdef
                                 : name == special.elifndef ? DirectiveKind::elifndef
                                                            : DirectiveKind::elseArm;
                if (!unclosed.empty())
                    file.directives[std::exchange(unclosed.back(), index)].next = index;
            } else if (name == special.endif) {
                directive.kind = DirectiveKind::endif;
                if (!unclosed.empty()) {
                    file.directives[unclosed.back()].next = index;
                    unclosed.pop_back();
                }
            } else if (name == special.pragma) {
                directive.kind = DirectiveKind::pragma;
            } else if (name == special.error || name == special.warning) {
                directive.kind = name == special.error ? DirectiveKind::error : DirectiveKind::warning;
            } else if (name == special.lineWord || (at + 1 < directive.end && isDecimalDigit(names.text(tokens[at + 1].spelling).front()))) {
                directive.kind = DirectiveKind::line;
            } else if (name == special.ident || name == special.sccs || directive.end == at + 1) {
                directive.kind = DirectiveKind::ignored;
            } else {
                directive.operand = name == special.embed ? 0 : name;
                directive.fault = name == special.embed ? "#embed, whose file's bytes forge does not read" : "directive that is none of the language:";
            }
            // A conditional on a macro has that macro's name and nothing more; an #else and an
            // #endif have nothing after them.
            const bool onName = directive.kind == DirectiveKind::ifdef || directive.kind == DirectiveKind::ifndef || directive.kind == DirectiveKind::elifdef ||
                                directive.kind == DirectiveKind::elifndef;
            if (onName && directive.operand == 0) {
                directive.fault = "condition on a macro without the macro's name";
            } else if (onName && directive.end > at + 3) {
                directive.fault = "more than a macro name in the condition on";
            } else if ((directive.kind == DirectiveKind::elseArm || directive.kind == DirectiveKind::endif) && directive.end > at + 2) {
                directive.fault = "tokens after an #else or #endif";
                directive.operand = 0;
            }
            file.directives.push_back(directive);
            at = directive.end - 1;
        }
        const std::uint32_t directives = static_cast<std::uint32_t>(file.directives.size());
        for (std::uint32_t arm : unclosed)
            file.directives[arm].next = directives;

        // An include guard: the file is one `#ifndef G` (or `#if !defined(G)`) group that starts by
        // defining G. Such a file adds nothing where G is defined, so it is not walked again.
        if (directives > 1 && file.directives[0].first == 0) {
            const Directive& first = file.directives[0];
            std::uint32_t guard = first.kind == DirectiveKind::ifndef ? first.operand : 0;
            if (first.kind == DirectiveKind::ifCondition && first.end - first.first >= 5 && isPunctuator(tokens[2], Punctuator::exclaim) &&
                tokens[3].spelling == special.defined) {
                const bool parenthesis = isPunctuator(tokens[4], Punctuator::leftParen);
                if (first.end - first.first == (parenthesis ? 7u : 5u) && (tokens[4 + parenthesis].flags & tokenWord))
                    guard = tokens[4 + parenthesis].spelling;
            }
            const Directive& second = file.directives[1];
            if (guard != 0 && second.kind == DirectiveKind::define && second.first == first.end && file.macros[second.operand].name == guard &&
                first.next < directives && file.directives[first.next].kind == DirectiveKind::endif && file.directives[first.next].end == count)
                file.guard = guard;
        }
        scanSeconds += secondsSince(start);
    }

    SourceNames& names;
    std::vector<std::unique_ptr<SourceFile>> files;
    // A path to its files, one for each dialect it was read in; a text to its predefined file.
    std::unordered_map<std::string_view, std::vector<std::uint32_t>, TextHash, std::equal_to<>> byPath;
    std::unordered_map<std::string_view, std::uint32_t, TextHash, std::equal_to<>> byText;
    std::vector<bool> defined;       // by name: some file defines it
    std::vector<std::uint32_t> unclosed; // scan's conditionals not yet closed, each by its last arm
};

// The files of the repository, for the include no directory answers. root: its top level, '/'
// separators. Listed when first asked: every file git tracks, or outside git every file below root
// that no .gitignore names.
class Repository
{
public:
    std::string root;
    bool git = false;
    std::string notGit;     // why git did not give the repository, when it did not
    std::string error;      // why the files could not be listed, once that was tried
    double listSeconds = 0; // what listing them took

    // Every file, absolute, those `sources` gives first; none when they cannot be listed, and
    // `error` then says why.
    std::span<const std::string> paths()
    {
        if (!std::exchange(listed, true)) {
            const auto start = std::chrono::steady_clock::now();
            if (git) {
                if (auto tracked = listTrackedFiles(root, [](std::string_view) { return true; })) {
                    for (FormatTarget& target : *tracked)
                        all.push_back(slashes(std::move(target.path)));
                } else {
                    error = tracked.error();
                }
            } else {
                const std::string start[] = { root };
                if (auto walked = walkPaths(start, true, std::max(1u, std::thread::hardware_concurrency()))) {
                    for (WalkedFile& file : walked->files)
                        all.push_back(slashes(std::move(file.display)));
                } else {
                    error = notListed() + ", and the walk in its place failed: " + walked.error();
                }
            }
            sourceCount = static_cast<std::size_t>(std::stable_partition(all.begin(), all.end(), [](const std::string& path) { return hasSourceExtension(path); }) - all.begin());
            for (std::uint32_t i = 0; i < all.size(); ++i)
                byName[std::string_view(all[i]).substr(all[i].rfind('/') + 1)].push_back(i);
            listSeconds = secondsSince(start);
        }
        return all;
    }

    // The C and C++ files among `paths`, in the order they were listed: what a run over the
    // repository reads.
    std::span<const std::string> sources()
    {
        return paths().first(sourceCount);
    }

    // The files whose path ends with name at a '/': how many, and the first one's path.
    std::pair<std::size_t, std::string_view> endingWith(std::string_view name)
    {
        std::pair<std::size_t, std::string_view> result;
        paths();
        const auto found = byName.find(name.substr(name.rfind('/') + 1));
        if (found != byName.end())
            for (std::uint32_t index : found->second) {
                const std::string_view path = all[index];
                if (path.size() > name.size() && path.ends_with(name) && path[path.size() - name.size() - 1] == '/' && result.first++ == 0)
                    result.second = path;
            }
        return result;
    }

    // The files were listed, by walking below root: git did not answer for it.
    bool walkedBelowRoot() const { return listed && !git && error.empty(); }

    // That git did not list the files, and why: the start of what is said of a walk below root.
    std::string notListed() const { return "git did not list the files (" + notGit + ")"; }

private:
    bool listed = false;
    std::vector<std::string> all;
    std::size_t sourceCount = 0; // how many of `all`, its first ones, are C or C++ files
    std::unordered_map<std::string_view, std::vector<std::uint32_t>, TextHash, std::equal_to<>> byName; // a file name to its files
};

// The directory of a file's name as a compiler has it: what stands before the name's last
// separator, `.` for a name without one.
std::string_view directoryOf(std::string_view name)
{
    for (std::size_t i = name.size(); i-- > 0;)
        if (isSeparator(name[i]))
            return name.substr(0, std::max<std::size_t>(i, 1));
    return ".";
}

// Whether mode reads each unit again without replay to compare (`SourceReplay`).
bool checksReplay(SourceReplay mode)
{
    return mode == SourceReplay::check || mode == SourceReplay::checkResource;
}

// One directory a unit's headers are searched in. path: absolute, `.` and `..` resolved. spelled:
// as the command names it, as clang names it (`directoryNamed`): what `__FILE__` starts with in a
// header found there. resource: the include directory of clang's resource directory, whose headers
// `SourceReplay::resource` replays.
struct IncludeRoot {
    std::string path;
    std::string spelled;
    bool resource = false;
    bool operator==(const IncludeRoot&) const = default;
};

// The directories of a unit's command in the order a header is searched for in them: those of
// -iquote, and from `angled` on those of -I, of -isystem and of -idirafter. A name in quotes is
// searched for in all of them, one in angle brackets from `angled` on.
struct IncludeRoots {
    std::vector<IncludeRoot> all;
    std::size_t angled = 0;
    bool operator==(const IncludeRoots&) const = default;
};

// Preprocesses one unit at a time: directives obeyed, macros expanded as the standard says (a macro
// is not expanded inside its own expansion, arguments are expanded before they are substituted
// unless `#` or `##` takes them), includes followed wherever they are found.
class Preprocessor
{
public:
    Preprocessor(SourceFiles& files, SourceNames& names, Repository& repository)
        : files(files), names(names), repository(repository), special(files.special)
    {
    }

    // Reads main into unit. predefined: the macros it starts with. roots: the directories its
    // includes are searched in; rootsId: a number that is the same for the same list. mainName:
    // what `__FILE__` is in main. mainDirectory: where main is as the unit is named, absolute, in
    // which its quoted includes are searched for first. answers: clang's to the questions a
    // condition of the unit may ask. trigraphs: what the unit's command says of them, none for
    // nothing.
    void run(SourceFile& main, SourceFile& predefined, const Answers& answers, const IncludeRoots& roots, std::uint32_t rootsId, std::string_view mainName,
             std::string_view mainDirectory, std::optional<bool> trigraphs, SourceUnit& unit)
    {
        this->unit = &unit;
        this->trigraphs = trigraphs;
        this->answers = &answers;
        this->roots = &roots;
        this->rootsId = rootsId;
        this->mainName = mainName;
        this->main = &main;
        importSeen = main.hasImport || predefined.hasImport;
        unit.tokens.clear();
        unit.invocations.assign(1, {});
        unit.arguments.clear();
        unit.branches.assign(1, {});
        unit.readings.assign(1, SourceReading{ main.id, 0, none32, none32, 0 });
        calls.assign(1, {});
        carries.clear();
        openCall = 0;
        unit.unresolved.clear();
        unit.ambiguous.clear();
        unit.included.clear();
        unit.lineChanges.clear();
        unit.undefinedTests.clear();
        unit.queries.clear();
        unit.unanswered.clear();
        unit.assumedHeaders.clear();
        unit.absentHeaders.clear();
        unit.problems.clear();
        unit.pieces.clear();
        unit.guesses.clear();
        unit.expansions = unit.includesResolved = unit.includesSkipped = unit.conditions = unit.definedFromExpansion = 0;
        unit.truncated = {};
        madeText = 0;
        for (std::uint32_t name : touched) {
            slots[name] = {};
            mayBe[name / 64] = 0; // every name of the word that has its bit was touched too
        }
        touched.clear();
        for (std::uint32_t file : onceFiles)
            once[file] = false;
        onceFiles.clear();
        stack.clear();
        conditionals.clear();
        scratch.clear();
        expanded.clear();
        bounds.clear();
        stopped = false;
        pragmaMade = false;
        pushedMacros.clear();
        frames.clear();
        frameKeys.clear();
        frameWrites.clear();
        frameOnce.clear();
        frameChildren.clear();
        bodiesToNote.clear();
        notingBodies = false;
        deepestStack = 0;
        depth = 0;
        argumentsOf = 0;
        includeDepth = 1;
        counter = 0;
        // Every unit of one configuration starts alike: the lines it starts with are obeyed for the
        // first, and what they leave is copied for each one after.
        if (const auto [start, first] = starts.try_emplace(&predefined); first) {
            const std::uint32_t builtins[] = { special.line, special.file, special.counter, special.date, special.time,
                                               special.hasInclude, special.hasIncludeNext, special.hasEmbed, special.baseFile, special.fileName,
                                               special.includeLevel, special.timestamp, special.pragmaOperator };
            for (std::uint32_t name : builtins)
                slot(name).builtin = name;
            for (std::uint32_t query = 0; query < std::size(compilerQueries); ++query)
                slot(special.firstQuery + query).builtin = special.firstQuery + query;
            // clang has the question about an attribute of the unit's own language only.
            slot(main.mode.c ? special.cppAttribute : special.cAttribute).builtin = 0;
            runDirectives(predefined);
            microsoft = macroOf(special.microsoftVersion) != nullptr;
            if (microsoft)
                slot(special.microsoftPragma).builtin = special.microsoftPragma;
            const Macro* version = macroOf(special.cVersion);
            strictC = macroOf(special.strict) != nullptr && version != nullptr && version->body < version->bodyEnd &&
                      version->file->tokens[version->body].value >= 199901;
            std::ranges::sort(touched);
            touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
            for (std::uint32_t name : touched)
                start->second.slots.emplace_back(name, slots[name]);
            start->second.problems = unit.problems;
            start->second.microsoft = microsoft;
            start->second.strictC = strictC;
        } else {
            for (const auto& [name, state] : start->second.slots)
                slot(name) = state;
            unit.problems = start->second.problems;
            microsoft = start->second.microsoft;
            strictC = start->second.strictC;
        }
        unit.macrosDefined = 0; // those are the command's and the host's, not the unit's
        unit.tokens.reserve(main.tokens.size());
        unreadTrigraphs(main);
        stack.push_back(Context{ .tokens = &main.tokens,
                                 .end = static_cast<std::uint32_t>(main.tokens.size()),
                                 .file = &main,
                                 .name = names.id(mainName),
                                 .directory = names.id(mainDirectory) });
        expand(unit.tokens, 0, Mode::top);
        closeCall();
        // A reading that a limit cut short ends where the unit does.
        for (SourceReading& reading : unit.readings)
            if (reading.endToken == none32)
                reading.endToken = static_cast<std::uint32_t>(unit.tokens.size());
    }

    // Whether the unit read so far can hold the word `import`: a file it read has it, or a `##`
    // made it. Without it nothing of a module's header is to be folded (`Session::fold`), and a
    // pass over the unit's tokens is spared.
    bool importSeen = false;

    // `SourceSession::preprocess`'s arm: the one each conditional of the unit's own file takes
    // (forcedArmOf), none32 for the arms the macros give.
    std::uint32_t forcedArm = none32;

    // How the files a unit includes again are read (`SourceSession::replay`), and what replay did
    // in the session: inclusions replayed, inclusions read, of those the variants kept and the
    // readings not kept, and the seconds spent matching keys and copying records.
    SourceReplay replayMode = SourceReplay::off;
    struct ReplayCounts {
        std::size_t replayed = 0;
        std::size_t read = 0;
        std::size_t kept = 0;
        std::size_t notKept = 0;
        double verifySeconds = 0;
        double copySeconds = 0;
    } replayCounts;

private:
    // What a name is in the unit. disabled: its macro is being expanded, so it is not expanded
    // again. builtin: the name itself for one the preprocessor computes (`__LINE__`).
    struct Slot {
        const Macro* macro = nullptr;
        std::uint32_t builtin = 0;
        bool disabled = false;
    };

    // Where tokens are read from: a file's text, or (file null) a run of tokens an expansion made.
    // at, end: what is left of it. macro: the name to enable again when it ends. directive: the
    // file's next one. conditionalBase: where the file's open conditionals start in `conditionals`.
    // branch: the branch its `#include` stands in. root: the include directory the file was found
    // in, -1 for one found otherwise. name: what `__FILE__` is in the file, as clang spells it: the
    // unit's name, and for a header the directory it was found in as that was named, a separator
    // and the header's name as the `#include` has it. directory: where the file was found,
    // absolute, in which its quoted includes are searched for first; it is not always where the
    // file is, which a link may put elsewhere. lineDelta, presumedName: what the file's last
    // `#line` adds to a line's number and the file name it gave, 0 for none. lineChange: the unit's
    // record of that `#line` plus one, 0 before any. reading: the unit's record of the file's
    // reading.
    struct Context {
        const std::vector<SourceToken>* tokens = nullptr;
        std::uint32_t at = 0;
        std::uint32_t end = 0;
        std::uint32_t macro = 0;
        SourceFile* file = nullptr;
        std::uint32_t directive = 0;
        std::uint32_t conditionalBase = 0;
        std::uint32_t branch = 0;
        std::int32_t root = -1;
        std::uint32_t name = 0;
        std::uint32_t directory = 0;
        std::int64_t lineDelta = 0;
        std::uint32_t presumedName = 0;
        std::uint32_t lineChange = 0;
        std::uint32_t reading = 0;
        std::uint32_t release = none32; // of a macro's replacement: where its call's tokens start in `scratch`
        bool framed = false;            // of a file: read under a frame (`beginFrame`)
    };

    // An open conditional. branch: its current arm, 0 where no tokens are kept. parentActive: the
    // text around it is read. taken: one of its arms so far was. active: the current one is.
    // elseSeen: its `#else` was met. opened: where the `#` of its `#if` is in the file. arm: the
    // current arm's number, 0 at the `#if`. forced: the arm it takes whatever its conditions say
    // (forcedArmOf), none32 when they decide.
    struct Conditional {
        std::uint32_t branch = 0;
        bool parentActive = false;
        bool taken = false;
        bool active = false;
        bool elseSeen = false;
        std::uint32_t opened = 0;
        std::uint32_t arm = 0;
        std::uint32_t forced = none32;
    };

    // The arm forcedArm makes the conditional whose `#if` is file's directive number index take:
    // forcedArm, or its last when it has fewer arms (`#ifdef FOO` alone has one, which every forced
    // reading then opens, and so whatever is nested in it); none32 when its conditions decide, as
    // they do without forcedArm and in every file the unit includes. The arms are counted along the
    // directives' `next`, only when an arm is forced.
    std::uint32_t forcedArmOf(const SourceFile& file, std::uint32_t index) const
    {
        if (forcedArm == none32 || &file != main)
            return none32;
        std::uint32_t last = 0;
        for (std::uint32_t at = file.directives[index].next; last < forcedArm && at < file.directives.size(); at = file.directives[at].next) {
            const DirectiveKind kind = file.directives[at].kind;
            if (kind != DirectiveKind::elif && kind != DirectiveKind::elifdef && kind != DirectiveKind::elifndef && kind != DirectiveKind::elseArm)
                break;
            ++last;
        }
        return std::min(forcedArm, last);
    }

    // The file being read: the innermost context that is a file's, null while the lines a unit
    // starts with are obeyed.
    Context* fileContext()
    {
        for (std::size_t i = stack.size(); i-- > 0;)
            if (stack[i].file != nullptr)
                return &stack[i];
        return nullptr;
    }

    // What `expand` is reading: the unit's text, text of an expansion, or a condition, where the
    // operand of `defined` is left as it is.
    enum class Mode { top,
                      text,
                      condition };

    struct Value {
        std::uint64_t bits = 0;
        bool isUnsigned = false;
    };

    Slot& slot(std::uint32_t name)
    {
        if (name >= slots.size()) {
            slots.resize(name + 1);
            mayBe.resize(name / 64 + 1);
        }
        mayBe[name / 64] |= std::uint64_t{ 1 } << (name % 64);
        touched.push_back(name);
        return slots[name];
    }

    // Whether token is a word whose slot may hold something: a macro or one of the preprocessor's
    // own names, to be looked at one by one.
    bool mayExpand(const SourceToken& token) const
    {
        return (token.flags & (tokenWord | tokenNoExpand)) == tokenWord && token.spelling < slots.size() &&
               (mayBe[token.spelling / 64] >> (token.spelling % 64) & 1) != 0;
    }

    // Gives the unit the tokens of the file being read, up to its next directive or to the next
    // word that may expand, in one piece: nothing is done to them one by one, and they are most of
    // a unit's tokens (all of nektar++ 5.0.3: 5.71 s one by one, 4.62 s so; interleaved runs on a
    // loaded machine, the fastest of 5, 2026-12-13). No more of them than the unit has room for:
    // the limit is then named at the token after.
    void copyRun()
    {
        Context& context = stack.back();
        const SourceFile& file = *context.file;
        const bool inside = conditionals.size() > context.conditionalBase;
        if (stopped || (inside && !conditionals.back().active))
            return;
        const std::uint32_t stopAt = context.directive < file.directives.size() ? file.directives[context.directive].first : context.end;
        const std::size_t room = expandedTokenLimit - std::min(expandedTokenLimit, unit->tokens.size());
        const std::uint32_t most = static_cast<std::uint32_t>(std::min<std::size_t>(stopAt, context.at + room));
        std::uint32_t end = context.at;
        while (end < most && !mayExpand(file.tokens[end]))
            ++end;
        if (end == context.at)
            return;
        // The call before these tokens has all its tokens.
        closeCall();
        const std::size_t first = unit->tokens.size();
        unit->tokens.insert(unit->tokens.end(), file.tokens.begin() + context.at, file.tokens.begin() + end);
        if (const std::uint32_t branch = inside ? conditionals.back().branch : context.branch; branch != 0)
            for (std::size_t i = first; i < unit->tokens.size(); ++i)
                unit->tokens[i].branch = branch;
        context.at = end;
    }

    const Macro* macroOf(std::uint32_t name) const { return name < slots.size() ? slots[name].macro : nullptr; }

    // Whether name is a macro; the condition at hand remembers each name that is not.
    bool isDefined(std::uint32_t name)
    {
        note(name);
        if (name < slots.size() && (slots[name].macro != nullptr || slots[name].builtin != 0))
            return true;
        if (std::ranges::find(undefinedNames, name) == undefinedNames.end())
            undefinedNames.push_back(name);
        return false;
    }

    // Names a problem where the token at stands in the program's text.
    void problem(const SourceToken& at, std::string_view what, std::uint32_t name = 0)
    {
        const SourcePlace where = unit->place(at);
        unit->problems.push_back(SourceProblem{ where.file, where.begin, what, name });
    }

    // Whether two definitions of one name are the same definition, which the language lets a unit
    // hold twice: the same kind and parameters, and the same tokens with white space between the
    // same ones.
    static bool sameDefinition(const Macro& a, const Macro& b)
    {
        const auto parameters = [](const Macro& macro) { return std::span<const std::uint32_t>(macro.file->parameters.data() + macro.firstParameter, macro.parameterCount); };
        if (a.functionLike != b.functionLike || a.variadic != b.variadic || a.bodyEnd - a.body != b.bodyEnd - b.body || !std::ranges::equal(parameters(a), parameters(b)))
            return false;
        for (std::uint32_t i = 0; i < a.bodyEnd - a.body; ++i) {
            const SourceToken& left = a.file->tokens[a.body + i];
            const SourceToken& right = b.file->tokens[b.body + i];
            if (left.spelling != right.spelling || (i > 0 && ((left.flags ^ right.flags) & tokenSpaceBefore)))
                return false;
        }
        return true;
    }

    // Ends the reading of the unit: every loop stops at its next token.
    void stop(std::string_view why)
    {
        if (!stopped)
            unit->truncated = why;
        stopped = true;
        unkept();
    }

    // Whether tokens can take count more within the unit's limit. When they cannot the unit stops
    // and the caller writes nothing: no buffer grows past the limit before that is seen.
    bool room(const std::vector<SourceToken>& tokens, std::size_t count = 1)
    {
        if (tokens.size() + count <= expandedTokenLimit)
            return true;
        stop("more than 4194304 tokens");
        return false;
    }

    // Whether a `#` or a `##` may make size more bytes of text in this unit, which are then
    // counted; the unit stops when it may not.
    bool textRoom(std::size_t size)
    {
        if (size <= madeTextLimit - madeText) {
            madeText += size;
            return true;
        }
        stop("more than 16777216 bytes of text made by # and ##");
        return false;
    }

    // The next token to expand, false when the contexts above floor are read to their ends. A
    // file's directives are obeyed on the way, and the tokens of its inactive branches go straight
    // to the unit, marked with their branch.
    bool lex(SourceToken& token, std::size_t floor)
    {
        while (stack.size() > floor && !stopped) {
            Context& context = stack.back();
            if (context.file == nullptr) {
                if (context.at < context.end) {
                    token = (*context.tokens)[context.at++];
                    return true;
                }
                if (context.macro != 0)
                    slots[context.macro].disabled = false;
                // A replacement that is still the last thing in `scratch` gives its room back, and
                // that of its call's tokens: a macro that doubles then holds one branch at a time.
                if (context.release != none32 && context.end == scratch.size() && scratchHeld == 0)
                    scratch.resize(context.release);
                stack.pop_back();
                continue;
            }
            SourceFile& file = *context.file;
            const bool inside = conditionals.size() > context.conditionalBase;
            const std::uint32_t branch = inside ? conditionals.back().branch : context.branch;
            const std::uint32_t stopAt = context.directive < file.directives.size() ? file.directives[context.directive].first : context.end;
            if (context.at < stopAt) {
                if (!inside || conditionals.back().active) {
                    token = file.tokens[context.at++];
                    token.branch = branch;
                    return true;
                }
                // Outside a call's arguments these tokens stand after the call before them.
                if (argumentsOf == 0)
                    closeCall();
                if (!room(unit->tokens, stopAt - context.at))
                    break;
                const std::size_t first = unit->tokens.size();
                unit->tokens.insert(unit->tokens.end(), file.tokens.begin() + context.at, file.tokens.begin() + stopAt);
                for (std::size_t i = first; i < unit->tokens.size(); ++i) {
                    unit->tokens[i].branch = branch;
                    unit->tokens[i].flags |= tokenInactive;
                }
                context.at = stopAt;
            } else if (context.directive < file.directives.size()) {
                const std::uint32_t index = context.directive++;
                context.at = file.directives[index].end;
                ++directiveDepth;
                handle(file, index, context.conditionalBase, context.branch, true);
                --directiveDepth;
                if (std::exchange(pragmaMade, false)) {
                    token = pragmaToken;
                    return true;
                }
            } else {
                // A block comment that never closes takes the rest of the file; under a branch that
                // is not read it is that branch's text, and the conditional is what does not close.
                if (file.unclosedComment != none32 && (conditionals.size() == context.conditionalBase || conditionals.back().active))
                    unit->problems.push_back(SourceProblem{ file.id, file.unclosedComment, "block comment that never closes" });
                // A conditional the file leaves open ends with the file, and is named.
                for (std::size_t open = conditionals.size(); open > context.conditionalBase; --open)
                    unit->problems.push_back(SourceProblem{ file.id, conditionals[open - 1].opened, "conditional without its #endif" });
                conditionals.resize(context.conditionalBase);
                if (context.lineChange != 0)
                    unit->lineChanges[context.lineChange - 1].endToken = static_cast<std::uint32_t>(unit->tokens.size());
                if (argumentsOf == 0)
                    closeCall();
                unit->readings[context.reading].endToken = static_cast<std::uint32_t>(unit->tokens.size());
                --includeDepth;
                const bool framed = context.framed;
                stack.pop_back();
                if (framed)
                    endFrame();
            }
        }
        return false;
    }

    // Whether the next token the contexts above floor hold is `(`, with nothing read: the question
    // a function-like macro's name asks. A directive or the end of a file after the name ends the
    // search, as in clang, so no directive is obeyed before the name itself is written out.
    bool parenthesisNext(std::size_t floor) const
    {
        for (std::size_t i = stack.size(); i > floor; --i) {
            const Context& context = stack[i - 1];
            if (context.file == nullptr) {
                if (context.at < context.end)
                    return isPunctuator((*context.tokens)[context.at], Punctuator::leftParen);
                continue;
            }
            const std::vector<Directive>& directives = context.file->directives;
            const std::uint32_t stopAt = context.directive < directives.size() ? directives[context.directive].first : context.end;
            return context.at < stopAt && isPunctuator(context.file->tokens[context.at], Punctuator::leftParen);
        }
        return false;
    }

    // Expands what the contexts above floor hold onto out.
    void expand(std::vector<SourceToken>& out, std::size_t floor, Mode mode)
    {
        SourceToken token;
        int kept = 0; // in a condition: 2 after `defined`, 1 on its operand without parentheses, and then
        int nesting = 0; // how deep in its parentheses
        for (;;) {
            // Between two tokens of a file's own text no expansion is alive: its tokens can go.
            if (mode == Mode::top && !stack.empty() && stack.back().file != nullptr) {
                scratch.clear();
                copyRun();
            }
            if (!lex(token, floor))
                break;
            // A token of a file's own text: the call before it has all its tokens.
            if (mode == Mode::top && token.invocation == 0 && !(token.flags & tokenBody))
                closeCall();
            if (kept != 0) {
                if (isPunctuator(token, Punctuator::leftParen))
                    ++nesting;
                else if (isPunctuator(token, Punctuator::rightParen))
                    --nesting;
                kept = nesting > 0 ? 1 : 0;
            } else if (mode == Mode::condition && (token.flags & tokenWord) && token.spelling == special.defined) {
                kept = 2;
                nesting = 0;
            } else if (mayExpand(token)) {
                note(token.spelling);
                const Slot found = slots[token.spelling];
                if (found.macro != nullptr) {
                    if (found.disabled)
                        token.flags |= tokenNoExpand;
                    else if (invoke(token, *found.macro, out, floor))
                        continue;
                } else if (special.isFileQuestion(found.builtin) || special.isQuery(found.builtin)) {
                    if (ask(token, out, floor))
                        continue;
                } else if (found.builtin == special.pragmaOperator || found.builtin == special.microsoftPragma) {
                    pragmaOperator(token, out, floor);
                    continue;
                } else if (found.builtin != 0) {
                    token = computed(token);
                }
            }
            if (!room(out))
                break;
            out.push_back(token);
        }
    }

    // How many bytes the word token takes in the text it is written in: those of its spelling, and
    // those of the line splices inside it and of each universal character name it is spelled with
    // (`\u` and four digits, `\U` and eight, or `\u{...}` and `\N{...}` to their brace). 0 for a
    // token no text holds.
    std::uint32_t writtenLength(const SourceToken& token)
    {
        const std::string_view spelling = names.text(token.spelling);
        if (token.origin != TokenOrigin::written)
            return 0;
        if (!(token.flags & tokenSpliced))
            return static_cast<std::uint32_t>(spelling.size());
        const std::string_view text = files.at(token.file).text;
        std::size_t at = token.offset;
        for (std::size_t spelled = 0; spelled < spelling.size() && at < text.size();) {
            if (text[at] != '\\') {
                ++at;
                ++spelled;
                continue;
            }
            // A backslash in a word starts a line splice, with blanks before the line's end as
            // `lexSource` takes them, or a universal character name, spelled as the character's
            // bytes.
            std::size_t end = at + 1;
            while (end < text.size() && (text[end] == ' ' || text[end] == '\t' || text[end] == '\v' || text[end] == '\f'))
                ++end;
            if (end < text.size() && text[end] == '\n') {
                at = end + 1;
                continue;
            }
            const unsigned char lead = static_cast<unsigned char>(spelling[spelled]);
            const std::size_t brace = at + 2 < text.size() && text[at + 2] == '{' ? text.find('}', at + 3) : std::string_view::npos;
            at = brace != std::string_view::npos ? brace + 1 : at + (at + 1 < text.size() && text[at + 1] == 'U' ? 10 : 6);
            spelled += lead < 0x80 ? 1 : lead < 0xE0 ? 2
                                     : lead < 0xF0   ? 3
                                                     : 4;
        }
        return static_cast<std::uint32_t>(std::min(at, text.size())) - token.offset;
    }

    // Gives the call in a file's own text that is being replaced, if any, the tokens of the unit so
    // far: its replacement is read to its end.
    void closeCall()
    {
        if (openCall != 0)
            unit->invocations[openCall].endToken = static_cast<std::uint32_t>(unit->tokens.size());
        openCall = 0;
    }

    // Whether the unit can record count more calls; it stops when it cannot, and the caller records
    // none.
    bool callRoom(std::size_t count = 1)
    {
        if (!stopped && unit->invocations.size() + count <= expandedTokenLimit)
            return true;
        stop("more than 4194304 macro calls");
        return false;
    }

    // What the unit's records of calls do not say. depth: how many parents the call has. jump: one
    // of its parents, or itself for a call without one (`callUnder`). closed: it has arguments, so
    // its text ends with a `)`.
    struct CallState {
        std::uint32_t depth = 0;
        std::uint32_t jump = 0;
        bool closed = false;
    };

    // What `calls` has for a new call numbered id under parent. Its jump is its parent's jump's
    // jump when the two jumps above it are equally long, else its parent: the parents of a call are
    // then searched in a number of steps logarithmic in its depth (`isInside`), where a walk up the
    // parents is as long as the calls are deep, and a macro that calls itself through another over
    // and over goes as deep as its text is long.
    CallState callUnder(std::uint32_t id, std::uint32_t parent, bool closed) const
    {
        if (parent == 0)
            return CallState{ 0, id, closed };
        const std::uint32_t near = calls[parent].jump;
        const std::uint32_t far = calls[near].jump;
        const bool equallyLong = calls[parent].depth - calls[near].depth == calls[near].depth - calls[far].depth;
        return CallState{ calls[parent].depth + 1, equallyLong ? far : parent, closed };
    }

    // Starts the record of a call of the macro named macro by the token name and returns its
    // number, 0 when the unit has no room for one more. definition: the macro, null for a name the
    // preprocessor computes.
    std::uint32_t beginInvocation(const SourceToken& name, std::uint32_t macro, const Macro* definition = nullptr)
    {
        if (!callRoom())
            return 0;
        const std::uint32_t id = static_cast<std::uint32_t>(unit->invocations.size());
        const std::uint32_t parent = name.invocation;
        SourceInvocation invocation;
        invocation.macro = macro;
        invocation.file = invocation.endFile = name.file;
        invocation.begin = name.offset;
        invocation.end = name.offset + writtenLength(name);
        invocation.parent = parent;
        // A name the program's text holds is the call's own text; one a macro gave stands for the
        // text that macro's call stands for.
        invocation.written = parent == 0 || !(name.flags & tokenBody) ? id : unit->invocations[parent].written;
        invocation.outer = parent == 0 ? id : unit->invocations[parent].outer;
        invocation.inDirective = parent == 0 ? directiveDepth != 0 : unit->invocations[parent].inDirective;
        if (definition != nullptr) {
            invocation.definitionFile = definition->file->id;
            invocation.definition = definition->file->tokens[definition->place].offset;
        }
        invocation.firstArgument = static_cast<std::uint32_t>(unit->arguments.size());
        if (parent == 0 && !invocation.inDirective) {
            closeCall();
            openCall = id;
            invocation.firstToken = invocation.endToken = static_cast<std::uint32_t>(unit->tokens.size());
        }
        unit->invocations.push_back(invocation);
        calls.push_back(callUnder(id, parent, false));
        ++unit->expansions;
        return id;
    }

    // The call numbered id ends with the token close, the `)` of its arguments. Text of the program
    // that a call a macro made took as arguments belongs to the text that macro's call stands for.
    void endInvocation(std::uint32_t id, const SourceToken& close)
    {
        SourceInvocation& call = unit->invocations[id];
        call.endFile = close.file;
        call.end = close.offset + 1;
        calls[id].closed = true;
        SourceInvocation& site = unit->invocations[call.written];
        if (!(close.flags & tokenBody) && close.file == site.file && close.offset >= site.end) {
            site.end = close.offset + 1;
            calls[call.written].closed = true;
        }
    }

    // Whether the call numbered id is inside the one numbered outer: outer is one of its parents.
    // Each step takes the jump when that does not pass outer's depth, else the parent.
    bool isInside(std::uint32_t id, std::uint32_t outer) const
    {
        const std::uint32_t depth = calls[outer].depth;
        if (depth >= calls[id].depth)
            return false;
        while (calls[id].depth > depth)
            id = calls[calls[id].jump].depth >= depth ? calls[id].jump : unit->invocations[id].parent;
        return id == outer;
    }

    // The invocation of a token that the call numbered id takes as an argument and that had the
    // invocation prior before. That is id when prior is none or a call id is inside, which the
    // parents of id name already. Any other call was replaced before id took its tokens, and the
    // parents of id do not name it: a record that stands for it under id is made
    // (`SourceInvocation::copyOf`), once for the call, and one for each of its parents that id is
    // not inside either, so that the token still names every call it went through.
    std::uint32_t carried(std::uint32_t prior, std::uint32_t id)
    {
        if (prior == 0 || id == 0)
            return id;
        if (carries.size() < unit->invocations.size())
            carries.resize(unit->invocations.size());
        carryChain.clear();
        std::uint32_t top = id;
        for (std::uint32_t at = prior; at != 0; at = unit->invocations[at].parent) {
            if (carries[at].first == id) {
                top = carries[at].second;
                break;
            }
            if (isInside(id, at))
                break;
            carryChain.push_back(at);
        }
        if (!callRoom(carryChain.size()))
            return id;
        for (; !carryChain.empty(); carryChain.pop_back()) {
            const std::uint32_t original = carryChain.back();
            const std::uint32_t number = static_cast<std::uint32_t>(unit->invocations.size());
            SourceInvocation copy = unit->invocations[original];
            copy.copyOf = copy.copyOf != 0 ? copy.copyOf : original;
            copy.parent = top;
            copy.outer = unit->invocations[id].outer;
            copy.firstToken = copy.endToken = 0;
            if (copy.written == original)
                copy.written = number;
            unit->invocations.push_back(copy);
            calls.push_back(callUnder(number, top, calls[original].closed));
            carries.resize(unit->invocations.size());
            carries[original] = { id, number };
            top = number;
        }
        carries[prior] = { id, top };
        return top;
    }

    // token made a token of invocation number id, the call the token name started: a token of the
    // macro's body, written where the `#define` has it, or one the call made, as origin says.
    SourceToken inBody(SourceToken token, std::uint32_t id, const SourceToken& name, TokenOrigin origin = TokenOrigin::written) const
    {
        token.invocation = id;
        token.branch = name.branch;
        token.flags = static_cast<std::uint8_t>((token.flags & ~tokenLineStart) | tokenBody);
        token.origin = origin;
        return token;
    }

    // token as a literal of the class and value given, spelled text.
    SourceToken literalToken(SourceToken token, LiteralClass literal, std::uint64_t value, std::string_view text)
    {
        token.kind = TokenKind::literal;
        token.literal = literal;
        token.punctuator = Punctuator::none;
        token.value = value;
        token.suffix = 0;
        token.spelling = names.id(text);
        token.flags &= static_cast<std::uint8_t>(~(tokenWord | tokenNoExpand));
        return token;
    }

    // token as the integer literal spelled text.
    SourceToken numberToken(const SourceToken& token, std::string_view text)
    {
        const Number number = parseNumber(text, main->mode);
        return literalToken(token, number.literal, number.value, text);
    }

    // Reads what stands between the parentheses after the token name onto `expanded`: as it is
    // written, or with expands as a macro's argument is expanded. False, with nothing read, when no
    // parenthesis follows name. closed: the closing parenthesis was there. id: the record of the
    // call name starts, which the tokens read are arguments of.
    bool operandOf(const SourceToken& name, std::size_t floor, bool expands, bool& closed, std::uint32_t id)
    {
        SourceToken token;
        if (!parenthesisNext(floor) || !lex(token, floor))
            return false;
        const std::uint32_t operand = static_cast<std::uint32_t>(scratch.size());
        const std::uint32_t outerCall = std::exchange(argumentsOf, name.spelling);
        // The replacement the parenthesis came from may end at the next token read, before any
        // token stands at operand: its part of `scratch` is kept until the operand is read.
        ++scratchHeld;
        for (int nesting = 0; lex(token, floor);) {
            nesting += isPunctuator(token, Punctuator::leftParen) - isPunctuator(token, Punctuator::rightParen);
            if ((closed = nesting < 0))
                break;
            if ((token.flags & tokenWord) && token.spelling < slots.size() && slots[token.spelling].disabled)
                token.flags |= tokenNoExpand;
            if (!room(scratch))
                break;
            scratch.push_back(token);
        }
        --scratchHeld;
        argumentsOf = outerCall;
        if (closed)
            endInvocation(id, token);
        for (std::uint32_t i = operand; i < scratch.size(); ++i)
            scratch[i].invocation = carried(scratch[i].invocation, id);
        if (expands)
            expandScratch(operand, static_cast<std::uint32_t>(scratch.size()));
        else if (room(expanded, scratch.size() - operand))
            expanded.insert(expanded.end(), scratch.begin() + operand, scratch.end());
        scratch.resize(operand);
        return true;
    }

    // Names a file that holds a trigraph where the unit has them, as clang has it: as its command's
    // switch says (`trigraphs`), else C before 2023 and C++ before 2017, without gcc's or
    // Microsoft's dialect. forge does not read them, so the file is a problem, at its first.
    void unreadTrigraphs(const SourceFile& file)
    {
        const SourceMode& mode = main->mode;
        if (!trigraphs.value_or(!mode.gnu && !mode.microsoft && mode.standard < (mode.c ? 202311u : 201703u)))
            return;
        for (std::size_t at = file.text.find("??"); at != std::string::npos && at + 2 < file.text.size(); at = file.text.find("??", at + 1))
            if (std::string_view("=/'()!<>-").find(file.text[at + 2]) != std::string_view::npos) {
                unit->problems.push_back(SourceProblem{ file.id, static_cast<std::uint32_t>(at), "trigraph, which forge does not read" });
                return;
            }
    }

    // Marks the file numbered file as read once a unit: its `#pragma once` or an `#import` of it.
    void readOnce(std::uint32_t file)
    {
        if (file >= once.size())
            once.resize(file + 1);
        once[file] = true;
        onceFiles.push_back(file);
    }

    // Obeys the pragma whose tokens after the word `pragma` are given. `once` and Microsoft's
    // `push_macro` and `pop_macro` change how the unit is read. Any other is the program's: it is
    // made one token, its text, standing where the token place does, in branch, and the result is
    // true.
    bool pragma(std::span<const SourceToken> tokens, const SourceToken& place, std::uint32_t branch, SourceToken& made)
    {
        const std::uint32_t word = !tokens.empty() && (tokens[0].flags & tokenWord) ? tokens[0].spelling : 0;
        if (word == special.once) {
            // The file being read, which is not the one a `_Pragma` from a macro is written in.
            if (const Context* reading = fileContext())
                obeyOnce(reading->file->id);
            return false;
        }
        if (word == special.pushMacro || word == special.popMacro) {
            // `("NAME")` and nothing else, a plain string: clang obeys nothing else, with an error.
            const bool spelled = tokens.size() == 4 && isPunctuator(tokens[1], Punctuator::leftParen) && isPunctuator(tokens[3], Punctuator::rightParen) &&
                                 tokens[2].literal == LiteralClass::string && tokens[2].suffix == 0 && names.text(tokens[2].spelling).starts_with('"');
            if (!spelled) {
                problem(place, "no string in parentheses after the pragma", word);
                return false;
            }
            const std::string_view quoted = names.text(tokens[2].spelling);
            const std::uint32_t name = names.id(quoted.substr(1, quoted.size() - 2));
            const auto pushed = std::find_if(pushedMacros.rbegin(), pushedMacros.rend(), [&](const Pushed& entry) { return entry.name == name; });
            // A push keeps the macro the reading has, which its key then holds; a pop gives back
            // what a push kept. A reading whose pop takes what a push before it kept, or that finds
            // none, rests on the unit's other readings and is not kept; one that leaves a push open
            // is not kept either (`endFrame`). One that pops what it pushed itself leaves the name
            // as it found it, and is kept: clang's intrin.h, through ucrt's stdlib.h and
            // corecrt_malloc.h, does. Such a pop notes no write: `keep` records each name the
            // reading wrote with the macro its slot has where the reading ends, not as it was at
            // the write, and between the push and the pop the slot changes only by a write the
            // reading notes (a `#define`, an `#undef`, a reading within it), so that what the pop
            // gives back is either what such a write recorded or what the slot had all along.
            note(name);
            if (word == special.pushMacro) {
                pushedMacros.push_back({ name, slot(name).macro, slot(name).builtin });
            } else if (pushed == pushedMacros.rend()) {
                unkept();
                problem(place, "pop_macro without a push_macro of", name);
            } else {
                const std::size_t index = static_cast<std::size_t>(pushedMacros.rend() - pushed) - 1;
                for (Frame& frame : frames)
                    if (frame.pushed > index)
                        frame.kept = false;
                // A built-in one comes back too: `__LINE__` kept and then undefined.
                slot(name).macro = pushed->macro;
                slot(name).builtin = pushed->builtin;
                pushedMacros.erase(std::next(pushed).base());
            }
            return false;
        }
        built.clear();
        for (const SourceToken& token : tokens) {
            if (!built.empty() && (token.flags & (tokenSpaceBefore | tokenLineStart)))
                built += ' ';
            built += names.text(token.spelling);
        }
        made = literalToken(place, LiteralClass::none, 0, built);
        made.kind = TokenKind::pragma;
        made.branch = branch;
        return true;
    }

    // Obeys a `_Pragma("...")` or Microsoft's `__pragma(...)`, which the token name starts, as the
    // `#pragma` line it stands for; the token that leaves to the program goes onto out. The name
    // without its parentheses, or a `_Pragma` with anything but one string between them, is a
    // problem and leaves the program, as in clang.
    void pragmaOperator(const SourceToken& name, std::vector<SourceToken>& out, std::size_t floor)
    {
        const std::size_t mark = expanded.size();
        bool closed = false;
        // The name is replaced whatever follows it, so it is a call whatever follows it.
        const std::uint32_t id = beginInvocation(name, name.spelling);
        bool good = operandOf(name, floor, true, closed, id) && closed;
        std::span<const SourceToken> tokens(expanded.data() + mark, expanded.size() - mark);
        if (good && name.spelling == special.pragmaOperator) {
            good = tokens.size() == 1 && tokens[0].literal == LiteralClass::string && tokens[0].suffix == 0;
            if (good) {
                // The pragma's line is the string's characters, without its prefix and quotes and
                // without the backslash before a quote or a backslash.
                const std::string_view spelled = names.text(tokens[0].spelling);
                const std::size_t quote = spelled.find('"');
                pragmaText.clear();
                if (quote > 0 && spelled[quote - 1] == 'R') {
                    const std::size_t open = spelled.find('(');
                    pragmaText = spelled.substr(open + 1, spelled.rfind(')') - open - 1);
                } else {
                    for (std::size_t i = quote + 1; i + 1 < spelled.size(); ++i) {
                        if (spelled[i] == '\\' && (spelled[i + 1] == '"' || spelled[i + 1] == '\\'))
                            ++i;
                        pragmaText += spelled[i];
                    }
                }
                pragmaTokens.clear();
                lexSource(pragmaText, name.file, main->mode, names, pragmaTokens);
                tokens = pragmaTokens;
            }
        }
        SourceToken made;
        const bool kept = good && pragma(tokens, name, name.branch, made);
        if (!good)
            problem(name, "no pragma in parentheses after", name.spelling);
        expanded.resize(mark);
        if (kept && room(out))
            out.push_back(inBody(made, id, name, TokenOrigin::computed));
    }

    // Replaces a question to the compiler, which the token name starts, by its answer: a number on
    // out. False when name starts none: no parenthesis follows it, or it asks for a file outside a
    // directive, which clang does not take either.
    bool ask(const SourceToken& name, std::vector<SourceToken>& out, std::size_t floor)
    {
        const bool aboutFile = special.isFileQuestion(name.spelling);
        if (aboutFile && directiveFile == nullptr) {
            problem(name, "question outside a directive:", name.spelling);
            return false;
        }
        // What stands between the parentheses is expanded where the question is about a file or an
        // attribute.
        if (!parenthesisNext(floor))
            return false;
        const std::size_t mark = expanded.size();
        bool closed = false;
        const std::uint32_t id = beginInvocation(name, name.spelling);
        operandOf(name, floor, aboutFile || special.expandsOperand(name.spelling), closed, id);
        const std::size_t outerCursor = std::exchange(cursor, mark);
        const bool outerMalformed = std::exchange(malformed, false);
        std::string_view answer = aboutFile ? fileQuestion(name) : compilerQuestion(name);
        if (!closed || malformed || cursor != expanded.size()) {
            // clang rejects the line it stands on: a condition is then false.
            const std::string_view what = closed ? "operand that cannot be read of" : "no closing parenthesis for";
            if (conditionAt != nullptr)
                reject(name, what, name.spelling);
            else
                problem(name, what, name.spelling);
            answer = "0";
        }
        cursor = outerCursor;
        malformed = outerMalformed;
        expanded.resize(mark);
        if (room(out))
            out.push_back(numberToken(inBody(name, id, name, TokenOrigin::computed), answer));
        return true;
    }

    // What one of the names the preprocessor computes stands for where name is.
    SourceToken computed(const SourceToken& name)
    {
        const std::uint32_t id = beginInvocation(name, name.spelling);
        const SourceToken token = inBody(name, id, name, TokenOrigin::computed);
        const Context* reading = fileContext();
        // These depend on what else the unit read, which no reading's key holds.
        if (name.spelling == special.counter || name.spelling == special.includeLevel || name.spelling == special.baseFile)
            unkept();
        if (name.spelling == special.line || name.spelling == special.counter || name.spelling == special.includeLevel) {
            std::int64_t value = static_cast<std::int64_t>(includeDepth) - 1;
            // The line, moved by the file's last `#line`, of the text of the program the name
            // stands for: its own, or of the call a macro gave it under; as clang has it, where
            // that text's last token starts, the `)` of a call with arguments.
            if (name.spelling == special.line) {
                const std::uint32_t written = unit->invocations[id].written;
                const SourceInvocation& site = unit->invocations[written];
                value = static_cast<std::int64_t>(lineAndColumn(files.at(site.file).lines(), calls[written].closed ? site.end - 1 : site.begin).first) +
                        (reading != nullptr ? reading->lineDelta : 0);
            } else if (name.spelling == special.counter)
                value = static_cast<std::int64_t>(counter++);
            char digits[24];
            return numberToken(token, std::string_view(digits, std::to_chars(digits, digits + sizeof digits, value).ptr));
        }
        built.assign(1, '"');
        if (name.spelling == special.file || name.spelling == special.baseFile || name.spelling == special.fileName) {
            // The name of the file being read, or the one its last `#line` gave it; for
            // `__BASE_FILE__` of the unit's own file; for `__FILE_NAME__` its last part.
            const Context* named = name.spelling == special.baseFile && !stack.empty() ? &stack.front() : reading;
            std::string_view text = named == nullptr ? mainName : names.text(named->presumedName != 0 ? named->presumedName : named->name);
            if (name.spelling == special.fileName)
                for (std::size_t i = text.size(); i-- > 0;)
                    if (isSeparator(text[i])) {
                        text.remove_prefix(i + 1);
                        break;
                    }
            for (char c : text) {
                if (c == '\\' || c == '"')
                    built += '\\';
                built += c;
            }
        } else {
            // No run of forge is to differ from the last by the clock.
            built += name.spelling == special.date ? "??? ?? ????" : name.spelling == special.time ? "??:??:??"
                                                                                                   : "??? ??? ?? ??:??:?? ????";
        }
        built += '"';
        return literalToken(token, LiteralClass::string, 0, built);
    }

    // Expands the call of macro that the token name starts, taking its arguments from the contexts
    // above floor, and leaves the result to be read next. False when name is no call: a
    // function-like macro's name without a parenthesis after it.
    bool invoke(const SourceToken& name, const Macro& macro, std::vector<SourceToken>& out, std::size_t floor)
    {
        const std::size_t boundsMark = bounds.size();
        const std::size_t expandedMark = expanded.size();
        SourceToken token;
        if (macro.functionLike && (!parenthesisNext(floor) || !lex(token, floor)))
            return false;
        // Taken after the parenthesis is read: reading it may end the replacement the name came
        // from, which then gives back its part of `scratch`.
        const std::uint32_t argumentsBegin = static_cast<std::uint32_t>(scratch.size());
        if (macro.functionLike) {
            if (!room(scratch))
                return true;
            scratch.push_back(token);
        }
        bool omitted = false;
        bool leftOut = false; // the variable arguments have no place among the call's tokens
        // The tokens of an inactive branch among the arguments go to the unit as they are read.
        const std::size_t inactiveFrom = unit->tokens.size();
        if (macro.functionLike) {
            // The call's tokens are copied as they are, parentheses and commas too, and `bounds`
            // gets four numbers an argument: where it starts and ends among them, then where its
            // expansion does in `expanded` once that is made.
            std::uint32_t count = 1;
            int nesting = 0;
            bool closed = false;
            bounds.push_back(static_cast<std::uint32_t>(scratch.size()));
            const std::uint32_t outerCall = std::exchange(argumentsOf, macro.name);
            while (!closed && room(scratch) && lex(token, floor)) {
                // A token that names a macro being expanded is never expanded, here or later.
                if ((token.flags & tokenWord) && token.spelling < slots.size() && slots[token.spelling].disabled)
                    token.flags |= tokenNoExpand;
                const std::uint32_t here = static_cast<std::uint32_t>(scratch.size());
                if (isPunctuator(token, Punctuator::leftParen)) {
                    ++nesting;
                } else if (isPunctuator(token, Punctuator::rightParen)) {
                    closed = nesting-- == 0;
                } else if (isPunctuator(token, Punctuator::comma) && nesting == 0 && (!macro.variadic || count < macro.parameterCount)) {
                    bounds.insert(bounds.end(), { here, none32, none32, here + 1 });
                    ++count;
                }
                if (closed)
                    bounds.insert(bounds.end(), { here, none32, none32 });
                scratch.push_back(token);
            }
            argumentsOf = outerCall;
            const bool empty = count == 1 && closed && bounds[boundsMark] == bounds[boundsMark + 1];
            const bool fits = macro.parameterCount == 0 ? empty : macro.variadic ? count + 1 >= macro.parameterCount
                                                                                 : count == macro.parameterCount;
            if (!closed || !fits) {
                // No call: the name and what was read after it stand as they are.
                if (!stopped)
                    problem(name, closed ? "wrong number of arguments for macro" : "no closing parenthesis for macro", macro.name);
                if (room(out, scratch.size() - argumentsBegin + 1)) {
                    out.push_back(name);
                    out.insert(out.end(), scratch.begin() + argumentsBegin, scratch.end());
                }
                scratch.resize(argumentsBegin);
                bounds.resize(boundsMark);
                return true;
            }
            // The variable arguments may be left out with their comma. With no other parameter a
            // call without tokens leaves them out too, except in a C of 1999 or later without GNU's
            // extensions, where clang has it give them as nothing.
            if (macro.variadic && count + 1 == macro.parameterCount) {
                omitted = leftOut = true;
                bounds.insert(bounds.end(), { 0, 0, 0, 0 });
            } else if (macro.variadic && macro.parameterCount == 1 && empty) {
                omitted = !strictC;
            }
        }
        // The call is one: its record, where it ends and where each argument stands, and every
        // token between its parentheses made an argument of it.
        if (unit->arguments.size() + macro.parameterCount > expandedTokenLimit)
            stop("more than 4194304 arguments of macro calls");
        const std::uint32_t id = beginInvocation(name, macro.name, &macro);
        if (id == 0) {
            // The unit has stopped: nothing is recorded of the call and nothing replaces it.
            scratch.resize(argumentsBegin);
            bounds.resize(boundsMark);
            return true;
        }
        if (macro.functionLike) {
            endInvocation(id, token);
            for (std::uint32_t parameter = 0; parameter < macro.parameterCount; ++parameter) {
                const std::size_t argument = boundsMark + 4 * parameter;
                const bool none = leftOut && parameter + 1 == macro.parameterCount;
                const SourceToken& last = none ? token : scratch[bounds[argument + 1]];
                const SourceToken& first = none || bounds[argument] == bounds[argument + 1] ? last : scratch[bounds[argument]];
                unit->arguments.push_back(SourceArgument{ first.file, first.offset, last.file, last.offset, 0 });
            }
            unit->invocations[id].argumentCount = macro.parameterCount;
            for (std::uint32_t i = argumentsBegin + 1; i + 1 < scratch.size(); ++i)
                scratch[i].invocation = carried(scratch[i].invocation, id);
            // Those of an inactive branch stand where the call does, before its tokens, so that the
            // unit's tokens stay in the order of their places (`slice`).
            for (std::size_t i = inactiveFrom; i < unit->tokens.size(); ++i)
                if ((unit->tokens[i].flags & tokenInactive) && unit->tokens[i].invocation == 0)
                    unit->tokens[i].invocation = id;
        }
        substitute(Call{ macro, id, name, boundsMark, omitted, argumentsBegin });
        expanded.resize(expandedMark);
        bounds.resize(boundsMark);
        return true;
    }

    // flags with the white space before it that place has: what replaces a token (an argument its
    // parameter, a body its call) stands where that token stood, and `#` spells the space there,
    // not the space before the argument in the call or after the macro's name in its `#define`.
    static std::uint8_t spaced(std::uint8_t flags, const SourceToken& place)
    {
        constexpr std::uint8_t space = tokenSpaceBefore | tokenLineStart;
        return static_cast<std::uint8_t>((flags & ~space) | (place.flags & space ? tokenSpaceBefore : 0));
    }

    // A call being replaced. id: its number. name: its first token. arguments: where its numbers
    // start in `bounds`. omitted: its variable arguments were left out with their comma, which is
    // not the same as giving none after the comma. tokens: where its tokens start in `scratch`.
    struct Call {
        const Macro& macro;
        std::uint32_t id;
        const SourceToken& name;
        std::size_t arguments;
        bool omitted;
        std::uint32_t tokens;
    };

    // What replaces a stretch of a macro's body: the tokens of `scratch` from begin on. lead,
    // trail: a placemarker stands before the first of them, after the last. A placemarker is what
    // an operand of `##` without tokens is: `##` leaves its other operand as it is. A stretch
    // without tokens is one placemarker.
    struct Replaced {
        std::uint32_t begin = 0;
        bool lead = false;
        bool trail = false;
    };

    // The index of the parameter of macro that the token numbered at names, one of its body's in
    // its file; none32 when it names none.
    static std::uint32_t parameterOf(const Macro& macro, std::uint32_t at)
    {
        return macro.parameterCount == 0 ? none32 : macro.file->bodyParameters[macro.bodyParameters + (at - macro.body)];
    }

    // Where the `)` of the `__VA_OPT__(` at body token at of macro is, the body's end without one.
    static std::uint32_t optionalEnd(const Macro& macro, std::uint32_t at)
    {
        const SourceToken* body = macro.file->tokens.data();
        std::uint32_t close = at + 2;
        for (int nesting = 0; close < macro.bodyEnd && (nesting > 0 || !isPunctuator(body[close], Punctuator::rightParen)); ++close)
            nesting += isPunctuator(body[close], Punctuator::leftParen) - isPunctuator(body[close], Punctuator::rightParen);
        return close;
    }

    // Whether body token at of macro is the `__VA_OPT__` of a `__VA_OPT__(`. A macro without
    // variable arguments may hold one too, as in clang: it never has tokens.
    bool isOptional(const Macro& macro, std::uint32_t at) const
    {
        const SourceToken* body = macro.file->tokens.data();
        return macro.functionLike && (body[at].flags & tokenWord) && body[at].spelling == special.vaOpt && at + 1 < macro.bodyEnd &&
               isPunctuator(body[at + 1], Punctuator::leftParen);
    }

    // Whether the variable arguments of call expand to any token: what a `__VA_OPT__` asks.
    bool hasVariableArguments(const Call& call) const
    {
        const std::size_t variable = call.arguments + 4 * (call.macro.parameterCount - 1);
        return call.macro.variadic && bounds[variable + 2] != bounds[variable + 3];
    }

    // Expands the tokens of `scratch` from begin to end onto `expanded`, as a call's argument is:
    // on their own, whatever follows the call.
    void expandScratch(std::uint32_t begin, std::uint32_t end)
    {
        if (depth >= argumentDepthLimit) {
            stop("macro calls nested more than 200 deep in their arguments");
        } else if (begin != end) {
            const std::size_t floor = stack.size();
            stack.push_back(Context{ .tokens = &scratch, .at = begin, .end = end });
            ++depth;
            expand(expanded, floor, Mode::text);
            --depth;
        }
    }

    // Expands the argument of a call whose numbers are at argument in `bounds`, once: a parameter
    // that is replaced several times is replaced by the one expansion.
    void expandArgument(std::size_t argument)
    {
        if (bounds[argument + 2] != none32)
            return;
        const std::uint32_t from = static_cast<std::uint32_t>(expanded.size());
        expandScratch(bounds[argument], bounds[argument + 1]);
        bounds[argument + 2] = from;
        bounds[argument + 3] = static_cast<std::uint32_t>(expanded.size());
    }

    // The tokens of `scratch` from first to last as `#` spells them, made the string token that
    // stands where at does: one space where they had any between them, and the quotes and
    // backslashes of a literal among them escaped.
    // The character literal Microsoft's `#@` makes of the tokens of `scratch` from first to last,
    // standing where at does: their text as `#` spells it, between single quotes, which clang takes
    // when it is one character other than a quote or a backslash and one; anything else is a
    // problem of the call, whose name is given, and a blank, as in clang.
    SourceToken charized(std::uint32_t first, std::uint32_t last, const SourceToken& at, const SourceToken& call)
    {
        built.assign(1, '\'');
        for (std::uint32_t i = first; i < last && built.size() < 4; ++i) {
            if (i > first && (scratch[i].flags & (tokenSpaceBefore | tokenLineStart)))
                built += ' ';
            built += names.text(scratch[i].spelling).substr(0, 4);
        }
        built += '\'';
        if (built.size() == 3 ? built[1] == '\'' : built.size() != 4 || built[1] != '\\') {
            problem(call, "#@ of what is not one character in macro", call.spelling);
            built.assign("' '");
        }
        pasted.clear();
        lexSource(built, at.file, main->mode, names, pasted);
        SourceToken made = pasted.front();
        made.offset = at.offset;
        return made;
    }

    SourceToken stringified(std::uint32_t first, std::uint32_t last, const SourceToken& at)
    {
        built.assign(1, '"');
        for (std::uint32_t i = first; i < last; ++i) {
            // Counted before it is written, at the most it can come to: a backslash before every
            // byte and a blank.
            if (!textRoom(2 * names.text(scratch[i].spelling).size() + 1))
                break;
            if (i > first && (scratch[i].flags & (tokenSpaceBefore | tokenLineStart)))
                built += ' ';
            for (char c : names.text(scratch[i].spelling)) {
                if (scratch[i].kind == TokenKind::literal && (c == '"' || c == '\\'))
                    built += '\\';
                built += c;
            }
        }
        built += '"';
        return literalToken(at, LiteralClass::string, 0, built);
    }

    // Appends to `scratch` what replaces the body tokens from `from` to `to` of call's macro: each
    // parameter replaced by its argument, the `#` and `##` among them carried out. content: the
    // stretch is what a `__VA_OPT__(` holds, which is replaced as a whole and then stands in the
    // body as an argument would.
    Replaced replace(const Call& call, std::uint32_t from, std::uint32_t to, bool content)
    {
        const Macro& macro = call.macro;
        const SourceToken* body = macro.file->tokens.data();
        Replaced result{ static_cast<std::uint32_t>(scratch.size()) };
        bool paste = false;       // a `##` stands before the item at hand
        bool placemarker = false; // the last thing so far is a placemarker
        auto isPaste = [&](std::uint32_t at) { return at > from && at + 1 < to && isPunctuator(body[at], Punctuator::hashHash); };
        // Joins the item that is the tokens of `scratch` from first on to what stands before it.
        // lead, trail: as in Replaced; an item without tokens is one placemarker.
        auto join = [&](std::uint32_t first, bool lead, bool trail) {
            const bool none = scratch.size() == first;
            const bool start = first == result.begin;
            if (!std::exchange(paste, false)) {
                result.lead = start ? placemarker || none || lead : result.lead;
                placemarker = none || trail;
                return;
            }
            if (placemarker || start) {
                // A placemarker and the item make the item.
                result.lead = start ? none || lead : result.lead;
                placemarker = none || trail;
            } else if (none || lead) {
                // The token before and a placemarker make that token; what the item holds after its
                // placemarker stands apart.
                placemarker = !none && trail;
            } else {
                SourceToken& left = scratch[first - 1];
                if (!textRoom(names.text(left.spelling).size() + names.text(scratch[first].spelling).size()))
                    return;
                built.assign(names.text(left.spelling));
                built += names.text(scratch[first].spelling);
                pasted.clear();
                lexSource(built, left.file, main->mode, names, pasted);
                importSeen = importSeen || (pasted.size() == 1 && pasted[0].spelling == special.importWord);
                if (pasted.size() == 1 && (pasted[0].flags & tokenWord))
                    note(pasted[0].spelling);
                if (pasted.size() == 1 && !(pasted[0].flags & tokenFault)) {
                    const std::uint8_t space = left.flags & tokenSpaceBefore;
                    pasted[0].offset = left.offset;
                    left = inBody(pasted[0], call.id, call.name, TokenOrigin::pasted);
                    left.flags |= space;
                    scratch.erase(scratch.begin() + first);
                } else {
                    problem(call.name, "## makes no token in macro", macro.name);
                }
                placemarker = trail;
            }
        };
        auto used = [&](std::uint32_t parameter) { ++unit->arguments[unit->invocations[call.id].firstArgument + parameter].uses; };
        for (std::uint32_t at = from; at < to && !stopped && room(scratch); ++at) {
            const SourceToken& token = body[at];
            const std::uint32_t first = static_cast<std::uint32_t>(scratch.size());
            if (isPaste(at)) {
                paste = true;
                continue;
            }
            const bool stringify = macro.functionLike && isPunctuator(token, Punctuator::hash) && at + 1 < to;
            if (stringify && microsoft && at + 2 < to && special.isCharize(token, body[at + 1]) && parameterOf(macro, at + 2) != none32) {
                const std::uint32_t parameter = parameterOf(macro, at + 2);
                const std::size_t argument = call.arguments + 4 * parameter;
                used(parameter);
                at += 2;
                scratch.push_back(inBody(charized(bounds[argument], bounds[argument + 1], token, call.name), call.id, call.name, TokenOrigin::stringified));
                join(first, false, false);
            } else if (stringify && parameterOf(macro, at + 1) != none32) {
                // `#parameter`: the argument as it was written.
                const std::uint32_t parameter = parameterOf(macro, ++at);
                const std::size_t argument = call.arguments + 4 * parameter;
                used(parameter);
                scratch.push_back(inBody(stringified(bounds[argument], bounds[argument + 1], token), call.id, call.name, TokenOrigin::stringified));
                join(first, false, false);
            } else if (!content && isOptional(macro, at + stringify)) {
                // `__VA_OPT__(tokens)`: what replaces the tokens when the variable arguments expand
                // to any, else a placemarker; after `#`, that as a string.
                at += stringify;
                const std::uint32_t close = optionalEnd(macro, at);
                Replaced held{ first, true, true };
                if (hasVariableArguments(call))
                    held = replace(call, at + 2, close, true);
                // What it holds stands where `__VA_OPT__` stood, with the blank before it, as an
                // argument does: `X __VA_OPT__(Y)` is `X Y` to `#`.
                if (!stringify && scratch.size() > first)
                    scratch[first].flags = spaced(scratch[first].flags, body[at]);
                if (stringify) {
                    const SourceToken string = inBody(stringified(first, static_cast<std::uint32_t>(scratch.size()), token), call.id, call.name, TokenOrigin::stringified);
                    scratch.resize(first);
                    scratch.push_back(string);
                    held = Replaced{ first };
                }
                join(first, held.lead, held.trail);
                at = close;
            } else if (const std::uint32_t parameter = parameterOf(macro, at); parameter != none32) {
                const std::size_t argument = call.arguments + 4 * parameter;
                const bool operand = paste || isPaste(at + 1);
                used(parameter);
                const std::vector<SourceToken>& source = operand ? scratch : expanded;
                const std::uint32_t begin = bounds[argument + (operand ? 0 : 2)];
                const std::uint32_t end = bounds[argument + (operand ? 1 : 3)];
                const bool afterComma = macro.variadic && parameter + 1 == macro.parameterCount && first > result.begin && !placemarker &&
                                        isPunctuator(scratch.back(), Punctuator::comma);
                // gcc's `, ## __VA_ARGS__`: the comma stands apart from the arguments given, and
                // goes with arguments that were left out. Microsoft's compiler drops the comma
                // before arguments left out without the `##` too, and clang does for its targets.
                if (afterComma && begin == end && call.omitted && (paste || microsoft))
                    scratch.pop_back();
                if (afterComma && paste) {
                    paste = false;
                    if (begin == end)
                        continue;
                }
                if (!room(scratch, end - begin))
                    break;
                for (std::uint32_t i = begin; i < end; ++i) {
                    SourceToken piece = source[i];
                    if (i == begin)
                        piece.flags = spaced(piece.flags, token);
                    scratch.push_back(piece);
                }
                // An argument that expands to nothing is nothing. Where it starts or ends what a
                // `__VA_OPT__` holds clang has it a placemarker, and so does forge.
                if (operand || begin != end || (content && (first == result.begin || at + 1 == to)))
                    join(first, false, false);
            } else {
                scratch.push_back(inBody(token, call.id, call.name));
                join(first, false, false);
            }
        }
        if (scratch.size() == result.begin)
            result.lead = true;
        result.trail = scratch.size() == result.begin || placemarker;
        return result;
    }

    // Puts the replacement of call on the contexts: its macro's body as `replace` makes it.
    void substitute(const Call& call)
    {
        const Macro& macro = call.macro;
        const SourceToken* body = macro.file->tokens.data();
        auto isPaste = [&](std::uint32_t at) { return at > macro.body && at + 1 < macro.bodyEnd && isPunctuator(body[at], Punctuator::hashHash); };

        // First the arguments that are expanded before they are substituted: the others are those
        // `#` or `##` takes, and those of a `__VA_OPT__` whose tokens are not kept, which has
        // tokens when the variable arguments expand to any. The result is built after, since an
        // expansion uses `scratch` too.
        for (std::uint32_t at = macro.body; at < macro.bodyEnd; ++at) {
            if (isOptional(macro, at)) {
                if (macro.variadic)
                    expandArgument(call.arguments + 4 * (macro.parameterCount - 1));
                if (!hasVariableArguments(call))
                    at = optionalEnd(macro, at);
                continue;
            }
            const std::uint32_t parameter = parameterOf(macro, at);
            const bool stringified = macro.functionLike && at > macro.body && isPunctuator(body[at - 1], Punctuator::hash);
            if (parameter != none32 && !isPaste(at + 1) && !isPaste(at - 1) && !stringified)
                expandArgument(call.arguments + 4 * parameter);
        }
        if (stopped)
            return;
        const std::uint32_t begin = replace(call, macro.body, macro.bodyEnd, false).begin;
        if (stopped)
            return;
        deepestStack = std::max(deepestStack, stack.size());
        if (stack.size() >= replacementDepthLimit)
            return stop("macro replacements nested more than 65536 deep");
        if (scratch.size() > begin)
            scratch[begin].flags = spaced(scratch[begin].flags, call.name);
        stack.push_back(Context{ .tokens = &scratch, .at = begin, .end = static_cast<std::uint32_t>(scratch.size()), .macro = macro.name, .release = call.tokens });
        slots[macro.name].disabled = true;
    }

    // Obeys directive number index of file and returns the number of the next one to obey. base:
    // where the file's open conditionals start. outer: the branch the file is included in. textual:
    // the file's tokens are kept, so every arm is recorded as a branch and none is jumped over.
    std::uint32_t handle(SourceFile& file, std::uint32_t index, std::size_t base, std::uint32_t outer, bool textual)
    {
        Directive& directive = file.directives[index];
        const bool inside = conditionals.size() > base;
        const bool active = !inside || conditionals.back().active;
        // group: the branch of the conditional's `#if`, 0 for that arm itself.
        auto branch = [&](std::uint32_t parent, std::uint32_t arm, bool value, std::uint32_t group) {
            if (!textual)
                return 0u;
            const std::uint32_t number = static_cast<std::uint32_t>(unit->branches.size());
            unit->branches.push_back(SourceBranch{ parent, arm, group == 0 ? number : group, file.id, file.tokens[directive.first].offset, value });
            return number;
        };
        switch (directive.kind) {
        case DirectiveKind::ifCondition:
        case DirectiveKind::ifdef:
        case DirectiveKind::ifndef:      {
            if (active && !directive.fault.empty())
                problem(file.tokens[directive.first], directive.fault, directive.operand);
            const std::uint32_t forced = active ? forcedArmOf(file, index) : none32;
            const bool value = forced != none32 ? forced == 0 : active && condition(file, index);
            conditionals.push_back(Conditional{
                branch(inside ? conditionals.back().branch : outer, 0, value, 0), active, value, value, false, file.tokens[directive.first].offset, 0, forced });
            return value || textual ? index + 1 : directive.next;
        }
        case DirectiveKind::elif:
        case DirectiveKind::elifdef:
        case DirectiveKind::elifndef:
        case DirectiveKind::elseArm:  {
            if (!inside) {
                problem(file.tokens[directive.first], "#elif or #else without #if");
                return index + 1;
            }
            const Conditional before = conditionals.back();
            const bool isElse = directive.kind == DirectiveKind::elseArm;
            bool value = false;
            if (before.parentActive && before.elseSeen) {
                problem(file.tokens[directive.first], isElse ? "#else after #else" : "#elif after #else");
            } else if (before.forced != none32) {
                value = before.arm + 1 == before.forced;
            } else if (before.parentActive && (isElse || !before.taken)) {
                // clang looks at an #elif's line only when no arm before it was taken.
                if (!directive.fault.empty())
                    problem(file.tokens[directive.first], directive.fault, directive.operand);
                value = !before.taken && (isElse || condition(file, index));
            }
            const std::uint32_t arm = branch(unit->branches[before.branch].parent, unit->branches[before.branch].arm + 1, value, unit->branches[before.branch].group);
            conditionals.back() = Conditional{ arm, before.parentActive, before.taken || value, value, before.elseSeen || isElse, before.opened, before.arm + 1, before.forced };
            return value || textual ? index + 1 : directive.next;
        }
        case DirectiveKind::endif:
            if (!inside)
                problem(file.tokens[directive.first], "#endif without #if");
            else if (conditionals.back().parentActive && !directive.fault.empty())
                problem(file.tokens[directive.first], directive.fault, directive.operand);
            if (inside)
                conditionals.pop_back();
            return index + 1;
        default: break;
        }
        if (!active)
            return index + 1;
        if (!directive.fault.empty())
            problem(file.tokens[directive.first], directive.fault, directive.operand);
        // Between the parentheses of a call the standard gives a directive no meaning. clang obeys
        // the conditionals there, as above, and #define, #undef and #error, but not an #include or
        // a #pragma; forge does the same and names each of them.
        if (argumentsOf != 0 && textual && directive.end > directive.first + 1) {
            problem(file.tokens[directive.first], "directive inside the arguments of macro", argumentsOf);
            if (directive.kind == DirectiveKind::include || directive.kind == DirectiveKind::includeNext || directive.kind == DirectiveKind::import ||
                directive.kind == DirectiveKind::pragma)
                return index + 1;
        }
        switch (directive.kind) {
        case DirectiveKind::define: {
            // The later definition is the macro from here on, as in clang, which only warns of one
            // that differs from the earlier and of one that takes a built-in macro's name.
            const Macro& macro = file.macros[directive.operand];
            note(macro.name);
            noteWrite(macro.name);
            Slot& entry = slot(macro.name);
            if (textual && (entry.builtin != 0 || (entry.macro != nullptr && entry.macro->file->path.starts_with('<')))) {
                problem(file.tokens[directive.first], "#define of the built-in macro", macro.name);
            } else if (textual && entry.macro != nullptr && !sameDefinition(*entry.macro, macro)) {
                problem(file.tokens[directive.first], "another definition of macro", macro.name);
                unit->problems.back().otherFile = entry.macro->file->id;
                unit->problems.back().otherOffset = entry.macro->file->tokens[entry.macro->place].offset;
            }
            entry.macro = &macro;
            ++unit->macrosDefined;
            break;
        }
        case DirectiveKind::undef:
            if (directive.operand != 0 && directive.operand != special.defined && directive.operand < slots.size()) {
                note(directive.operand);
                noteWrite(directive.operand);
                // Without it the name is a name: clang warns and so reads `__LINE__` after this.
                if (slots[directive.operand].builtin != 0)
                    problem(file.tokens[directive.first], "#undef of the built-in macro", directive.operand);
                slots[directive.operand].macro = nullptr;
                slots[directive.operand].builtin = 0;
                if (const std::string_view word = names.text(directive.operand); word == "NULL" || word == "true" || word == "false")
                    unit->guesses.emplace_back(directive.operand, static_cast<std::uint32_t>(unit->tokens.size()));
            }
            break;
        case DirectiveKind::include:
        case DirectiveKind::includeNext:
        case DirectiveKind::import:
            // The lines a unit starts with include nothing.
            if (textual)
                include(file, directive, inside ? conditionals.back().branch : outer);
            break;
        case DirectiveKind::pragma: {
            const std::uint32_t from = std::min(directive.first + 2, directive.end);
            pragmaMade = textual && pragma(std::span<const SourceToken>(file.tokens.data() + from, directive.end - from), file.tokens[directive.first],
                                           inside ? conditionals.back().branch : outer, pragmaToken);
            break;
        }
        case DirectiveKind::line:
            if (textual)
                lineDirective(file, directive);
            break;
        case DirectiveKind::error:
        case DirectiveKind::warning: {
            // The message is the rest of the line as it is written, past and without its spliced
            // line ends, which its last token may span.
            std::uint32_t message = 0;
            if (directive.first + 2 < directive.end) {
                const std::string_view text = file.text;
                std::size_t lineEnd = text.find('\n', file.tokens[directive.end - 1].offset);
                while (lineEnd != std::string_view::npos && lineEnd > 0 && text[lineEnd - 1] == '\\')
                    lineEnd = text.find('\n', lineEnd + 1);
                lineEnd = std::min(lineEnd, text.size());
                built.clear();
                for (std::size_t i = file.tokens[directive.first + 2].offset; i < lineEnd; ++i) {
                    if (text[i] == '\\' && i + 1 < lineEnd && text[i + 1] == '\n')
                        ++i;
                    else
                        built += text[i];
                }
                while (!built.empty() && (built.back() == ' ' || built.back() == '\t' || built.back() == '\r'))
                    built.pop_back();
                message = names.id(built);
            }
            problem(file.tokens[directive.first], directive.kind == DirectiveKind::error ? "#error:" : "#warning:", message);
            break;
        }
        default: break;
        }
        return index + 1;
    }

    // Obeys a `#line` of file, or the `# 12 "name"` a preprocessor writes: the lines after it count
    // from its number, and the file is the one it names. The line's own macros are replaced first.
    // clang takes a run of digits that 32 bits hold, read as decimal whatever it starts with, and
    // after it nothing or a string without a prefix or a suffix.
    void lineDirective(SourceFile& file, const Directive& directive)
    {
        const SourceToken& place = file.tokens[directive.first];
        const bool marker = !(file.tokens[directive.first + 1].flags & tokenWord);
        const std::size_t mark = expanded.size();
        const std::size_t scratchMark = scratch.size();
        const std::size_t floor = stack.size();
        stack.push_back(Context{ .tokens = &file.tokens, .at = directive.first + (marker ? 1 : 2), .end = directive.end });
        expand(expanded, floor, Mode::text);
        scratch.resize(scratchMark);
        const std::span<const SourceToken> operands(expanded.data() + mark, expanded.size() - mark);
        const std::optional<std::uint64_t> line = operands.empty() ? std::nullopt : digitsValue(names.text(operands[0].spelling), 10);
        const std::string_view name = operands.size() > 1 ? names.text(operands[1].spelling) : std::string_view();
        bool named = operands.size() > 1 && operands[1].literal == LiteralClass::string && operands[1].suffix == 0 && name.front() == '"';
        // The name's characters: a simple escape is the character it stands for; clang takes no
        // other escape in it.
        built.clear();
        for (std::size_t i = 1; named && i + 1 < name.size(); ++i) {
            const int code = name[i] == '\\' ? simpleEscape(name[++i]) : static_cast<unsigned char>(name[i]);
            named = code >= 0;
            built += static_cast<char>(code);
        }
        if (!line || *line > 0xFFFFFFFFu || (operands.size() > 1 && !named)) {
            problem(place, "#line without a line number and then nothing or a file name in quotes");
        } else {
            // The numbers after the name of a preprocessor's marker say how the file was entered.
            if (operands.size() > 2 && !marker)
                problem(place, "tokens after the file name of a #line");
            Context& reading = *fileContext();
            // The number is that of the line after the one the `#` is on, as in clang, also when
            // the directive goes on over a spliced line end.
            reading.lineDelta = static_cast<std::int64_t>(*line) - static_cast<std::int64_t>(lineAndColumn(file.lines(), place.offset).first) - 1;
            if (named)
                reading.presumedName = names.id(built);
            const std::uint32_t at = static_cast<std::uint32_t>(unit->tokens.size());
            if (reading.lineChange != 0)
                unit->lineChanges[reading.lineChange - 1].endToken = at;
            unit->lineChanges.push_back(SourceLineChange{ file.id, place.offset, reading.lineDelta, reading.presumedName, at });
            reading.lineChange = static_cast<std::uint32_t>(unit->lineChanges.size());
        }
        expanded.resize(mark);
    }

    // Obeys the directives of a file whose tokens are not kept: the lines a unit starts with.
    void runDirectives(SourceFile& file)
    {
        const std::size_t base = conditionals.size();
        ++directiveDepth;
        for (std::uint32_t index = 0; index < file.directives.size() && !stopped;)
            index = handle(file, index, base, 0, false);
        --directiveDepth;
        conditionals.resize(base);
    }

    // Reads the header's name that stands at `cursor` in `expanded`, where macros are replaced,
    // into `built` with its quotes or angle brackets, and moves `cursor` past it: a string, or what
    // stands from a `<` to the next `>` with a blank wherever one stood before a token, as clang
    // joins them. Returns what is wrong when no name stands there, empty otherwise.
    std::string_view headerName()
    {
        built.clear();
        if (cursor == expanded.size())
            return "#include without a header's name";
        const SourceToken& first = expanded[cursor];
        // A string with a user's suffix names no header, as clang has it.
        if (first.kind == TokenKind::header || (first.literal == LiteralClass::string && first.suffix == 0 && names.text(first.spelling).starts_with('"'))) {
            built = names.text(first.spelling);
            ++cursor;
            return {};
        }
        if (!at(Punctuator::less))
            return "#include of what is no header's name:";
        built = "<";
        for (++cursor; cursor < expanded.size(); ++cursor) {
            if (expanded[cursor].flags & tokenSpaceBefore)
                built += ' ';
            if (at(Punctuator::greater)) {
                built += '>';
                ++cursor;
                return {};
            }
            built += names.text(expanded[cursor].spelling);
        }
        return "#include of a header's name without the > that ends it";
    }

    // Follows an `#include` of file that stands in branch: the header is read in place, tokens and
    // all, with the macros of that place, unless its guard is defined or its `#pragma once` was met
    // in this unit. A line that names no header is a problem and includes nothing; what stands
    // after the name is a problem too, and the header is read all the same, as in clang.
    void include(SourceFile& file, Directive& directive, std::uint32_t branch)
    {
        const bool next = directive.kind == DirectiveKind::includeNext;
        const SourceToken& line = file.tokens[directive.first];
        // To a Microsoft compiler `#import` brings in a type library, which clang refuses.
        if (directive.kind == DirectiveKind::import && microsoft)
            return problem(line, "#import of a type library, Microsoft's, which clang does not read");
        const std::uint32_t operand = directive.first + 2;
        std::uint32_t header = 0;
        std::uint32_t extra = 0; // the first token after the name, 0 for none
        if (operand < directive.end && file.tokens[operand].kind == TokenKind::header) {
            header = file.tokens[operand].spelling;
            if (operand + 1 < directive.end)
                extra = file.tokens[operand + 1].spelling;
        } else {
            // `#include NAME`: what the line expands to.
            const std::size_t mark = expanded.size();
            const std::size_t scratchMark = scratch.size();
            const std::size_t floor = stack.size();
            stack.push_back(Context{ .tokens = &file.tokens, .at = std::min(operand, directive.end), .end = directive.end });
            directiveFile = &file;
            expand(expanded, floor, Mode::text);
            directiveFile = nullptr;
            cursor = mark;
            const std::string_view fault = headerName();
            if (!fault.empty())
                problem(line, fault, cursor < expanded.size() && fault.ends_with(':') ? expanded[cursor].spelling : 0);
            else
                header = names.id(built);
            if (cursor < expanded.size())
                extra = expanded[cursor].spelling;
            expanded.resize(mark);
            scratch.resize(scratchMark);
            if (!fault.empty())
                return;
        }
        if (names.text(header).size() < 3)
            return problem(line, "#include of an empty name");
        if (extra != 0)
            problem(line, "tokens after the header's name of an #include, from:", extra);
        const Found found = find(header, next);
        if (!found.fault.empty())
            problem(line, found.fault, found.about);
        // In the unit's dialect, whatever the file's name: an `#include` is text of the unit.
        SourceFile* target = found.path != nullptr ? &files.read(*found.path, main->mode) : nullptr;
        if (target == nullptr) {
            unit->guesses.emplace_back(0, static_cast<std::uint32_t>(unit->tokens.size()));
            unit->unresolved.push_back(header);
            if (found.several)
                unit->ambiguous.push_back(header);
            return;
        }
        ++unit->includesResolved;
        unit->included.emplace_back(header, target->id);
        noteOnce(target->id);
        if (target->guard != 0)
            note(target->guard);
        if ((target->id < once.size() && once[target->id]) || (target->guard != 0 && macroOf(target->guard) != nullptr)) {
            ++unit->includesSkipped;
            return;
        }
        if (directive.kind == DirectiveKind::import) {
            // Whether it is read depends on every file the unit read before.
            unkept();
            readOnce(target->id);
            // A file the unit has read already, by an `#include` too, is not read again.
            if (std::ranges::any_of(unit->readings, [&](const SourceReading& reading) { return reading.file == target->id; })) {
                ++unit->includesSkipped;
                return;
            }
        }
        if (includeDepth >= includeDepthLimit)
            return stop("includes nested more than 200 deep");
        if (unit->readings.size() >= expandedTokenLimit)
            return stop("more than 4194304 readings of files");
        // Outside a call's arguments the call before the `#include` has all its tokens, as the
        // file's first token would say: a reading starts with no call open. Inside them it is read,
        // and no reading around it is kept. With replay of the resource directory's headers alone,
        // one of them and every reading within one is framed.
        const bool resourceOnly = replayMode == SourceReplay::resource || replayMode == SourceReplay::checkResource;
        const bool inResource = !frames.empty() || (found.root >= 0 && roots->all[static_cast<std::size_t>(found.root)].resource);
        const bool framed = replayMode != SourceReplay::off && argumentsOf == 0 && depth == 0 && (!resourceOnly || inResource);
        if (framed) {
            closeCall();
            if (replayed(*target, found, branch, line.offset))
                return;
            beginFrame(*target, found, branch, line.offset);
        } else {
            unkept();
        }
        ++includeDepth;
        const Context* includer = fileContext();
        importSeen = importSeen || target->hasImport;
        unreadTrigraphs(*target);
        unit->readings.push_back(SourceReading{ target->id, static_cast<std::uint32_t>(unit->tokens.size()), none32, includer != nullptr ? includer->reading : none32,
                                                line.offset });
        stack.push_back(Context{ .tokens = &target->tokens,
                                 .end = static_cast<std::uint32_t>(target->tokens.size()),
                                 .file = target,
                                 .conditionalBase = static_cast<std::uint32_t>(conditionals.size()),
                                 .branch = branch,
                                 .root = found.root,
                                 .name = found.name,
                                 .directory = found.directory,
                                 .reading = static_cast<std::uint32_t>(unit->readings.size() - 1),
                                 .framed = framed });
    }

    // What a search for a header came to. path: the file's own path, null when the search gave no
    // file to read. root: the include directory it was found in, -1 for one found otherwise. name,
    // directory: what `Context` has under these names for the file. fault, about: when the search
    // ended at a file forge does not read, what is wrong with it, for a problem; a header outside
    // the repository ends the search with neither. several: the repository has several files of the
    // name and nothing chooses among them.
    struct Found {
        const std::string* path = nullptr;
        std::int32_t root = -1;
        std::uint32_t name = 0;
        std::uint32_t directory = 0;
        std::string_view fault;
        std::uint32_t about = 0;
        bool several = false;
    };

    // What a search depends on: the header as spelled, the directory of the file that includes it
    // and that directory as `__FILE__` spells it (0 when it is not searched), the list of include
    // directories, and where in the list the search starts, with whether it is an `#include_next`'s
    // (which does not end at the one file of the repository) and whether Microsoft's rule is on.
    struct Search {
        std::uint32_t header = 0;
        std::uint32_t directory = 0;
        std::uint32_t spelled = 0;
        std::uint32_t roots = 0;
        std::uint32_t start = 0;
        bool operator==(const Search&) const = default;
    };
    struct SearchHash {
        std::size_t operator()(const Search& key) const
        {
            return std::hash<std::uint64_t>()((std::uint64_t{ key.header } << 32 | key.directory) ^
                                              (std::uint64_t{ key.roots } << 40 | std::uint64_t{ key.start } << 8 | key.spelled) * 0x9e3779b97f4a7c15ull);
        }
    };

    // Searches for the header (its name with its quotes or angle brackets) as an `#include` of the
    // file being read does, or (next) an #include_next: a quoted name in the directory that file
    // was found in, and under Microsoft's rule in those of the files that include it, innermost
    // first; then both forms in the unit's include directories, from the first that takes the form,
    // or for an #include_next of a file found in one of them from the one after it (of a file found
    // otherwise it is the search of an #include, as in clang). The first directory that has the
    // file ends the search, inside the repository or outside it: one that cannot be read is refused
    // by name. A header found nowhere is the one file of the repository whose path ends with its
    // name, when there is exactly one.
    Found find(std::uint32_t header, bool next = false)
    {
        const std::string_view spelled = names.text(header);
        const Context* reading = fileContext();
        if (spelled.size() < 3 || (spelled.front() != '"' && spelled.front() != '<') || reading == nullptr)
            return {};
        const std::string_view name = spelled.substr(1, spelled.size() - 2);
        const bool fromRoot = next && reading->root >= 0;
        const bool beside = spelled.front() == '"' && !fromRoot;
        const std::size_t start = fromRoot ? static_cast<std::size_t>(reading->root) + 1 : beside ? 0
                                                                                                  : roots->angled;
        const Search key{ header, beside ? reading->directory : 0, beside ? names.id(directoryOf(names.text(reading->name))) : 0, rootsId,
                          static_cast<std::uint32_t>((start * 2 + fromRoot) * 2 + microsoft) };
        if (const auto known = searches.find(key); known != searches.end())
            return known->second;
        Found found;
        // Whether directory has the header under the name `part`, which ends the search.
        // spelledDirectory: what `__FILE__` has before the name in a file found there, empty for
        // nothing.
        auto has = [&](std::string_view directory, std::string_view spelledDirectory, std::string_view part) {
            joinInto(path, directory, part);
            const SourceFiles::Resolved* real = files.resolve(path);
            if (real == nullptr)
                return false;
            if (const SourceFile& file = files.read(real->path, main->mode); !file.error.empty()) {
                found.fault = "header that cannot be read:";
                found.about = names.id(file.error);
                return true;
            }
            found.path = &real->path;
            found.directory = names.id(directoryOf(path));
            built.assign(spelledDirectory);
            if (!built.empty())
                built += hostSeparator;
            found.name = names.id(built += part);
            return true;
        };
        bool ended = false;
        bool sameForAll = true; // the search looked at nothing but what `key` holds
        if (isAbsolutePath(name)) {
            ended = has({}, {}, name);
        } else if (beside) {
            ended = has(names.text(reading->directory), directoryOf(names.text(reading->name)), name);
            // Microsoft's compiler goes on through the directories of the files that include the
            // one being read, and clang does for its targets (fixtures/tokens'
            // `includeStackOfWindows`). What it finds then rests on those files, also when there
            // are none: a header read as a unit of its own finds what no unit including it would.
            sameForAll = ended || !microsoft;
            std::size_t lowest = stack.size(); // the last `stack` index looked at
            for (std::size_t i = stack.size(); microsoft && !ended && i-- > 0;)
                if (stack[i].file != nullptr && &stack[i] != reading) {
                    lowest = i;
                    ended = has(names.text(stack[i].directory), directoryOf(names.text(stack[i].name)), name);
                }
            if (lowest < stack.size() && !frames.empty())
                noteSearch(lowest, ended ? SearchKey{ header, stack[lowest].directory, names.id(directoryOf(names.text(stack[lowest].name))) }
                                         : SearchKey{ header, none32, none32 });
        }
        for (std::size_t i = start; !ended && !isAbsolutePath(name) && i < roots->all.size(); ++i)
            if ((ended = has(roots->all[i].path, roots->all[i].spelled, name)))
                found.root = static_cast<std::int32_t>(i);
        if (!ended && !fromRoot && name.find("..") == std::string_view::npos) {
            const auto [count, only] = repository.endingWith(name);
            found.several = count > 1;
            // `__FILE__` is then the file's path from the repository's top: no compiler has one.
            if (count == 1 && only.size() > repository.root.size() && only.starts_with(repository.root))
                has(repository.root, {}, only.substr(repository.root.size() + 1));
        }
        if (sameForAll)
            searches.emplace(key, found);
        return found;
    }

    // Whether the condition of directive number index of file holds.
    bool condition(SourceFile& file, std::uint32_t index)
    {
        const Directive& directive = file.directives[index];
        undefinedNames.clear();
        bool value = false;
        if (directive.kind == DirectiveKind::ifdef || directive.kind == DirectiveKind::elifdef) {
            value = directive.operand != 0 && isDefined(directive.operand);
        } else if (directive.kind == DirectiveKind::ifndef || directive.kind == DirectiveKind::elifndef) {
            value = directive.operand != 0 && !isDefined(directive.operand);
        } else {
            // The line is expanded apart from a call whose arguments it stands between: what its
            // macros put on `scratch` goes when the value is known.
            const std::size_t mark = expanded.size();
            const std::size_t scratchMark = scratch.size();
            const std::size_t floor = stack.size();
            malformed = false;
            failed = false;
            directiveFile = &file;
            conditionAt = &file.tokens[directive.first];
            stack.push_back(Context{ .tokens = &file.tokens, .at = directive.first + 2, .end = directive.end });
            expand(expanded, floor, Mode::condition);
            directiveFile = nullptr;
            scratch.resize(scratchMark);
            cursor = mark;
            value = conditional(true, 0).bits != 0;
            if (failed)
                value = false;
            else if (malformed || cursor != expanded.size())
                problem(*conditionAt, "condition that cannot be evaluated");
            value = value && !malformed && cursor == expanded.size();
            expanded.resize(mark);
            conditionAt = nullptr;
        }
        ++unit->conditions;
        for (std::uint32_t name : undefinedNames)
            unit->undefinedTests.push_back(SourceUndefinedTest{ name, file.id, index });
        return value;
    }

    bool at(Punctuator punctuator) const { return cursor < expanded.size() && isPunctuator(expanded[cursor], punctuator); }

    // Takes the punctuator when it is next; the condition is malformed when it is not.
    void expect(Punctuator punctuator)
    {
        if (at(punctuator))
            ++cursor;
        else
            malformed = true;
    }

    // Names something in the condition at hand that clang rejects: the condition is then false. at:
    // where it stands.
    void reject(const SourceToken& at, std::string_view what, std::uint32_t name)
    {
        if (!failed)
            problem(at, what, name);
        failed = true;
    }

    // Names an overflow in a part of the condition at hand whose value is used. clang computes on,
    // with the wrapped value, and so does forge.
    void overflowed(bool live)
    {
        if (live)
            problem(*conditionAt, "integer overflow in a condition");
    }

    // The value the first token of the body of the macro name has, fallback when the unit has no
    // such macro: what a predefined macro says of the target.
    std::uint64_t predefinedValue(std::uint32_t name, std::uint64_t fallback) const
    {
        const Macro* macro = macroOf(name);
        return macro != nullptr && macro->body < macro->bodyEnd ? macro->file->tokens[macro->body].value : fallback;
    }

    // A conditional expression at the cursor in `expanded`, as intmax_t and uintmax_t compute it.
    // live: its value is used, so dividing by zero in it is an error. nesting: how deep in
    // parentheses, operands and arms, bounded since each level is a call.
    Value conditional(bool live, int nesting)
    {
        const Value test = binary(1, live, nesting);
        // Past the bound nothing more is read: an operand there consumes no token, so going on
        // would take each further `?` one call deeper.
        if (malformed || !at(Punctuator::question))
            return test;
        ++cursor;
        const Value yes = conditional(live && test.bits != 0, nesting + 1);
        expect(Punctuator::colon);
        const Value no = conditional(live && test.bits == 0, nesting + 1);
        return Value{ test.bits != 0 ? yes.bits : no.bits, yes.isUnsigned || no.isUnsigned };
    }

    // The precedence of the binary operator at the cursor, 0 when there is none.
    int binaryOperator() const
    {
        if (cursor >= expanded.size() || expanded[cursor].kind != TokenKind::punctuator)
            return 0;
        switch (expanded[cursor].punctuator) {
        case Punctuator::pipePipe:       return 1;
        case Punctuator::ampAmp:         return 2;
        case Punctuator::pipe:           return 3;
        case Punctuator::caret:          return 4;
        case Punctuator::amp:            return 5;
        case Punctuator::equalEqual:
        case Punctuator::exclaimEqual:   return 6;
        case Punctuator::less:
        case Punctuator::greater:
        case Punctuator::lessEqual:
        case Punctuator::greaterEqual:   return 7;
        case Punctuator::lessLess:
        case Punctuator::greaterGreater: return 8;
        case Punctuator::plus:
        case Punctuator::minus:          return 9;
        case Punctuator::star:
        case Punctuator::slash:
        case Punctuator::percent:        return 10;
        default:                         return 0;
        }
    }

    Value binary(int minimum, bool live, int nesting)
    {
        constexpr std::int64_t lowest = std::numeric_limits<std::int64_t>::min();
        Value left = unary(live, nesting);
        for (;;) {
            const int precedence = binaryOperator();
            if (precedence < minimum)
                return left;
            const Punctuator punctuator = expanded[cursor++].punctuator;
            const bool decided = (punctuator == Punctuator::pipePipe && left.bits != 0) || (punctuator == Punctuator::ampAmp && left.bits == 0);
            const Value right = binary(precedence + 1, live && !decided, nesting);
            const bool isUnsigned = left.isUnsigned || right.isUnsigned;
            const std::uint64_t a = left.bits;
            const std::uint64_t b = right.bits;
            const std::int64_t signedA = static_cast<std::int64_t>(a);
            const std::int64_t signedB = static_cast<std::int64_t>(b);
            switch (punctuator) {
            case Punctuator::pipePipe:     left = { a != 0 || b != 0, false }; break;
            case Punctuator::ampAmp:       left = { a != 0 && b != 0, false }; break;
            case Punctuator::pipe:         left = { a | b, isUnsigned }; break;
            case Punctuator::caret:        left = { a ^ b, isUnsigned }; break;
            case Punctuator::amp:          left = { a & b, isUnsigned }; break;
            case Punctuator::equalEqual:   left = { a == b, false }; break;
            case Punctuator::exclaimEqual: left = { a != b, false }; break;
            case Punctuator::less:         left = { isUnsigned ? a < b : signedA < signedB, false }; break;
            case Punctuator::lessEqual:    left = { isUnsigned ? a <= b : signedA <= signedB, false }; break;
            case Punctuator::greaterEqual: left = { isUnsigned ? a >= b : signedA >= signedB, false }; break;
            case Punctuator::greater:      left = { isUnsigned ? a > b : signedA > signedB, false }; break;
            // A shift takes its type from its left operand, and its count as it is: a negative one
            // is a large one. As clang has it, a count of the width or more shifts everything out
            // to the left and shifts by one less than the width to the right, and a shift to the
            // left overflows when it loses a bit of a signed value or changes its sign.
            case Punctuator::lessLess: {
                const int spare = left.isUnsigned ? std::countl_zero(a) + 1 : signedA < 0 ? std::countl_one(a)
                                                                                          : std::countl_zero(a);
                if (b >= 64 || b >= static_cast<std::uint64_t>(spare))
                    overflowed(live);
                left = { b >= 64 ? 0 : a << b, left.isUnsigned };
                break;
            }
            case Punctuator::greaterGreater: {
                if (b >= 64)
                    overflowed(live);
                const std::uint64_t count = std::min<std::uint64_t>(b, 63);
                left = { left.isUnsigned ? a >> count : static_cast<std::uint64_t>(signedA >> count), left.isUnsigned };
                break;
            }
            case Punctuator::plus:
                if (!isUnsigned && (((a ^ (a + b)) & (b ^ (a + b))) >> 63) != 0)
                    overflowed(live);
                left = { a + b, isUnsigned };
                break;
            case Punctuator::minus:
                if (!isUnsigned && (((a ^ b) & (a ^ (a - b))) >> 63) != 0)
                    overflowed(live);
                left = { a - b, isUnsigned };
                break;
            case Punctuator::star:
                if (!isUnsigned && (signedA == -1 ? signedB == lowest : signedA != 0 && static_cast<std::int64_t>(a * b) / signedA != signedB))
                    overflowed(live);
                left = { a * b, isUnsigned };
                break;
            default:
                // Division. By zero it has no value; the one signed quotient that overflows wraps.
                if (b == 0) {
                    malformed = malformed || live;
                    left = { 0, isUnsigned };
                } else if (isUnsigned) {
                    left = { punctuator == Punctuator::slash ? a / b : a % b, true };
                } else if (signedB == -1) {
                    if (signedA == lowest && punctuator == Punctuator::slash)
                        overflowed(live);
                    left = { punctuator == Punctuator::slash ? 0 - a : 0, false };
                } else {
                    left = { static_cast<std::uint64_t>(punctuator == Punctuator::slash ? signedA / signedB : signedA % signedB), false };
                }
            }
        }
    }

    // The value of a character literal as the unit's target has it. A plain one is a char, signed
    // unless the target says otherwise (`__CHAR_UNSIGNED__`), and one of several characters an int;
    // with u8 it is a char too where the language has no char8_t for it (C++ before 2020); a wide
    // one is a wchar_t of the target's width and sign; with u or U it is unsigned.
    std::uint64_t characterValue(const SourceToken& token) const
    {
        const std::string_view text = names.text(token.spelling);
        const bool narrow = text.front() == '\'' || (text.starts_with("u8") && !main->mode.c && macroOf(special.char8) == nullptr);
        int width = 0; // of a signed type, 0 for an unsigned one
        if (narrow && token.value > 0xFF)
            width = 32;
        // A code from 0x80 to 0xFF is one character when a single escape made it: more characters
        // with that code start with ones of code 0, which are escapes too.
        else if (narrow && std::ranges::count(text, '\\') == 1 && macroOf(special.charUnsigned) == nullptr)
            width = 8;
        else if (text.front() == 'L' && macroOf(special.wcharUnsigned) == nullptr)
            width = static_cast<int>(predefinedValue(special.wcharWidth, 32));
        if (width == 0 || width >= 64 || ((token.value >> (width - 1)) & 1) == 0)
            return token.value;
        return token.value | ~((std::uint64_t{ 1 } << width) - 1);
    }

    // Whether a character literal computes as uintmax_t, as clang has it: by the sign of its
    // character type, a plain one's (and a multi-character one's) that of char; u and U always;
    // u8 in C and with char8_t, else as a plain one.
    bool characterUnsigned(const SourceToken& token) const
    {
        const std::string_view text = names.text(token.spelling);
        if (text.front() == 'L')
            return macroOf(special.wcharUnsigned) != nullptr;
        if (text.starts_with("u8") && (main->mode.c || macroOf(special.char8) != nullptr))
            return true;
        if (text.front() == 'u' && !text.starts_with("u8"))
            return true;
        return text.front() == 'U' || macroOf(special.charUnsigned) != nullptr;
    }

    // The answer to a `__has_include`, `__has_include_next` or `__has_embed`, the token name, whose
    // operand stands at the cursor in `expanded`: 1 for a file forge finds, 0 for one it does not.
    // A header in angle brackets found nowhere may be one of a compiler or a library whose
    // directory the unit's command leaves to the compiler: `__has_include` takes it as there, and
    // the unit records that it did.
    // `__has_embed` says 2 for a file without bytes or cut to none by a `limit`, and 0 for a
    // parameter clang does not know.
    std::string_view fileQuestion(const SourceToken& name)
    {
        if (!headerName().empty())
            malformed = true;
        const std::uint32_t header = names.id(built);
        const Found found = find(header, name.spelling == special.hasIncludeNext);
        const bool there = found.path != nullptr;
        if (name.spelling != special.hasEmbed) {
            if (!there && built.starts_with('"'))
                unit->absentHeaders.push_back(header);
            if (there || name.spelling != special.hasInclude || !built.starts_with('<'))
                return there ? "1" : "0";
            unit->assumedHeaders.push_back(header);
            return "1";
        }
        // Its bytes as they are: a file of a byte order mark alone is not empty, as source text it
        // is.
        std::error_code error;
        bool empty = there && std::filesystem::file_size(pathFromUtf8(*found.path), error) == 0 && !error;
        bool known = true;
        while (cursor < expanded.size() && (expanded[cursor].flags & tokenWord) && !malformed) {
            std::string_view parameter = names.text(expanded[cursor++].spelling);
            if (parameter.size() > 4 && parameter.starts_with("__") && parameter.ends_with("__"))
                parameter = parameter.substr(2, parameter.size() - 4);
            expect(Punctuator::leftParen);
            if (parameter == "limit") {
                empty = conditional(true, 0).bits == 0 || empty;
            } else {
                known = known && (parameter == "prefix" || parameter == "suffix" || parameter == "if_empty");
                for (int nesting = 0; cursor < expanded.size() && (nesting > 0 || !at(Punctuator::rightParen)); ++cursor)
                    nesting += at(Punctuator::leftParen) - at(Punctuator::rightParen);
            }
            expect(Punctuator::rightParen);
        }
        return !there || !known ? "0" : empty ? "2"
                                              : "1";
    }

    // The answer to a question to the compiler, the token name, whose operand stands at the cursor
    // in `expanded`: clang's for the unit's target, driver and standard as predefines.txt has it.
    // A question that has none there is 0, and the unit records it: clang answers 0, or forge never
    // asked it.
    std::string_view compilerQuestion(const SourceToken& name)
    {
        // A name, a name in a scope where an attribute is asked for, or the string of a warning.
        const bool attribute = special.expandsOperand(name.spelling);
        // The `::` after a scope, which the scanner gives a C file as two colons.
        auto scope = [&] { return at(Punctuator::colonColon) || (at(Punctuator::colon) && cursor + 1 < expanded.size() && isPunctuator(expanded[cursor + 1], Punctuator::colon)); };
        built.clear();
        for (int part = 0; part < (attribute ? 2 : 1) && !malformed; ++part) {
            if (part == 1 && !scope())
                break;
            if (part == 1) {
                cursor += at(Punctuator::colonColon) ? 1 : 2;
                built += "::";
            }
            const bool string = name.spelling == special.hasWarning;
            if (cursor >= expanded.size() || (string ? expanded[cursor].literal != LiteralClass::string : !(expanded[cursor].flags & tokenWord))) {
                malformed = true;
                break;
            }
            // clang takes `__unused__` for `unused` where a feature, an extension or an attribute
            // is asked for, and `_Clang` for the scope `clang`.
            std::string_view word = names.text(expanded[cursor++].spelling);
            if (special.stripsUnderscores(name.spelling) && word.size() > 4 && word.starts_with("__") && word.ends_with("__"))
                word = word.substr(2, word.size() - 4);
            built += attribute && word == "_Clang" && scope() ? "clang" : word;
        }
        const std::uint32_t operand = names.id(built);
        unit->queries.push_back(name.spelling);
        if (name.spelling == special.isIdentifier)
            return answers->contains(answerKey(special.keyword, operand)) ? "0" : "1";
        if (name.spelling == special.buildingModule)
            return "0";
        const auto found = answers->find(answerKey(name.spelling, operand));
        if (found != answers->end())
            return names.text(found->second);
        if (!malformed) {
            built.assign(names.text(name.spelling)).append("(").append(names.text(operand)).append(")");
            unit->unanswered.push_back(names.id(built));
        }
        return "0";
    }

    Value unary(bool live, int nesting)
    {
        if (cursor >= expanded.size() || nesting > argumentDepthLimit) {
            malformed = true;
            return {};
        }
        const SourceToken& token = expanded[cursor++];
        if (token.kind == TokenKind::punctuator) {
            switch (token.punctuator) {
            case Punctuator::leftParen: {
                const Value inner = conditional(live, nesting + 1);
                expect(Punctuator::rightParen);
                return inner;
            }
            case Punctuator::plus:  return unary(live, nesting + 1);
            case Punctuator::minus: {
                const Value operand = unary(live, nesting + 1);
                if (!operand.isUnsigned && operand.bits == std::uint64_t{ 1 } << 63)
                    overflowed(live);
                return { 0 - operand.bits, operand.isUnsigned };
            }
            case Punctuator::tilde: {
                const Value operand = unary(live, nesting + 1);
                return { ~operand.bits, operand.isUnsigned };
            }
            case Punctuator::exclaim: return { unary(live, nesting + 1).bits == 0, false };
            default:
                malformed = true;
                return {};
            }
        }
        switch (token.literal) {
        case LiteralClass::zero:
        case LiteralClass::one:
        case LiteralClass::integer: {
            const std::string_view text = names.text(token.spelling);
            if (token.suffix != 0)
                reject(*conditionAt, "number in a condition with the suffix", token.suffix);
            // A decimal number without a suffix that no signed type holds is unsigned to clang,
            // which warns of it; a hexadecimal or octal one is unsigned by the language.
            const bool large = token.value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
            const bool isUnsigned = parseNumber(text, main->mode).isUnsigned;
            if (large && !isUnsigned && text.front() != '0' && live)
                problem(*conditionAt, "number in a condition too large for a signed type, read as unsigned:", token.spelling);
            return { token.value, large || isUnsigned };
        }
        case LiteralClass::nul:
        case LiteralClass::character:
            if (token.suffix != 0)
                reject(*conditionAt, "character in a condition with the suffix", token.suffix);
            return { characterValue(token), characterUnsigned(token) };
        case LiteralClass::trueValue:
        case LiteralClass::falseValue:
            // C has them from 2023 on; before that they are names like any other.
            if (!main->mode.c || predefinedValue(special.cVersion, 0) >= 202311)
                return { token.literal == LiteralClass::trueValue, false };
            break;
        case LiteralClass::none:
            if (token.kind == TokenKind::literal) {
                reject(*conditionAt, "literal the language does not take:", token.spelling);
                return {};
            }
            break;
        default: break;
        }
        if (!(token.flags & tokenWord)) {
            malformed = true;
            return {};
        }
        const std::uint32_t name = token.spelling;
        note(name);
        const bool builtin = name < slots.size() && slots[name].builtin != 0;
        if (name == special.defined) {
            // One that a macro's expansion made is the operator too, as in clang; the language
            // leaves that undefined, so the unit counts it.
            unit->definedFromExpansion += token.invocation != 0;
            const bool parenthesis = at(Punctuator::leftParen);
            cursor += parenthesis;
            bool value = false;
            if (cursor < expanded.size() && (expanded[cursor].flags & tokenWord))
                value = isDefined(expanded[cursor++].spelling);
            else
                malformed = true;
            if (parenthesis)
                expect(Punctuator::rightParen);
            return { value, false };
        }
        // A question to the compiler was answered when the line was expanded: this one had no
        // parenthesis after it.
        if (builtin && (special.isFileQuestion(name) || special.isQuery(name))) {
            reject(*conditionAt, "no parenthesis in a condition after", name);
            return {};
        }
        // A name that is no macro is 0. Called, it is what clang rejects: a function-like macro
        // that is not defined.
        if (at(Punctuator::leftParen)) {
            reject(*conditionAt, "call in a condition of a macro that is not defined:", name);
            int open = 0;
            do {
                open += at(Punctuator::leftParen) - at(Punctuator::rightParen);
            } while (++cursor < expanded.size() && open > 0);
            return {};
        }
        isDefined(name);
        return {};
    }

    // --- Replay of the files a unit includes again (`SourceSession::replay`) ---
    //
    // Each inclusion read with replay on is read under a frame, which notes what the reading rests
    // on: the slot of every name it may look at, as the slot was when the inclusion began. That is
    // every word of each file it reads, every word of the body of each macro one of those names
    // then was (and so on through those bodies), each name a `##` made, the names whose macros say
    // what a character is, and the `#pragma once` of each file it asked to include. A key that
    // holds more than the reading looks at is still exact; it only matches fewer inclusions. What
    // else the reading rests on is the frame's `Scalars`: the file (and with it the dialect it was
    // scanned in), clang's answers and the dialect's flags, the include directories, and where the
    // file was found under what name; and for a search by Microsoft's rule that went on through the
    // directories of the files that include it, where that search ended (`SearchKey`). A reading
    // that rests on the unit's other readings is not kept, nor any that includes it: one that reads
    // `__COUNTER__`, `__INCLUDE_LEVEL__` or `__BASE_FILE__`, pops a macro that no push of its own
    // kept or leaves one of its pushes open, `#import`s, or stops at a limit. One that ends inside
    // a call's arguments, or whose records name a call, a branch or a token before it, is not kept
    // either; the reading that includes it keeps its records as its own.
    //
    // A kept reading is a variant: its own records, numbered from where the reading started, and
    // the variants of the readings it includes, at their places among its own. An inclusion whose
    // scalars and key match a variant's copies those records, applies the variant's writes to the
    // slots and to `#pragma once`, and adds its counts; the result is what reading the file would
    // have given, which `--replay check` verifies unit by unit.

    // A name as a key holds it: its slot, or for a file's `#pragma once` (`onceName` and the file's
    // number) builtin 1 when it was obeyed. replaced: while a frame is open, the frame that had
    // noted the name before (`notedIn`).
    static constexpr std::uint32_t onceName = 0x80000000u;
    struct KeyEntry {
        std::uint32_t name = 0;
        std::uint32_t builtin = 0;
        const Macro* macro = nullptr;
        std::uint32_t replaced = 0;
    };

    // Where a search for header (its id with its quotes) through the directories of the files
    // outside a reading ended: the directory and the spelled directory of the first that has it,
    // none32 for none.
    struct SearchKey {
        std::uint32_t header = 0;
        std::uint32_t directory = 0;
        std::uint32_t spelled = 0;
        bool operator==(const SearchKey&) const = default;
    };

    // The tables of a unit a reading adds to.
    enum Table : std::uint8_t { tokensTable,
                                invocationsTable,
                                argumentsTable,
                                branchesTable,
                                readingsTable,
                                lineChangesTable,
                                problemsTable,
                                guessesTable,
                                unresolvedTable,
                                ambiguousTable,
                                includedTable,
                                undefinedTestsTable,
                                queriesTable,
                                unansweredTable,
                                assumedHeadersTable,
                                absentHeadersTable,
                                tableCount };
    using Sizes = std::array<std::uint32_t, tableCount>;

    Sizes sizes() const
    {
        const SourceUnit& u = *unit;
        return { static_cast<std::uint32_t>(u.tokens.size()), static_cast<std::uint32_t>(u.invocations.size()),
                 static_cast<std::uint32_t>(u.arguments.size()), static_cast<std::uint32_t>(u.branches.size()),
                 static_cast<std::uint32_t>(u.readings.size()), static_cast<std::uint32_t>(u.lineChanges.size()),
                 static_cast<std::uint32_t>(u.problems.size()), static_cast<std::uint32_t>(u.guesses.size()),
                 static_cast<std::uint32_t>(u.unresolved.size()), static_cast<std::uint32_t>(u.ambiguous.size()),
                 static_cast<std::uint32_t>(u.included.size()), static_cast<std::uint32_t>(u.undefinedTests.size()),
                 static_cast<std::uint32_t>(u.queries.size()), static_cast<std::uint32_t>(u.unanswered.size()),
                 static_cast<std::uint32_t>(u.assumedHeaders.size()), static_cast<std::uint32_t>(u.absentHeaders.size()) };
    }

    // What a reading rests on besides the key. file: the file read, one for each dialect. answers:
    // clang's, one set for each dialect and target. root, name, directory: where the file was
    // found, what `__FILE__` is in it, and where its quoted includes are searched first.
    struct Scalars {
        std::uint32_t file = 0;
        const Answers* answers = nullptr;
        bool microsoft = false;
        bool strictC = false;
        std::uint8_t trigraphs = 0; // 0 as the dialect says, 1 off, 2 on
        std::uint32_t rootsId = 0;
        std::int32_t root = -1;
        std::uint32_t name = 0;
        std::uint32_t directory = 0;
        bool operator==(const Scalars&) const = default;
    };
    struct ScalarsHash {
        std::size_t operator()(const Scalars& s) const
        {
            std::uint64_t h = (std::uint64_t{ s.file } << 32) ^ s.name;
            h = h * 0x9E3779B97F4A7C15ull ^ (std::uint64_t{ s.directory } << 32 | s.rootsId);
            h = h * 0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>(s.root)) << 8 | s.trigraphs << 2 | s.strictC << 1 | s.microsoft);
            h = h * 0x9E3779B97F4A7C15ull ^ std::bit_cast<std::uintptr_t>(s.answers);
            return static_cast<std::size_t>(h ^ (h >> 29));
        }
    };

    // The counts a reading adds to its unit, in this order.
    static constexpr std::size_t countKinds = 6;
    std::array<std::size_t, countKinds> counts() const
    {
        return { unit->macrosDefined, unit->expansions, unit->includesResolved, unit->includesSkipped, unit->conditions, unit->definedFromExpansion };
    }

    // A reading being read under a frame. base: the sizes of the unit's tables where it starts.
    // keyBegin, writeBegin, onceBegin, childBegin: where its entries start in `frameKeys`,
    // `frameWrites`, `frameOnce` and `frameChildren`. outer: the branch its `#include` stands in;
    // at: where that `#include`'s `#` is. depthRel, stackRel: how much deeper than its own its
    // readings went and its replacements reached in `stack`, for the limits. pushed: how many
    // pushes `pushedMacros` held where it starts. kept: nothing it rests on is outside its key and
    // scalars.
    struct Frame {
        std::uint32_t serial = 0;
        Scalars scalars;
        Sizes base{};
        std::uint32_t keyBegin = 0;
        std::uint32_t writeBegin = 0;
        std::uint32_t onceBegin = 0;
        std::uint32_t childBegin = 0;
        std::array<std::size_t, countKinds> counts{};
        std::size_t madeText = 0;
        std::size_t includeDepth = 0;
        std::size_t stackBase = 0;
        std::size_t deepestSaved = 0;
        bool importSaved = false;
        std::uint32_t outer = 0;
        std::uint32_t at = 0;
        std::uint32_t depthRel = 0;
        std::size_t pushed = 0;
        bool kept = true;
    };
    // A reading a frame includes, kept or replayed: its variant, the sizes where it started, and
    // its `#include`'s place and branch.
    struct FrameChild {
        std::uint32_t variant = 0;
        Sizes base{};
        std::uint32_t at = 0;
        std::uint32_t outer = 0;
    };
    // A variant's included variant: how many of each table's own entries come before it, and its
    // `#include`'s place and branch (as the variant numbers branches).
    struct StoredChild {
        std::uint32_t variant = 0;
        Sizes ownBefore{};
        std::uint32_t at = 0;
        std::uint32_t outer = 0;
    };
    // A kept reading. total: its entries in each table, those of its readings included; own: where
    // its own start in the pools, and how many. key, writes, onces, children: their runs in
    // `keyPool`, `writePool`, `oncePool` and `childPool`. edgeString: its first or last token is a
    // string, which one outside it may join after the unit is read. guessMask: it holds the word
    // NULL (1), true (2) or false (4), which `Session::classify` takes from what came before.
    struct Variant {
        std::uint32_t file = 0;
        Sizes total{};
        Sizes ownBegin{};
        Sizes ownCount{};
        std::uint32_t keyBegin = 0;
        std::uint32_t keyCount = 0;
        std::uint32_t writeBegin = 0;
        std::uint32_t writeCount = 0;
        std::uint32_t onceBegin = 0;
        std::uint32_t onceCount = 0;
        std::uint32_t childBegin = 0;
        std::uint32_t childCount = 0;
        std::uint32_t searchBegin = 0;
        std::uint32_t searchCount = 0;
        std::array<std::size_t, countKinds> counts{};
        std::size_t madeText = 0;
        std::uint32_t depthRel = 0;
        std::uint32_t stackRel = 0;
        bool imports = false;
        bool edgeString = false;
        std::uint8_t guessMask = 0;
    };

    std::vector<Frame> frames;                 // open, innermost last
    std::vector<KeyEntry> frameKeys;           // of the open frames, each one's after its parent's
    std::vector<std::pair<std::uint32_t, std::uint32_t>> frameWrites; // the names they wrote, and the frame that had before (`writtenIn`)
    std::vector<std::pair<std::uint32_t, std::uint32_t>> frameOnce;   // the files whose `#pragma once` they obeyed, likewise
    std::vector<FrameChild> frameChildren;
    std::vector<std::vector<SearchKey>> frameSearches; // by open frame: the searches it rests on (`noteSearch`)
    std::vector<std::uint32_t> notedIn;        // by name: the frame that noted it last
    std::vector<std::uint32_t> writtenIn;      // by name: the frame that wrote it last
    std::vector<std::uint32_t> onceNotedIn;    // by file
    std::vector<std::uint32_t> onceWrittenIn;  // by file
    std::vector<const Macro*> bodiesToNote;
    bool notingBodies = false;
    std::uint32_t lastSerial = 0;              // of the session: no two frames have one
    std::size_t deepestStack = 0;              // the deepest `stack` a replacement reached in the frame at hand
    std::vector<std::uint32_t> wordStamp;      // by name, for `wordsOf`
    std::uint32_t wordSerial = 0;
    std::vector<Variant> variants;
    std::unordered_map<Scalars, std::vector<std::uint32_t>, ScalarsHash> variantsOf;
    std::vector<KeyEntry> keyPool;
    std::vector<KeyEntry> writePool;
    std::vector<std::uint32_t> oncePool;
    std::vector<StoredChild> childPool;
    std::vector<SearchKey> searchPool;
    std::vector<SourceToken> tokenPool;
    std::vector<SourceInvocation> invocationPool;
    std::vector<CallState> callPool;
    std::vector<SourceArgument> argumentPool;
    std::vector<SourceBranch> branchPool;
    std::vector<SourceReading> readingPool;
    std::vector<SourceLineChange> lineChangePool;
    std::vector<SourceProblem> problemPool;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pairPool;  // guesses and included
    std::vector<std::uint32_t> namePool;                             // unresolved, ambiguous, queries, unanswered, assumed and absent headers
    std::vector<SourceUndefinedTest> undefinedTestPool;

    // The distinct words of file, found once.
    const std::vector<std::uint32_t>& wordsOf(SourceFile& file)
    {
        if (file.wordsFound)
            return file.words;
        ++wordSerial;
        for (const SourceToken& token : file.tokens) {
            if (!(token.flags & tokenWord))
                continue;
            if (token.spelling >= wordStamp.size())
                wordStamp.resize(token.spelling + 1 + token.spelling / 2);
            if (wordStamp[token.spelling] != wordSerial) {
                wordStamp[token.spelling] = wordSerial;
                file.words.push_back(token.spelling);
            }
        }
        file.wordsFound = true;
        return file.words;
    }

    // Notes in the frame at hand that its reading looks at name, with the slot name has now, unless
    // the frame noted it already; and the words of the body of the macro it is, and so on.
    void note(std::uint32_t name)
    {
        if (frames.empty())
            return;
        const std::uint32_t serial = frames.back().serial;
        if (name >= notedIn.size())
            notedIn.resize(name + 1 + name / 2);
        if (notedIn[name] == serial)
            return;
        const Slot state = name < slots.size() ? slots[name] : Slot{};
        frameKeys.push_back(KeyEntry{ name, state.builtin, state.macro, notedIn[name] });
        notedIn[name] = serial;
        if (state.macro == nullptr)
            return;
        bodiesToNote.push_back(state.macro);
        if (notingBodies)
            return;
        notingBodies = true;
        while (!bodiesToNote.empty()) {
            const Macro& macro = *bodiesToNote.back();
            bodiesToNote.pop_back();
            for (std::uint32_t at = macro.body; at < macro.bodyEnd; ++at)
                if (macro.file->tokens[at].flags & tokenWord)
                    note(macro.file->tokens[at].spelling);
        }
        notingBodies = false;
    }

    // Notes that the reading at hand asks whether file's `#pragma once` was obeyed.
    void noteOnce(std::uint32_t file)
    {
        if (frames.empty())
            return;
        const std::uint32_t serial = frames.back().serial;
        if (file >= onceNotedIn.size())
            onceNotedIn.resize(file + 1 + file / 2);
        if (onceNotedIn[file] == serial)
            return;
        frameKeys.push_back(KeyEntry{ onceName | file, file < once.size() && once[file] ? 1u : 0u, nullptr, onceNotedIn[file] });
        onceNotedIn[file] = serial;
    }

    // Notes that the reading at hand wrote name's slot, which it noted before.
    void noteWrite(std::uint32_t name)
    {
        if (frames.empty())
            return;
        const std::uint32_t serial = frames.back().serial;
        if (name >= writtenIn.size())
            writtenIn.resize(name + 1 + name / 2);
        if (writtenIn[name] != serial) {
            frameWrites.emplace_back(name, writtenIn[name]);
            writtenIn[name] = serial;
        }
    }

    // Obeys file's `#pragma once` (or an `#import` of it) for the reading at hand.
    void obeyOnce(std::uint32_t file)
    {
        noteOnce(file);
        readOnce(file);
        if (frames.empty())
            return;
        const std::uint32_t serial = frames.back().serial;
        if (file >= onceWrittenIn.size())
            onceWrittenIn.resize(file + 1 + file / 2);
        if (onceWrittenIn[file] != serial) {
            frameOnce.emplace_back(file, onceWrittenIn[file]);
            onceWrittenIn[file] = serial;
        }
    }

    // The reading at hand rests on what no key holds, the unit's other readings: it is not kept,
    // nor any reading that includes it.
    void unkept()
    {
        for (Frame& frame : frames)
            frame.kept = false;
    }

    // Notes that the readings that started above `stack` index lowest rest on where a search went
    // through the directories of the files outside them, Microsoft's rule: entry.
    void noteSearch(std::size_t lowest, const SearchKey& entry)
    {
        for (std::size_t i = frames.size(); i-- > 0 && frames[i].stackBase > lowest;)
            if (std::ranges::find(frameSearches[i], entry) == frameSearches[i].end())
                frameSearches[i].push_back(entry);
    }

    // Where a search for header through the directories of the files being read ends, as `find`
    // walks them for Microsoft's rule from the innermost: the entry for the first that has it and
    // its `stack` index, or none and 0.
    std::pair<SearchKey, std::size_t> outerSearch(std::uint32_t header)
    {
        const std::string_view spelled = names.text(header);
        const std::string_view name = spelled.substr(1, spelled.size() - 2);
        for (std::size_t i = stack.size(); i-- > 0;)
            if (stack[i].file != nullptr) {
                joinInto(path, names.text(stack[i].directory), name);
                if (files.resolve(path) != nullptr)
                    return { SearchKey{ header, stack[i].directory, names.id(directoryOf(names.text(stack[i].name))) }, i };
            }
        return { SearchKey{ header, none32, none32 }, 0 };
    }

    // Whether the key entries of a variant hold now.
    bool keyHolds(const Variant& variant)
    {
        for (std::uint32_t i = variant.searchBegin; i < variant.searchBegin + variant.searchCount; ++i)
            if (outerSearch(searchPool[i].header).first != searchPool[i])
                return false;
        for (std::uint32_t i = variant.keyBegin; i < variant.keyBegin + variant.keyCount; ++i) {
            const KeyEntry& entry = keyPool[i];
            if (entry.name & onceName) {
                const std::uint32_t file = entry.name & ~onceName;
                if ((file < once.size() && once[file] ? 1u : 0u) != entry.builtin)
                    return false;
            } else if (entry.name < slots.size() ? (slots[entry.name].macro != entry.macro || slots[entry.name].builtin != entry.builtin)
                                                 : (entry.macro != nullptr || entry.builtin != 0)) {
                return false;
            }
        }
        return true;
    }

    // Whether the unit has room for variant here without reaching a limit, which a reading would
    // stop at where a copy would not.
    bool roomFor(const Variant& variant) const
    {
        const Sizes now = sizes();
        for (const Table table : { tokensTable, invocationsTable, argumentsTable, readingsTable })
            if (std::size_t{ now[table] } + variant.total[table] >= expandedTokenLimit)
                return false;
        return madeText + variant.madeText < madeTextLimit && includeDepth + variant.depthRel < includeDepthLimit &&
               stack.size() + variant.stackRel < replacementDepthLimit;
    }

    // Starts the frame of the reading of target, which `include` is about to read: found where
    // found says, its `#include` at `at` in branch outer.
    void beginFrame(SourceFile& target, const Found& found, std::uint32_t outer, std::uint32_t at)
    {
        Frame frame;
        frame.serial = ++lastSerial;
        frame.scalars = Scalars{ target.id, answers, microsoft, strictC, static_cast<std::uint8_t>(trigraphs ? (*trigraphs ? 2 : 1) : 0), rootsId, found.root, found.name,
                                 found.directory };
        frame.base = sizes();
        frame.keyBegin = static_cast<std::uint32_t>(frameKeys.size());
        frame.writeBegin = static_cast<std::uint32_t>(frameWrites.size());
        frame.onceBegin = static_cast<std::uint32_t>(frameOnce.size());
        frame.childBegin = static_cast<std::uint32_t>(frameChildren.size());
        frame.counts = counts();
        frame.madeText = madeText;
        frame.includeDepth = includeDepth;
        frame.stackBase = stack.size();
        frame.deepestSaved = std::exchange(deepestStack, stack.size());
        frame.importSaved = std::exchange(importSeen, false);
        frame.outer = outer;
        frame.pushed = pushedMacros.size();
        frame.at = at;
        frames.push_back(frame);
        if (frameSearches.size() < frames.size())
            frameSearches.resize(frames.size());
        frameSearches[frames.size() - 1].clear();
        for (const std::uint32_t word : wordsOf(target))
            note(word);
        for (const std::uint32_t name : { special.char8, special.charUnsigned, special.wcharUnsigned, special.wcharWidth, special.cVersion })
            note(name);
    }

    // The relative numbers a variant keeps: of a call (0 none), of a branch (0 the one its
    // `#include` stands in), of a token, argument or reading (from the variant's start). ok turns
    // false at a number that points before the variant, which a variant cannot keep.
    struct Relative {
        Sizes base{};
        Sizes end{};
        std::uint32_t outer = 0;
        bool ok = true;

        std::uint32_t call(std::uint32_t x)
        {
            if (x == 0)
                return 0;
            ok = ok && x >= base[invocationsTable] && x < end[invocationsTable];
            return x - base[invocationsTable] + 1;
        }
        std::uint32_t branch(std::uint32_t x)
        {
            if (x >= base[branchesTable] && x < end[branchesTable])
                return x - base[branchesTable] + 1;
            ok = ok && x == outer;
            return 0;
        }
        std::uint32_t index(Table table, std::uint32_t x)
        {
            ok = ok && x >= base[table] && x <= end[table];
            return x - base[table];
        }
    };
    struct Absolute {
        Sizes base{};
        std::uint32_t outer = 0;
        std::uint32_t call(std::uint32_t s) const { return s == 0 ? 0 : base[invocationsTable] + s - 1; }
        std::uint32_t branch(std::uint32_t s) const { return s == 0 ? outer : base[branchesTable] + s - 1; }
        std::uint32_t index(Table table, std::uint32_t s) const { return base[table] + s; }
    };

    // Each of the unit's records as a variant keeps it, and back. Only those numbers change.
    static SourceToken relative(SourceToken token, Relative& r)
    {
        token.invocation = r.call(token.invocation);
        token.branch = r.branch(token.branch);
        return token;
    }
    static SourceToken absolute(SourceToken token, const Absolute& a)
    {
        token.invocation = a.call(token.invocation);
        token.branch = a.branch(token.branch);
        return token;
    }
    static SourceInvocation relative(SourceInvocation call, Relative& r)
    {
        const bool placed = call.parent == 0 && !call.inDirective;
        call.parent = r.call(call.parent);
        call.written = r.call(call.written);
        call.outer = r.call(call.outer);
        call.copyOf = r.call(call.copyOf);
        call.firstArgument = r.index(argumentsTable, call.firstArgument);
        if (placed) {
            call.firstToken = r.index(tokensTable, call.firstToken);
            call.endToken = r.index(tokensTable, call.endToken);
        } else {
            r.ok = r.ok && call.firstToken == 0 && call.endToken == 0;
        }
        return call;
    }
    static SourceInvocation absolute(SourceInvocation call, const Absolute& a)
    {
        const bool placed = call.parent == 0 && !call.inDirective;
        call.parent = a.call(call.parent);
        call.written = a.call(call.written);
        call.outer = a.call(call.outer);
        call.copyOf = a.call(call.copyOf);
        call.firstArgument = a.index(argumentsTable, call.firstArgument);
        if (placed) {
            call.firstToken = a.index(tokensTable, call.firstToken);
            call.endToken = a.index(tokensTable, call.endToken);
        }
        return call;
    }
    static CallState relative(CallState state, Relative& r)
    {
        state.jump = r.call(state.jump);
        return state;
    }
    static CallState absolute(CallState state, const Absolute& a)
    {
        state.jump = a.call(state.jump);
        return state;
    }
    static SourceBranch relative(SourceBranch branch, Relative& r)
    {
        branch.parent = r.branch(branch.parent);
        branch.group = r.branch(branch.group);
        return branch;
    }
    static SourceBranch absolute(SourceBranch branch, const Absolute& a)
    {
        branch.parent = a.branch(branch.parent);
        branch.group = a.branch(branch.group);
        return branch;
    }
    static SourceLineChange relative(SourceLineChange change, Relative& r)
    {
        change.firstToken = r.index(tokensTable, change.firstToken);
        change.endToken = r.index(tokensTable, change.endToken);
        return change;
    }
    static SourceLineChange absolute(SourceLineChange change, const Absolute& a)
    {
        change.firstToken = a.index(tokensTable, change.firstToken);
        change.endToken = a.index(tokensTable, change.endToken);
        return change;
    }

    // Keeps the own entries of the frame's reading of one table, those between the variants it
    // includes, as convert gives them; counts how many come before each of those variants.
    template <class Entry, class Stored, class Convert>
    void keepOwn(const std::vector<Entry>& table, std::vector<Stored>& pool, Table which, const Frame& frame, std::span<const FrameChild> children,
                 std::span<StoredChild> stored, const Sizes& end, Variant& variant, Convert&& convert)
    {
        variant.ownBegin[which] = static_cast<std::uint32_t>(pool.size());
        std::uint32_t at = frame.base[which];
        for (std::size_t i = 0; i < children.size(); ++i) {
            for (; at < children[i].base[which]; ++at)
                pool.push_back(convert(table[at]));
            stored[i].ownBefore[which] = static_cast<std::uint32_t>(pool.size()) - variant.ownBegin[which];
            at += variants[children[i].variant].total[which];
        }
        for (; at < end[which]; ++at)
            pool.push_back(convert(table[at]));
        variant.ownCount[which] = static_cast<std::uint32_t>(pool.size()) - variant.ownBegin[which];
    }

    // Keeps the reading of the frame just closed as a variant and returns its number, or none32
    // when one of its numbers points before it.
    std::uint32_t keep(const Frame& frame)
    {
        const Sizes end = sizes();
        const std::uint32_t number = static_cast<std::uint32_t>(variants.size());
        Variant variant;
        variant.file = frame.scalars.file;
        for (std::size_t table = 0; table < tableCount; ++table)
            variant.total[table] = end[table] - frame.base[table];
        // The pools as they were, to take back a variant that cannot be kept.
        const std::array<std::size_t, 14> before = { tokenPool.size(), invocationPool.size(), callPool.size(), argumentPool.size(), branchPool.size(),
                                                     readingPool.size(), lineChangePool.size(), problemPool.size(), pairPool.size(), namePool.size(),
                                                     undefinedTestPool.size(), keyPool.size(), writePool.size(), childPool.size() };
        const std::span<const FrameChild> children(frameChildren.data() + frame.childBegin, frameChildren.size() - frame.childBegin);
        variant.childBegin = static_cast<std::uint32_t>(childPool.size());
        variant.childCount = static_cast<std::uint32_t>(children.size());
        childPool.resize(childPool.size() + children.size());
        const std::span<StoredChild> stored(childPool.data() + variant.childBegin, children.size());
        Relative r{ frame.base, end, frame.outer };
        for (std::size_t i = 0; i < children.size(); ++i) {
            stored[i].variant = children[i].variant;
            stored[i].at = children[i].at;
            stored[i].outer = r.branch(children[i].outer);
        }
        unit->readings[frame.base[readingsTable]].variant = number;
        keepOwn(unit->tokens, tokenPool, tokensTable, frame, children, stored, end, variant, [&](const SourceToken& token) { return relative(token, r); });
        keepOwn(unit->invocations, invocationPool, invocationsTable, frame, children, stored, end, variant,
                [&](const SourceInvocation& call) { return relative(call, r); });
        {
            // The calls' states, beside their records.
            std::uint32_t at = frame.base[invocationsTable];
            for (const FrameChild& child : children) {
                for (; at < child.base[invocationsTable]; ++at)
                    callPool.push_back(relative(calls[at], r));
                at += variants[child.variant].total[invocationsTable];
            }
            for (; at < end[invocationsTable]; ++at)
                callPool.push_back(relative(calls[at], r));
        }
        keepOwn(unit->arguments, argumentPool, argumentsTable, frame, children, stored, end, variant, [](const SourceArgument& argument) { return argument; });
        keepOwn(unit->branches, branchPool, branchesTable, frame, children, stored, end, variant, [&](const SourceBranch& branch) { return relative(branch, r); });
        bool first = true;
        keepOwn(unit->readings, readingPool, readingsTable, frame, children, stored, end, variant, [&](SourceReading reading) {
            // Its own: the reading that includes it and where are those of the place it is copied
            // to.
            reading.parent = std::exchange(first, false) ? none32 : r.index(readingsTable, reading.parent);
            if (reading.parent == none32)
                reading.at = 0;
            reading.firstToken = r.index(tokensTable, reading.firstToken);
            reading.endToken = r.index(tokensTable, reading.endToken);
            return reading;
        });
        keepOwn(unit->lineChanges, lineChangePool, lineChangesTable, frame, children, stored, end, variant,
                [&](const SourceLineChange& change) { return relative(change, r); });
        keepOwn(unit->problems, problemPool, problemsTable, frame, children, stored, end, variant, [](const SourceProblem& problem) { return problem; });
        keepOwn(unit->guesses, pairPool, guessesTable, frame, children, stored, end, variant,
                [&](std::pair<std::uint32_t, std::uint32_t> guess) { return std::pair{ guess.first, r.index(tokensTable, guess.second) }; });
        auto same = [](const auto& entry) { return entry; };
        keepOwn(unit->unresolved, namePool, unresolvedTable, frame, children, stored, end, variant, same);
        keepOwn(unit->ambiguous, namePool, ambiguousTable, frame, children, stored, end, variant, same);
        keepOwn(unit->included, pairPool, includedTable, frame, children, stored, end, variant, same);
        keepOwn(unit->undefinedTests, undefinedTestPool, undefinedTestsTable, frame, children, stored, end, variant, same);
        keepOwn(unit->queries, namePool, queriesTable, frame, children, stored, end, variant, same);
        keepOwn(unit->unanswered, namePool, unansweredTable, frame, children, stored, end, variant, same);
        keepOwn(unit->assumedHeaders, namePool, assumedHeadersTable, frame, children, stored, end, variant, same);
        keepOwn(unit->absentHeaders, namePool, absentHeadersTable, frame, children, stored, end, variant, same);
        if (!r.ok) {
            unit->readings[frame.base[readingsTable]].variant = none32;
            tokenPool.resize(before[0]);
            invocationPool.resize(before[1]);
            callPool.resize(before[2]);
            argumentPool.resize(before[3]);
            branchPool.resize(before[4]);
            readingPool.resize(before[5]);
            lineChangePool.resize(before[6]);
            problemPool.resize(before[7]);
            pairPool.resize(before[8]);
            namePool.resize(before[9]);
            undefinedTestPool.resize(before[10]);
            childPool.resize(before[13]);
            return none32;
        }
        variant.keyBegin = static_cast<std::uint32_t>(keyPool.size());
        keyPool.insert(keyPool.end(), frameKeys.begin() + frame.keyBegin, frameKeys.end());
        variant.keyCount = static_cast<std::uint32_t>(keyPool.size()) - variant.keyBegin;
        variant.writeBegin = static_cast<std::uint32_t>(writePool.size());
        for (std::size_t i = frame.writeBegin; i < frameWrites.size(); ++i) {
            const std::uint32_t name = frameWrites[i].first;
            writePool.push_back(KeyEntry{ name, slots[name].builtin, slots[name].macro, 0 });
        }
        variant.writeCount = static_cast<std::uint32_t>(writePool.size()) - variant.writeBegin;
        variant.onceBegin = static_cast<std::uint32_t>(oncePool.size());
        for (std::size_t i = frame.onceBegin; i < frameOnce.size(); ++i)
            oncePool.push_back(frameOnce[i].first);
        variant.onceCount = static_cast<std::uint32_t>(oncePool.size()) - variant.onceBegin;
        const std::vector<SearchKey>& searches = frameSearches[frames.size() - 1];
        variant.searchBegin = static_cast<std::uint32_t>(searchPool.size());
        variant.searchCount = static_cast<std::uint32_t>(searches.size());
        searchPool.insert(searchPool.end(), searches.begin(), searches.end());
        const std::array<std::size_t, countKinds> now = counts();
        for (std::size_t i = 0; i < countKinds; ++i)
            variant.counts[i] = now[i] - frame.counts[i];
        variant.madeText = madeText - frame.madeText;
        variant.depthRel = frame.depthRel;
        variant.stackRel = static_cast<std::uint32_t>(deepestStack - frame.stackBase);
        variant.imports = importSeen;
        // The first and last tokens of the program it holds, and the words `Session::classify`
        // reads.
        const SourceToken* firstActive = nullptr;
        const SourceToken* lastActive = nullptr;
        for (std::uint32_t i = frame.base[tokensTable]; i < end[tokensTable]; ++i) {
            const SourceToken& token = unit->tokens[i];
            if (!(token.flags & tokenInactive)) {
                firstActive = firstActive == nullptr ? &token : firstActive;
                lastActive = &token;
            }
            if (token.flags & tokenWord)
                variant.guessMask |= token.spelling == special.nullWord                                              ? 1
                                     : token.kind == TokenKind::literal && token.literal == LiteralClass::trueValue  ? 2
                                     : token.kind == TokenKind::literal && token.literal == LiteralClass::falseValue ? 4
                                                                                                                     : 0;
        }
        variant.edgeString = (firstActive != nullptr && firstActive->literal == LiteralClass::string) ||
                             (lastActive != nullptr && lastActive->literal == LiteralClass::string);
        variants.push_back(variant);
        variantsOf[frame.scalars].push_back(number);
        return number;
    }

    // Ends the frame of the reading just read to its end: keeps it when it can be kept, and gives
    // what it noted, wrote and included to the frame that includes it.
    void endFrame()
    {
        const Frame frame = frames.back();
        const bool closedOutsideCall = argumentsOf == 0;
        const std::uint32_t number = frame.kept && closedOutsideCall && pushedMacros.size() == frame.pushed ? keep(frame) : none32;
        ++replayCounts.read;
        ++(number == none32 ? replayCounts.notKept : replayCounts.kept);
        frames.pop_back();
        importSeen = frame.importSaved || importSeen;
        deepestStack = std::max(frame.deepestSaved, deepestStack);
        if (frames.empty()) {
            frameKeys.resize(frame.keyBegin);
            frameWrites.resize(frame.writeBegin);
            frameOnce.resize(frame.onceBegin);
            frameChildren.resize(frame.childBegin);
            return;
        }
        // A reading not kept is kept as a part of the one that includes it: what it rests on beyond
        // its key is in that one, or that one is not kept either (`unkept`).
        Frame& parent = frames.back();
        parent.depthRel = std::max(parent.depthRel, frame.depthRel + 1);
        // What the parent had noted before stays as the parent noted it.
        std::size_t kept = frame.keyBegin;
        for (std::size_t i = frame.keyBegin; i < frameKeys.size(); ++i) {
            const KeyEntry entry = frameKeys[i];
            std::uint32_t& stamp = entry.name & onceName ? onceNotedIn[entry.name & ~onceName] : notedIn[entry.name];
            stamp = parent.serial;
            if (entry.replaced != parent.serial)
                frameKeys[kept++] = entry;
        }
        frameKeys.resize(kept);
        auto mergeWritten = [&](std::vector<std::pair<std::uint32_t, std::uint32_t>>& written, std::size_t begin, std::vector<std::uint32_t>& stamps) {
            std::size_t at = begin;
            for (std::size_t i = begin; i < written.size(); ++i) {
                stamps[written[i].first] = parent.serial;
                if (written[i].second != parent.serial)
                    written[at++] = written[i];
            }
            written.resize(at);
        };
        mergeWritten(frameWrites, frame.writeBegin, writtenIn);
        mergeWritten(frameOnce, frame.onceBegin, onceWrittenIn);
        frameChildren.resize(frame.childBegin);
        if (number != none32)
            frameChildren.push_back(FrameChild{ number, frame.base, frame.at, frame.outer });
    }

    // Copies the records of variant number, its included variants' at their places, numbered from
    // where the unit's tables end. includer: the reading that includes it; outer: the branch its
    // `#include` stands in; at: where that `#include`'s `#` is.
    void copyVariant(std::uint32_t number, std::uint32_t includer, std::uint32_t outer, std::uint32_t at)
    {
        const Variant& variant = variants[number];
        const Absolute a{ sizes(), outer };
        const std::uint32_t own = a.base[readingsTable];
        Sizes done{};
        auto copyOwn = [&](const Sizes& upTo) {
            auto copy = [&](auto& table, const auto& pool, Table which, auto&& convert) {
                const std::uint32_t from = variant.ownBegin[which] + done[which];
                const std::uint32_t to = variant.ownBegin[which] + upTo[which];
                for (std::uint32_t i = from; i < to; ++i)
                    table.push_back(convert(pool[i]));
            };
            copy(unit->tokens, tokenPool, tokensTable, [&](const SourceToken& token) { return absolute(token, a); });
            copy(unit->invocations, invocationPool, invocationsTable, [&](const SourceInvocation& call) { return absolute(call, a); });
            copy(calls, callPool, invocationsTable, [&](const CallState& state) { return absolute(state, a); });
            copy(unit->arguments, argumentPool, argumentsTable, [](const SourceArgument& argument) { return argument; });
            copy(unit->branches, branchPool, branchesTable, [&](const SourceBranch& branch) { return absolute(branch, a); });
            copy(unit->readings, readingPool, readingsTable, [&](SourceReading reading) {
                if (reading.parent == none32) {
                    reading.parent = includer;
                    reading.at = at;
                } else {
                    reading.parent = a.index(readingsTable, reading.parent);
                }
                reading.firstToken = a.index(tokensTable, reading.firstToken);
                reading.endToken = a.index(tokensTable, reading.endToken);
                return reading;
            });
            copy(unit->lineChanges, lineChangePool, lineChangesTable, [&](const SourceLineChange& change) { return absolute(change, a); });
            copy(unit->problems, problemPool, problemsTable, [](const SourceProblem& problem) { return problem; });
            copy(unit->guesses, pairPool, guessesTable,
                 [&](std::pair<std::uint32_t, std::uint32_t> guess) { return std::pair{ guess.first, a.index(tokensTable, guess.second) }; });
            auto same = [](const auto& entry) { return entry; };
            copy(unit->unresolved, namePool, unresolvedTable, same);
            copy(unit->ambiguous, namePool, ambiguousTable, same);
            copy(unit->included, pairPool, includedTable, same);
            copy(unit->undefinedTests, undefinedTestPool, undefinedTestsTable, same);
            copy(unit->queries, namePool, queriesTable, same);
            copy(unit->unanswered, namePool, unansweredTable, same);
            copy(unit->assumedHeaders, namePool, assumedHeadersTable, same);
            copy(unit->absentHeaders, namePool, absentHeadersTable, same);
            done = upTo;
        };
        for (std::uint32_t i = variant.childBegin; i < variant.childBegin + variant.childCount; ++i) {
            const StoredChild child = childPool[i];
            copyOwn(child.ownBefore);
            copyVariant(child.variant, own, a.branch(child.outer), child.at);
        }
        copyOwn(variant.ownCount);
    }

    // Replays the inclusion of target that `include` is about to read, when a variant of it holds
    // here: its records copied, its writes made, its counts added. at, outer: where its `#include`
    // is and the branch that stands in. Returns false when none holds.
    bool replayed(const SourceFile& target, const Found& found, std::uint32_t outer, std::uint32_t at)
    {
        const auto start = std::chrono::steady_clock::now();
        const Scalars scalars{ target.id, answers, microsoft, strictC, static_cast<std::uint8_t>(trigraphs ? (*trigraphs ? 2 : 1) : 0), rootsId, found.root, found.name,
                               found.directory };
        const auto known = variantsOf.find(scalars);
        std::uint32_t number = none32;
        if (known != variantsOf.end())
            for (const std::uint32_t candidate : known->second)
                if (roomFor(variants[candidate]) && keyHolds(variants[candidate])) {
                    number = candidate;
                    break;
                }
        const auto matched = std::chrono::steady_clock::now();
        replayCounts.verifySeconds += std::chrono::duration<double>(matched - start).count();
        if (number == none32)
            return false;
        const Variant& variant = variants[number];
        // What the variant rests on is now what the reading at hand rests on too.
        for (std::uint32_t i = variant.keyBegin; i < variant.keyBegin + variant.keyCount; ++i) {
            const std::uint32_t name = keyPool[i].name;
            if (name & onceName)
                noteOnce(name & ~onceName);
            else
                note(name);
        }
        for (std::uint32_t i = variant.searchBegin; i < variant.searchBegin + variant.searchCount; ++i) {
            const auto [entry, at] = outerSearch(searchPool[i].header);
            noteSearch(at, entry);
        }
        const Sizes base = sizes();
        const Context* includer = fileContext();
        copyVariant(number, includer != nullptr ? includer->reading : none32, outer, at);
        for (std::uint32_t i = variant.writeBegin; i < variant.writeBegin + variant.writeCount; ++i) {
            const KeyEntry& write = writePool[i];
            noteWrite(write.name);
            Slot& entry = slot(write.name);
            entry.macro = write.macro;
            entry.builtin = write.builtin;
        }
        for (std::uint32_t i = variant.onceBegin; i < variant.onceBegin + variant.onceCount; ++i)
            obeyOnce(oncePool[i]);
        unit->macrosDefined += variant.counts[0];
        unit->expansions += variant.counts[1];
        unit->includesResolved += variant.counts[2];
        unit->includesSkipped += variant.counts[3];
        unit->conditions += variant.counts[4];
        unit->definedFromExpansion += variant.counts[5];
        madeText += variant.madeText;
        importSeen = importSeen || variant.imports;
        deepestStack = std::max(deepestStack, stack.size() + variant.stackRel);
        if (!frames.empty()) {
            frames.back().depthRel = std::max(frames.back().depthRel, variant.depthRel + 1);
            frameChildren.push_back(FrameChild{ number, base, at, outer });
        }
        ++replayCounts.replayed;
        replayCounts.copySeconds += secondsSince(matched);
        return true;
    }

public:
    // The bytes the variants kept take.
    std::size_t replayBytes() const
    {
        auto bytes = [](const auto& pool) { return pool.capacity() * sizeof(pool[0]); };
        return bytes(variants) + bytes(keyPool) + bytes(writePool) + bytes(oncePool) + bytes(childPool) + bytes(searchPool) + bytes(tokenPool) + bytes(invocationPool) + bytes(callPool) +
               bytes(argumentPool) + bytes(branchPool) + bytes(readingPool) + bytes(lineChangePool) + bytes(problemPool) + bytes(pairPool) + bytes(namePool) +
               bytes(undefinedTestPool);
    }

    // The number SourceReading::variant has for the reading of the variant numbered number, once
    // the unit is finished: none32 for one whose edge a string may cross, else the variant with
    // what NULL, true and false were where it starts (guessed, as `Session::classify` has it) for
    // those of them it holds.
    std::uint32_t publishedVariant(std::uint32_t number, std::uint8_t guessed) const
    {
        if (number == none32 || variants[number].edgeString)
            return none32;
        return number * 8 + (guessed & variants[number].guessMask);
    }

private:
    SourceFiles& files;
    SourceNames& names;
    Repository& repository;
    const SpecialNames& special;

    // The unit at hand.
    SourceUnit* unit = nullptr;
    const Answers* answers = nullptr;
    SourceFile* main = nullptr;
    const IncludeRoots* roots = nullptr;
    std::uint32_t rootsId = 0;
    std::string_view mainName;
    std::vector<Slot> slots;                // by name
    // By name, 64 to a word: whether the name's slot was touched in this unit. A unit's words are
    // mostly no macros, and their slots lie all over a table of every spelling of the run; this one
    // is 128 times smaller and stays in the cache.
    std::vector<std::uint64_t> mayBe;
    std::vector<std::uint32_t> touched;     // the names whose slot is not empty
    // What a unit starts with, by the file of the lines it starts with (`SourceFiles::predefined`,
    // one for each text and so for each dialect): the slots those lines and the preprocessor's own
    // names leave, the problems the lines have, and what the lines say of the dialect.
    struct Start {
        std::vector<std::pair<std::uint32_t, Slot>> slots;
        std::vector<SourceProblem> problems;
        bool microsoft = false;
        bool strictC = false;
    };
    std::unordered_map<const SourceFile*, Start> starts;
    std::vector<bool> once;                 // by file: its `#pragma once` was obeyed
    std::vector<std::uint32_t> onceFiles;   // those files
    std::vector<Context> stack;             // what is being read, innermost last
    std::vector<Conditional> conditionals;  // the open conditionals of the files being read
    std::vector<SourceToken> scratch;       // each call's tokens as read, and each replacement
    int scratchHeld = 0;                    // not 0 while an index into `scratch` is held where a replacement may end
    std::vector<SourceToken> expanded;      // arguments and conditions expanded, innermost last
    std::vector<std::uint32_t> bounds;      // where each argument of the calls at hand is
    std::vector<SourceToken> pasted;        // what the text of a `##` scans as
    std::size_t madeText = 0;               // the bytes of text the `#` and `##` of the unit made, for `madeTextLimit`
    SourceToken pragmaToken;                // the token of the `#pragma` line just obeyed, when pragmaMade
    bool pragmaMade = false;
    std::string pragmaText;                 // the line a `_Pragma("...")` stands for
    std::vector<SourceToken> pragmaTokens;  // and its tokens
    // Each `push_macro`: the name, and its macro and built-in one then.
    struct Pushed {
        std::uint32_t name;
        const Macro* macro;
        std::uint32_t builtin;
    };
    std::vector<Pushed> pushedMacros;
    std::optional<bool> trigraphs; // what the unit's command says of trigraphs
    std::unordered_map<Search, Found, SearchHash> searches; // what each search of this run came to
    std::string built;                      // text being made: of a `#`, a `##`, a `__FILE__`, a header's name
    std::string path;                       // a header's path being tried
    std::uint64_t counter = 0;              // `__COUNTER__`
    std::size_t includeDepth = 0;
    int depth = 0;                          // how deep in arguments the expansion at hand is
    std::uint32_t argumentsOf = 0;          // the macro whose call's arguments are being read from a file, 0 for none
    std::vector<CallState> calls;                                  // by invocation
    std::vector<std::uint32_t> carryChain;                         // `carried`'s: the calls to copy, innermost first
    std::vector<std::pair<std::uint32_t, std::uint32_t>> carries;  // by invocation: the call that took its tokens last, and its record under that call
    std::uint32_t openCall = 0;                                    // the call in a file's own text whose replacement is being read, 0 for none
    int directiveDepth = 0;                                        // not 0 while a directive is obeyed
    bool stopped = false;
    bool microsoft = false;                 // the unit is read as Microsoft's compiler reads it: it starts with `_MSC_VER`
    bool strictC = false;                   // the unit is C of 1999 or later without GNU's extensions, by `__STRICT_ANSI__` and `__STDC_VERSION__`
    // The condition at hand.
    std::size_t cursor = 0;
    SourceFile* directiveFile = nullptr;        // the file of the directive whose line is being expanded, null outside one
    const SourceToken* conditionAt = nullptr;   // the `#` of the condition at hand, null outside one
    std::vector<std::uint32_t> undefinedNames;  // the names it asked for that are no macros
    bool malformed = false;                     // it is no expression
    bool failed = false;                        // it holds what clang rejects, which was named
};

// The target of predefines.txt that a --target names, empty when the file has none for it.
std::string_view knownTarget(std::string_view triple)
{
    // arch-vendor-os-environment, the vendor or the environment left out or both: clang predefines
    // nothing by the vendor. Anything more, a version of the system or of the compiler among it
    // (`windows-msvc19.38`, `macosx14.0`) or another environment (`gnux32`, `musl`), changes the
    // macros, so the triple is no target predefines.txt has.
    std::string_view parts[5];
    std::size_t count = 0;
    for (std::size_t start = 0; count < 5;) {
        const std::size_t end = std::min(triple.find('-', start), triple.size());
        parts[count++] = triple.substr(start, end - start);
        if (end == triple.size())
            break;
        start = end + 1;
    }
    const bool arm = parts[0] == "aarch64" || parts[0] == "arm64";
    if (count < 2 || count > 4 || (!arm && parts[0] != "x86_64" && parts[0] != "amd64"))
        return {};
    // The system is the last part or the one before it, with the environment last.
    const bool last = parts[count - 1] == "linux" || parts[count - 1] == "windows" || parts[count - 1] == "darwin" || parts[count - 1] == "macos" ||
                      parts[count - 1] == "macosx";
    const std::string_view system = last ? parts[count - 1] : count > 2 ? parts[count - 2]
                                                                        : std::string_view();
    const std::string_view environment = last ? std::string_view() : parts[count - 1];
    if (system == "windows" && (environment.empty() || environment == "msvc"))
        return arm ? "aarch64-pc-windows-msvc" : "x86_64-pc-windows-msvc";
    if (system == "linux" && (environment.empty() || environment == "gnu"))
        return arm ? "aarch64-unknown-linux-gnu" : "x86_64-unknown-linux-gnu";
    if ((system == "darwin" || system == "macos" || system == "macosx") && environment.empty())
        return arm ? "arm64-apple-darwin" : "x86_64-apple-darwin";
    return {};
}

// Appends to text what clang predefines for a unit, and puts into answers what it answers the
// unit's questions: the lines of every section of predefines.txt whose heading names nothing the
// unit is not (the file says how it is laid out). language: c or c++. driver: clang or cl.
// standard: the unit's -std as written, empty for none. names: where an answer's question and
// operand are numbered. Returns whether a section for that standard was among them.
bool appendPredefined(std::string& text, Answers& answers, SourceNames& names, std::string_view language, std::string_view target, std::string_view driver,
                      std::string_view standard)
{
    const std::string_view data(predefinesText, predefinesSize);
    bool wanted = false;
    bool standardFound = false;
    for (std::size_t at = 0; at < data.size();) {
        const std::size_t end = std::min(data.find('\n', at), data.size());
        const std::string_view line = data.substr(at, end - at);
        at = end + 1;
        if (wanted && line.starts_with("#answer ")) {
            // `#answer question(operand) number`; 0 takes back an earlier section's answer.
            const std::size_t open = line.find('(');
            const std::size_t close = line.rfind(')');
            const std::string_view number = line.substr(close + 2);
            const std::uint64_t key = answerKey(names.id(line.substr(8, open - 8)), names.id(line.substr(open + 1, close - open - 1)));
            if (number == "0")
                answers.erase(key);
            else
                answers[key] = names.id(number);
            continue;
        }
        if (!line.starts_with('[')) {
            if (wanted)
                text.append(line).push_back('\n');
            continue;
        }
        std::string_view rest = line.substr(1, line.size() - 2);
        auto word = [&] {
            const std::size_t space = std::min(rest.find(' '), rest.size());
            const std::string_view first = rest.substr(0, space);
            rest.remove_prefix(std::min(space + 1, rest.size()));
            return first;
        };
        wanted = word() == language;
        bool standards = false; // the words from here on are standards
        bool named = false;
        while (wanted && !rest.empty()) {
            const std::string_view next = word();
            if (standards)
                named = named || next == standard;
            else if (next == "std")
                standards = true;
            else
                wanted = next == target || next == driver;
        }
        wanted = wanted && named == standards;
        standardFound = standardFound || (wanted && standards);
    }
    return standardFound;
}

// The search order clang makes of a command's directories. lists: those of -iquote, of -I, of
// -isystem and of -idirafter, each in the command's order. A directory named twice is searched
// once: one of -iquote at its first place among those; one of the others at its first place among
// them, except that a -I directory which is also one of -isystem or -idirafter is searched at that
// one's place (fixtures/tokens' `includeOrder`: `<p.h>` and `<o.h>`). An #include_next would
// otherwise find a header again in the directory it came from.
IncludeRoots searchOrder(std::span<std::vector<IncludeRoot>, 4> lists)
{
    IncludeRoots order;
    std::vector<std::string> keys; // `normalizedPath` of each directory of the order
    std::vector<bool> system;      // whether it is of -isystem or -idirafter
    for (std::size_t kind = 0; kind < 4; ++kind) {
        if (kind == 1)
            order.angled = order.all.size();
        for (IncludeRoot& root : lists[kind]) {
            std::string key = normalizedPath(root.path);
            const auto twin = std::find(keys.begin() + static_cast<std::ptrdiff_t>(kind == 0 ? 0 : order.angled), keys.end(), key);
            if (twin != keys.end()) {
                const std::ptrdiff_t at = twin - keys.begin();
                if (kind < 2 || system[static_cast<std::size_t>(at)])
                    continue;
                order.all.erase(order.all.begin() + at);
                system.erase(system.begin() + at);
                keys.erase(twin);
            }
            order.all.push_back(std::move(root));
            keys.push_back(std::move(key));
            system.push_back(kind > 1);
        }
    }
    return order;
}

// What a compile command says of preprocessing its unit. The unit starts with what clang predefines
// for target (as predefines.txt names it; the host's without a --target), the driver (cl: a
// cl-style command, so clang-cl's) and standard (the -std as written, empty for none), then with
// defines: the `#define` and `#undef` lines of the command's -D and -U. Options that change the
// macros further (-O, -m, /MD, -fno-exceptions) are not read; `-ansi` is the -std of the oldest
// standard. unknownTarget: a --target that predefines.txt has nothing for, when the command has
// one. unread: the first option forge does not read that changes what the unit's text is: a
// language other than the file's (-x, /TC, /TP), a file included first (-include, /FI, -imacros),
// Microsoft's extensions where the target has none or the reverse, an -stdlib clang does not take.
// library: the C++ standard library (`libraryOf`). trigraphs: whether the last of -trigraphs,
// -ftrigraphs and -fno-trigraphs turns trigraphs on, none for none. roots: the directories its
// headers are searched in (-iquote, -I and /I, -isystem and /external:I, /imsvc, those of
// /winsysroot and its companions, -idirafter), in clang's order, with the compiler's own (clang's
// resource directory, gcc's directories). msvcProblem, msvcMissing: what `msvcHeaderDirectories`
// says is not there, empty for nothing; msvcToolsScanned, msvcKitScanned: its toolsScanned and
// kitScanned; compilerProblem, compilerMissing: the same of the compiler's own headers
// (`compilerHeaders`, or a -resource-dir without an include directory).
struct CommandOptions {
    std::string defines;
    IncludeRoots roots;
    std::string_view target = hostTarget;
    std::string_view standard;
    bool cl = false;
    std::string_view unknownTarget;
    std::string unread;
    std::optional<bool> trigraphs;
    SourceLibrary library = SourceLibrary::none;
    std::string_view msvcProblem;
    std::string_view msvcMissing;
    bool msvcToolsScanned = false;
    bool msvcKitScanned = false;
    std::string_view compilerProblem;
    std::string_view compilerMissing;
};

// The -std of a unit without a compile command: the newest standard whose keywords the scanner
// knows (`newestMode`), with GNU's extensions as clang's own default has them. Not clang's default
// (gnu++17, gnu++14 for a Windows target, gnu17): code without a database is as likely new as old,
// and C++20's keywords read as names make a requires-clause a declaration. c: the unit is C.
std::string_view standardWithoutCommand(bool c)
{
    return c ? "gnu23" : "gnu++23";
}

// Whether path names a directory.
bool isDirectory(const std::string& path)
{
    std::error_code error;
    return std::filesystem::is_directory(pathFromUtf8(path), error);
}

// A version as clang 23.1.1's `VersionTuple::tryParse` reads one: numbers, count of them, in order;
// those not written are 0, so `numbers` orders versions as clang does.
struct Version {
    std::array<std::uint32_t, 5> numbers{};
    std::size_t count = 0;
};

// The version name spells: one to five runs of decimal digits joined by dots and nothing else, none
// otherwise. As in clang (llvm/lib/Support/VersionTuple.cpp), a number wraps at 2^32, the second
// and third keep their low 31 bits, and a fourth from 2^20 or a fifth from 2^10 makes no version.
std::optional<Version> versionOf(std::string_view name)
{
    Version version;
    for (std::size_t at = 0;;) {
        if (version.count == version.numbers.size() || at == name.size() || digitValue(name[at], 10) < 0)
            return std::nullopt;
        std::uint32_t number = 0;
        for (; at < name.size() && digitValue(name[at], 10) >= 0; ++at)
            number = number * 10 + static_cast<std::uint32_t>(digitValue(name[at], 10));
        if ((version.count == 3 && number >= 1u << 20) || (version.count == 4 && number >= 1u << 10))
            return std::nullopt;
        version.numbers[version.count] = version.count == 1 || version.count == 2 ? number & 0x7FFFFFFFu : number;
        ++version.count;
        if (at == name.size())
            return version;
        if (name[at++] != '.')
            return std::nullopt;
    }
}

// The name of the directory in directory with the newest version (`versionOf`), of those for which
// has holds, the first met of equal ones; empty for none, as for a version of zeros, which clang's
// `getHighestNumericTupleInDirectory` never takes. has: given the directory's path.
template <typename Has>
std::string newestVersion(const std::string& directory, Has has)
{
    std::string newest;
    Version highest;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(pathFromUtf8(directory), error), end; !error && entry != end; entry.increment(error)) {
        std::error_code kind;
        if (!entry->is_directory(kind))
            continue;
        std::string name = pathToUtf8(entry->path().filename());
        if (const std::optional<Version> version = versionOf(name); version && version->numbers > highest.numbers && has(joinPath(directory, name))) {
            highest = *version;
            newest = std::move(name);
        }
    }
    return newest;
}

// Whether the version named a is newer than b, the name of none when empty; each named by
// `newestVersion`.
bool newerVersion(std::string_view a, std::string_view b)
{
    return b.empty() || versionOf(a)->numbers > versionOf(b)->numbers;
}

// path with parts put after it as clang's `llvm::sys::path::append` puts them: an empty part adds
// nothing, and the host's separator stands between two parts that have none there.
std::string appendPath(std::string path, std::initializer_list<std::string_view> parts)
{
    for (std::string_view part : parts) {
        if (part.empty())
            continue;
        if (!path.empty() && !isSeparator(path.back()) && !isSeparator(part.front()))
            path += hostSeparator;
        path += part;
    }
    return path;
}

} // namespace

std::string canonicalPath(std::string_view path, std::string_view root)
{
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::absolute(pathFromUtf8(path), error);
    std::string normal = longPath(lexicallyNormal(error ? std::string(path) : pathToUtf8(absolute)));
    if (const auto below = underRoot(normal, root))
        return joinPath(root, *below);
    return normal;
}

bool isCanonicalUnder(std::string_view path, std::string_view root)
{
    if (root.empty() || path.size() <= root.size() + 1 || !path.starts_with(root) || path[root.size()] != '/')
        return false;
    auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    std::string_view rest = path.substr(root.size() + 1);
    while (true) {
        const std::size_t end = rest.find('/');
        const std::string_view name = rest.substr(0, end);
        if (name.empty() || name == "." || name == ".." || name.back() == '.' || name.back() == ' ')
            return false;
        for (const char c : name)
            if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x80 || std::string_view("\\:*?\"<>|$").find(c) != std::string_view::npos)
                return false;
        // Windows' device names, `CON`, `NUL`, `COM1` and the rest: any name that starts with one
        // of their stems and does not go on with a letter.
        if (name.size() >= 3 && (name.size() == 3 || !(lower(name[3]) >= 'a' && lower(name[3]) <= 'z')))
            for (const std::string_view stem : { "con", "prn", "aux", "nul", "com", "lpt" })
                if (lower(name[0]) == stem[0] && lower(name[1]) == stem[1] && lower(name[2]) == stem[2])
                    return false;
        if (end == std::string_view::npos)
            return true;
        rest.remove_prefix(end + 1);
    }
}

std::string clangResourceDirectory(std::string_view bin)
{
    std::filesystem::path root = pathFromUtf8(bin);
    if (!root.has_filename())
        root = root.parent_path(); // `bin/`
    // Spelled with the host's separators, as clang spells the directory of its own binary.
    const std::u8string native = root.parent_path().make_preferred().u8string();
    const std::string clang = appendPath(std::string(reinterpret_cast<const char*>(native.data()), native.size()), { "lib", "clang" });
    const std::string major = newestVersion(clang, [](const std::string& path) { return isDirectory(joinPath(path, "include")); });
    return major.empty() ? std::string() : appendPath(clang, { major });
}

namespace {

// What `installedMsvc` scans of the Program Files directories programFiles: tools, the directory
// `<year>\<edition>\VC\Tools\MSVC` under one's `Microsoft Visual Studio` with the newest MSVC
// version that has an include directory, and toolsVersion, that version; kit, the `Windows Kits\10`
// directory with the newest SDK version under its Include that has a ucrt directory, and
// kitVersion. Each spelled from programFiles with the host's separator; empty for none.
struct ProgramFilesScan {
    std::string tools;
    std::string toolsVersion;
    std::string kit;
    std::string kitVersion;
};
ProgramFilesScan scanProgramFiles(std::span<const std::string> programFiles)
{
    ProgramFilesScan made;
    std::error_code error;
    for (const std::string& root : programFiles) {
        const std::string studio = appendPath(root, { "Microsoft Visual Studio" });
        for (std::filesystem::directory_iterator year(pathFromUtf8(studio), error), end; !error && year != end; year.increment(error)) {
            std::error_code inner;
            for (std::filesystem::directory_iterator edition(year->path(), inner); !inner && edition != end; edition.increment(inner)) {
                std::string tools = appendPath(studio, { pathToUtf8(year->path().filename()), pathToUtf8(edition->path().filename()), "VC", "Tools", "MSVC" });
                std::string version = newestVersion(tools, [](const std::string& path) { return isDirectory(joinPath(path, "include")); });
                if (!version.empty() && newerVersion(version, made.toolsVersion)) {
                    made.toolsVersion = std::move(version);
                    made.tools = std::move(tools);
                }
            }
        }
        std::string kit = appendPath(root, { "Windows Kits", "10" });
        std::string version = newestVersion(appendPath(kit, { "Include" }), [](const std::string& path) { return isDirectory(joinPath(path, "ucrt")); });
        if (!version.empty() && newerVersion(version, made.kitVersion)) {
            made.kitVersion = std::move(version);
            made.kit = std::move(kit);
        }
    }
    return made;
}

// Whether a and b are one text in letters of either case, as llvm's `equals_insensitive` has it;
// prefix: whether a starts with b so (`starts_with_insensitive`).
bool sameLetters(std::string_view a, std::string_view b, bool prefix = false)
{
    if (prefix ? a.size() < b.size() : a.size() != b.size())
        return false;
    auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    for (std::size_t i = 0; i < b.size(); ++i)
        if (lower(a[i]) != lower(b[i]))
            return false;
    return true;
}

// The last part of path as llvm's `sys::path::filename` names it: `.` after a separator at its end.
std::string_view lastPart(std::string_view path)
{
    if (path.size() > 1 && isSeparator(path.back()))
        return ".";
    std::size_t start = path.size();
    while (start > 0 && !isSeparator(path[start - 1]))
        --start;
    return path.substr(start);
}

// path without its last part (`lastPart`) and the separators before it, as llvm's
// `sys::path::parent_path` makes it: a root (`/`, `C:\`) keeps its separator.
std::string_view parentPart(std::string_view path)
{
    std::size_t end = path.size();
    if (end > 1 && isSeparator(path[end - 1]))
        --end;
    else
        while (end > 0 && !isSeparator(path[end - 1]))
            --end;
    while (end > 1 && isSeparator(path[end - 1]) && path[end - 2] != ':')
        --end;
    return path.substr(0, end);
}

} // namespace

std::vector<std::string> windowsHeaderDirectories(std::optional<std::string_view> include, std::span<const std::string> programFiles)
{
    std::vector<std::string> found;
    if (include) {
        eachListEntry(*include, ';', [&](std::string_view directory) { found.emplace_back(directory); });
        return found;
    }
    const ProgramFilesScan scan = scanProgramFiles(programFiles);
    if (!scan.tools.empty())
        found.push_back(slashes(appendPath(scan.tools, { scan.toolsVersion, "include" })));
    // In the order `vcvars` and the fetched MSVC (`msvcSysroot`) give INCLUDE.
    const std::string kit = scan.kit.empty() ? std::string() : slashes(appendPath(scan.kit, { "Include", scan.kitVersion }));
    for (std::string_view part : { "ucrt", "um", "shared", "winrt" })
        if (std::string path = joinPath(kit, part); !kit.empty() && isDirectory(path))
            found.push_back(std::move(path));
    return found;
}

InstalledMsvc installedMsvc(const MsvcEnvironment& environment)
{
    InstalledMsvc made;
    // clang splits each at `;` on every host (MSVC.cpp, `AddSystemIncludesFromEnv`).
    for (std::string_view variable : { environment.include, environment.externalInclude })
        eachListEntry(variable, ';', [&](std::string_view directory) { made.include.emplace_back(directoryNamed(directory)); });
    if (!environment.vcToolsInstallDir.empty())
        made.tools = environment.vcToolsInstallDir;
    else if (!environment.vcInstallDir.empty())
        made.tools = environment.vcInstallDir;
    else
        eachListEntry(environment.path, pathListSeparator, [&](std::string_view directory) {
            std::error_code error;
            const std::string bin(directory);
            if (!made.tools.empty() || !std::filesystem::exists(pathFromUtf8(appendPath(bin, { "cl.exe" })), error) ||
                !std::filesystem::exists(pathFromUtf8(appendPath(bin, { "link.exe" })), error))
                return;
            // `<VC>\bin`, `<VC>\bin\<arch>`, or the internal layout's `<arch>ret\bin\<arch>`.
            std::string_view test = directory;
            if (!sameLetters(lastPart(test), "bin"))
                test = parentPart(test);
            if (sameLetters(lastPart(test), "bin")) {
                const std::string_view tools = parentPart(test);
                const std::string_view name = lastPart(tools);
                if (sameLetters(name, "VC")) {
                    made.tools = tools;
                } else if (sameLetters(name, "x86ret") || sameLetters(name, "x86chk") || sameLetters(name, "amd64ret") || sameLetters(name, "amd64chk")) {
                    made.tools = tools;
                    made.toolsInclude = "inc";
                }
                return;
            }
            // `<tools>\bin\Host<arch>\<arch>` of a `VC\Tools\MSVC\<version>`: the parts from the
            // end start with these, an empty one with anything.
            std::string_view rest = directory;
            for (std::string_view prefix : { "", "Host", "bin", "", "MSVC", "Tools", "VC" }) {
                if (rest.empty() || !sameLetters(lastPart(rest), prefix, true))
                    return;
                rest = parentPart(rest);
            }
            made.tools = parentPart(parentPart(parentPart(directory)));
        });
    ProgramFilesScan scan = scanProgramFiles(environment.programFiles);
    made.scannedTools = std::move(scan.tools);
    made.scannedVersion = std::move(scan.toolsVersion);
    made.scannedKit = std::move(scan.kit);
    return made;
}

// clang/lib/Driver/ToolChains/MSVC.cpp's `AddClangSystemIncludeArgs` from the DIA SDK on, with the
// paths of llvm/lib/WindowsDriver/MSVCPaths.cpp's `findVCToolChainViaCommandLine`,
// `findVCToolChainViaEnvironment`, `getWindowsSDKDirViaCommandLine` and `getWindowsSDKDir`, and
// installed's scan in place of `findVCToolChainViaSetupConfig` and the registry. clang-cl names a
// directory that is not there only under -v; a named one missing is a problem here, as every
// standard header would then be missing too, and so is none found. Those clang adds on its own
// (atlmfc, the DIA SDK's under `/winsysroot`, cppwinrt) are often not there.
MsvcDirectories msvcHeaderDirectories(const MsvcOptions& options, const InstalledMsvc& installed)
{
    MsvcDirectories made;
    auto real = [&](const std::string& spelled) { return isAbsolutePath(spelled) ? spelled : joinPath(options.directory, spelled); };
    auto add = [&](std::string spelled) {
        if (isDirectory(real(spelled)))
            made.directories.push_back(std::move(spelled));
    };
    auto need = [&](std::string spelled) {
        if (made.problem.empty() && !isDirectory(real(spelled))) {
            made.problem = "MSVC or Windows SDK directory that is not there:";
            made.missing = std::move(spelled);
        }
    };
    auto fail = [&](std::string_view problem) {
        if (made.problem.empty())
            made.problem = problem;
        return made;
    };
    auto any = [](const std::string&) { return true; };
    const std::string root(options.winsysroot);
    if (!root.empty())
        need(root);
    if (options.diaOfSysroot) {
        add(appendPath(root, { "DIA SDK", "include" }));
    } else if (!options.diasdkdir.empty()) {
        need(std::string(options.diasdkdir));
        add(appendPath(std::string(options.diasdkdir), { "include" }));
    }
    if (options.withoutLibraries)
        return made;
    // INCLUDE's and EXTERNAL_INCLUDE's directories, when they name any, are all: also when none is
    // there, as `clang-cl -v` lists none then. An option that names a version keeps them out too.
    if (options.winsysroot.empty() && options.vctoolsdir.empty() && options.vctoolsversion.empty() && options.winsdkdir.empty() && options.winsdkversion.empty() &&
        !installed.include.empty()) {
        const std::size_t before = made.directories.size();
        for (const std::string& directory : installed.include)
            add(directory);
        return made.directories.size() > before ? made : fail("no directory of INCLUDE or EXTERNAL_INCLUDE, which clang-cl reads in place of finding MSVC, is there");
    }
    std::string tools(options.vctoolsdir);
    std::string_view include = "include";
    if (!root.empty()) {
        const std::string under = appendPath(root, { "VC", "Tools", "MSVC" });
        tools = appendPath(under, { options.vctoolsversion.empty() ? newestVersion(real(under), any) : std::string(options.vctoolsversion) });
    } else if (tools.empty() && !installed.tools.empty()) {
        tools = installed.tools;
        include = installed.toolsInclude;
    } else if (tools.empty() && !installed.scannedTools.empty()) {
        // The setup API's instance with `/vctoolsversion` under it, else its default version.
        tools = appendPath(installed.scannedTools, { options.vctoolsversion.empty() ? std::string_view(installed.scannedVersion) : options.vctoolsversion });
        made.toolsScanned = true;
    }
    if (tools.empty())
        return fail("no MSVC found in the command (/winsysroot, /vctoolsdir), INCLUDE or EXTERNAL_INCLUDE (not read with /vctoolsversion, /winsdkdir or /winsdkversion), "
                    "VCToolsInstallDir, VCINSTALLDIR, PATH (cl.exe beside link.exe) or ProgramFiles and ProgramFiles(x86) (Microsoft Visual Studio)");
    need(tools);
    add(appendPath(tools, { include }));
    add(appendPath(tools, { "atlmfc", include }));
    // A version clang cannot read, or of zeros, is as none.
    std::optional<Version> named = versionOf(options.winsdkversion);
    if (named && named->numbers == Version{}.numbers)
        named.reset();
    // A version as clang's `VersionTuple::getAsString` spells it.
    std::string version;
    for (std::size_t i = 0; named && i < named->count; ++i) {
        std::array<char, 16> digits;
        const auto written = std::to_chars(digits.data(), digits.data() + digits.size(), named->numbers[i]);
        version.append(i == 0 ? "" : ".").append(digits.data(), written.ptr);
    }
    std::string kit(options.winsdkdir);
    if (!root.empty()) {
        const std::string kits = appendPath(root, { "Windows Kits" });
        kit = appendPath(kits, { named ? std::string_view(version).substr(0, version.find('.')) : std::string_view(newestVersion(real(kits), any)) });
    }
    std::uint32_t major = 0;
    if (kit.empty()) {
        // The registry's, whose version is 10: `/winsdkversion` as written, else the newest.
        if (installed.scannedKit.empty())
            return fail("no Windows SDK found in the command (/winsysroot, /winsdkdir) or ProgramFiles and ProgramFiles(x86) (Windows Kits/10/Include/<version>)");
        kit = installed.scannedKit;
        made.kitScanned = true;
        version = options.winsdkversion.empty() ? newestVersion(appendPath(kit, { "Include" }), any) : std::string(options.winsdkversion);
        major = 10;
    } else if (named) {
        major = named->numbers[0];
    } else if (!(version = newestVersion(real(appendPath(kit, { "Include" })), any)).empty()) {
        major = 10;
    }
    const std::string sdk = appendPath(kit, { "Include", version });
    need(sdk);
    std::error_code error;
    if (!std::filesystem::exists(pathFromUtf8(real(appendPath(tools, { include, "stdlib.h" }))), error))
        add(appendPath(sdk, { "ucrt" }));
    if (major < 8) {
        add(sdk);
        return made;
    }
    for (std::string_view part : { "shared", "um", "winrt" })
        add(appendPath(sdk, { part }));
    if (const std::optional<Version> read = versionOf(version); major >= 10 && read && read->numbers[2] >= 17134)
        add(appendPath(sdk, { "cppwinrt" }));
    return made;
}

std::vector<std::string> linuxHeaderDirectories(std::string_view root, std::string_view arch, bool c)
{
    const std::string top(root);
    const std::string gccRoot = joinPath(top, "usr/lib/gcc");
    std::string triple;
    std::vector<std::string> triples;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(pathFromUtf8(gccRoot), error), end; !error && entry != end; entry.increment(error))
        triples.push_back(pathToUtf8(entry->path().filename()));
    std::ranges::sort(triples);
    for (const std::string& name : triples)
        if (triple.empty() && name.starts_with(arch) && name.size() > arch.size() && name[arch.size()] == '-' && name.find("linux") != std::string::npos)
            triple = name;
    std::vector<std::string> found;
    auto add = [&](std::string path) {
        if (isDirectory(path))
            found.push_back(std::move(path));
    };
    if (!c) {
        const std::string library = joinPath(top, "usr/include/c++");
        if (const std::string version = newestVersion(library, isDirectory); !version.empty()) {
            const std::string own = joinPath(library, version);
            add(own);
            if (!triple.empty()) {
                add(joinPath(top, "usr/include/" + triple + "/c++/" + version)); // Debian's
                add(joinPath(own, triple));                                      // Fedora's
            }
            add(joinPath(own, "backward"));
        }
    }
    if (!triple.empty()) {
        const std::string compilers = joinPath(gccRoot, triple);
        if (const std::string version = newestVersion(compilers, [](const std::string& path) { return isDirectory(joinPath(path, "include")); }); !version.empty())
            add(joinPath(joinPath(compilers, version), "include"));
    }
    add(joinPath(top, "usr/local/include"));
    if (!triple.empty())
        add(joinPath(top, "usr/include/" + triple));
    add(joinPath(top, "usr/include"));
    return found;
}

namespace {

#ifdef __linux__
// The processor of the machine forge runs on, as a target triple starts with it: the scan of gcc's
// directories is only Linux's.
constexpr std::string_view hostArch = hostTarget.substr(0, hostTarget.find('-'));
#endif

// The Program Files directories of the machine forge runs on, ProgramFiles and ProgramFiles(x86),
// each that is set, as the environment spells them.
std::vector<std::string> programFilesDirectories()
{
    std::vector<std::string> found;
    for (std::string_view variable : { "ProgramFiles", "ProgramFiles(x86)" })
        if (std::string value = environmentValue(variable); !value.empty())
            found.push_back(std::move(value));
    return found;
}

// `installedMsvc` of the machine forge runs on: from the environment it was started with
// (`startingEnvironment`), PATH and ProgramFiles.
InstalledMsvc machineMsvc()
{
    const StartingEnvironment& start = startingEnvironment();
    const std::string path = environmentValue("PATH");
    const std::vector<std::string> programFiles = programFilesDirectories();
    return installedMsvc(MsvcEnvironment{ start.include, start.externalInclude, start.vcToolsInstallDir, start.vcInstallDir, path, programFiles });
}

// What readCommand reads of a command: each option it knows, or each set of options of one meaning.
// The first five are the directories of headers of `searchOrder`'s lists (-iquote, -I, -isystem,
// -idirafter) and of /imsvc, in that order, so an option's list is its number.
enum class CommandOption : std::uint8_t {
    searchQuote,
    searchUser,
    searchSystem,
    searchAfter,
    searchMsvc,
    winsysroot,
    diasdkdir,
    vctoolsdir,
    vctoolsversion,
    winsdkdir,
    winsdkversion,
    withoutLibraries,
    noStandardIncludes,
    noBuiltinIncludes,
    resourceDirectory,
    noStandardCxxIncludes,
    noStandardLibraryIncludes,
    sysroot,
    unhandledSearch,
    define,
    undefine,
    standard,
    target,
    stdlib,
    ansi,
    language,
    clLanguage,
    trigraphs,
    forcedInclude,
    microsoft,
};

// Calls visit(option, value) for each argument of a command that readCommand reads, in the order
// written: value is the option's value (the rest of its argument, or the next argument), or for a
// switch the argument as written. arguments: the command's, its compiler first. cl: the command is
// clang-cl's (`isClStyle`). Every other argument, the source file, -c, -o, /Fo and warnings among
// them, is passed over. The one list of what readCommand reads of a command's arguments:
// `Session::configure` keeps a configuration by what this reports, so an option added here is in
// its key too.
template <typename Visit>
void eachCommandOption(std::span<const std::string> arguments, bool cl, Visit&& visit)
{
    // Each option that names a directory of headers, and its list; /imsvc's directories clang
    // searches after those of -isystem and /external:I wherever the command has them
    // (`clangClFindsMsvcInItsSysroot`).
    static constexpr std::pair<std::string_view, CommandOption> searchOptions[] = {
        { "-iquote", CommandOption::searchQuote },
        { "-I", CommandOption::searchUser },
        { "/I", CommandOption::searchUser },
        { "-isystem", CommandOption::searchSystem },
        { "/imsvc", CommandOption::searchMsvc },
        { "-imsvc", CommandOption::searchMsvc },
        { "/external:I", CommandOption::searchSystem },
        { "-external:I", CommandOption::searchSystem },
        { "-idirafter", CommandOption::searchAfter },
    };
    // clang-cl's options of where MSVC and the Windows SDK are (`msvcHeaderDirectories`).
    static constexpr std::pair<std::string_view, CommandOption> msvcOptions[] = {
        { "winsysroot", CommandOption::winsysroot },
        { "diasdkdir", CommandOption::diasdkdir },
        { "vctoolsdir", CommandOption::vctoolsdir },
        { "vctoolsversion", CommandOption::vctoolsversion },
        { "winsdkdir", CommandOption::winsdkdir },
        { "winsdkversion", CommandOption::winsdkversion },
    };
    // The value of option when arguments[i] is it: the rest of that argument, or the next one.
    // Through clang-cl's `/clang:` the value in the next argument is behind a `/clang:` too
    // (`/clang:-resource-dir /clang:rd`, measured with `clang-cl -v`).
    auto value = [&](std::size_t& i, std::string_view option) -> std::optional<std::string_view> {
        std::string_view argument = arguments[i];
        const bool passed = cl && argument.starts_with("/clang:");
        if (passed)
            argument.remove_prefix(7);
        if (!argument.starts_with(option) || (option.front() == '/' && !cl))
            return std::nullopt;
        if (argument.size() > option.size())
            return argument.substr(option.size());
        if (option.back() == '=' || option.back() == ':' || i + 1 == arguments.size())
            return std::nullopt;
        std::string_view next = arguments[++i];
        if (passed && next.starts_with("/clang:"))
            next.remove_prefix(7);
        return next;
    };
    // The value of clang-cl's option name when arguments[i] is it, after `/` or `-` (never
    // `/clang:`): the rest of that argument, or the next one.
    auto clValue = [&](std::size_t& i, std::string_view name) -> std::optional<std::string_view> {
        const std::string_view argument = arguments[i];
        if (!cl || argument.size() < 2 || (argument[0] != '/' && argument[0] != '-') || !argument.substr(1).starts_with(name))
            return std::nullopt;
        if (argument.size() > name.size() + 1)
            return argument.substr(name.size() + 1);
        if (i + 1 == arguments.size())
            return std::nullopt;
        return std::string_view(arguments[++i]);
    };
    // Whether arguments[i] is the switch name, or clang-cl's `/clang:` with it.
    auto is = [&](std::size_t i, std::string_view name) {
        const std::string_view argument = arguments[i];
        return argument == name || (cl && argument.starts_with("/clang:") && argument.substr(7) == name);
    };
    // The options of clang and gcc that change where headers are searched for and that forge does
    // not follow, each a problem of the unit (`CommandOption::unhandledSearch`): from clang
    // 23.1.1's `Options.td`, its `I_Group` and `clang_i_Group` and the options of gcc
    // installations, those that name a directory or change which are searched; and -m32 and -mx32,
    // which make the target another (`i386-unknown-linux-gnu` for x86_64's, `clang -v`) with a gcc
    // installation of its own. Longer names before the names they start with: -isystem-after is not
    // -isystem.
    static constexpr std::string_view unhandledSwitches[] = { "-I-", "-ibuiltininc", "-nostdsysteminc", "-m32", "-mx32" };
    static constexpr std::string_view unhandledOptions[] = {
        "-cxx-isystem",
        "-iprefix",
        "-iwithprefixbefore",
        "-iwithprefix",
        "-iwithsysroot",
        "-isysroot",
        "-isystem-after",
        "-stdlib++-isystem",
        "-iframeworkwithsysroot",
        "-iframework",
        "-ivfsoverlay",
        "--gcc-toolchain=",
        "--gcc-install-dir=",
        "--gcc-triple=",
        "/external:env:",
    };
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        const std::string_view argument = arguments[i];
        std::optional<std::string_view> found;
        bool known = false;
        for (const std::string_view name : unhandledSwitches)
            if (!known && is(i, name)) {
                visit(CommandOption::unhandledSearch, argument);
                known = true;
            }
        for (const std::string_view name : unhandledOptions)
            if (!known && value(i, name)) {
                visit(CommandOption::unhandledSearch, argument);
                known = true;
            }
        // -F, a directory of macOS frameworks; clang-cl's -Fo and the like are its own.
        if (!known && !cl && value(i, "-F")) {
            visit(CommandOption::unhandledSearch, argument);
            known = true;
        }
        for (const auto& [option, kind] : searchOptions)
            if (!known && (found = value(i, option))) {
                visit(kind, *found);
                known = true;
            }
        for (const auto& [name, kind] : msvcOptions)
            if (!known && (found = clValue(i, name))) {
                visit(kind, *found);
                known = true;
            }
        if (known)
            continue;
        if (cl && (argument == "/X" || argument == "-X"))
            visit(CommandOption::withoutLibraries, argument);
        else if (argument == "-nostdinc" || (cl && argument == "/clang:-nostdinc"))
            visit(CommandOption::noStandardIncludes, argument);
        else if (argument == "-nobuiltininc" || (cl && argument == "/clang:-nobuiltininc"))
            visit(CommandOption::noBuiltinIncludes, argument);
        else if ((found = value(i, "-resource-dir=")) || (found = value(i, "-resource-dir")))
            visit(CommandOption::resourceDirectory, *found);
        else if ((!cl && argument == "-nostdinc++") || (cl && argument == "/clang:-nostdinc++"))
            visit(CommandOption::noStandardCxxIncludes, argument);
        else if ((!cl && argument == "-nostdlibinc") || (cl && argument == "/clang:-nostdlibinc"))
            visit(CommandOption::noStandardLibraryIncludes, argument);
        else if ((found = value(i, "--sysroot=")) || (found = value(i, "--sysroot")))
            visit(CommandOption::sysroot, *found);
        else if ((found = value(i, "-D")) || (found = value(i, "/D")))
            visit(CommandOption::define, *found);
        else if ((found = value(i, "-U")) || (found = value(i, "/U")))
            visit(CommandOption::undefine, *found);
        else if ((found = value(i, "-std=")) || (found = value(i, "--std=")) || (found = value(i, "/std:")) || (cl && (found = value(i, "-std:"))))
            visit(CommandOption::standard, *found);
        else if ((found = value(i, "--target=")) || (found = value(i, "-target")) || (found = value(i, "--target")))
            visit(CommandOption::target, *found);
        else if ((found = value(i, "-stdlib=")) || (found = value(i, "--stdlib=")) || (found = value(i, "--stdlib")))
            visit(CommandOption::stdlib, *found);
        else if (argument == "-ansi")
            visit(CommandOption::ansi, argument);
        else if ((found = value(i, "-x")))
            visit(CommandOption::language, *found);
        else if (cl && (argument == "/TC" || argument == "/TP" || argument == "-TC" || argument == "-TP"))
            visit(CommandOption::clLanguage, argument);
        else if (argument == "-trigraphs" || argument == "-ftrigraphs" || argument == "-fno-trigraphs")
            visit(CommandOption::trigraphs, argument);
        else if ((found = value(i, "-include-pch")) || (found = value(i, "-include")) || (found = value(i, "-imacros")) || (found = value(i, "/FI")))
            visit(CommandOption::forcedInclude, *found);
        else if (argument == "-fms-extensions" || argument == "-fms-compatibility" || argument == "-fno-ms-extensions" || argument == "-fno-ms-compatibility")
            visit(CommandOption::microsoft, argument);
    }
}

// What a command's compiler is, by the name of its file: cl (Microsoft's, whose headers are
// INCLUDE's), clang (any name with `clang` in it: clang++, clang-cl, clang-18), gcc (one with `gcc`
// or `g++` in it: x86_64-linux-gnu-g++-9), or other (cc, c++, `ccache`), known only by the file a
// link leads to. Letters in either case, `.exe` or none.
enum class CompilerKind : std::uint8_t { other,
                                         cl,
                                         clang,
                                         gcc };
CompilerKind compilerKind(std::string_view path)
{
    const std::size_t slash = path.find_last_of("/\\");
    std::string_view name = path.substr(slash == std::string_view::npos ? 0 : slash + 1);
    auto lower = [](char letter) { return static_cast<char>(std::tolower(static_cast<unsigned char>(letter))); };
    auto same = [&](std::string_view a, std::string_view b) { return std::ranges::equal(a, b, {}, lower); };
    auto has = [&](std::string_view part) { return !std::ranges::search(name, part, {}, lower).empty(); };
    if (name.size() >= 4 && same(name.substr(name.size() - 4), ".exe"))
        name.remove_suffix(4);
    if (same(name, "cl"))
        return CompilerKind::cl;
    if (has("clang"))
        return CompilerKind::clang;
    if (has("gcc") || has("g++"))
        return CompilerKind::gcc;
    return CompilerKind::other;
}

// What forge reads of a compiler's own headers, found as the build runs it (`compilerHeaders`).
// kind: of the file found, links followed. resource: for clang, the include directory of its
// resource directory, spelled as `clang -v` lists it. gcc, gccQuote: for gcc, the directories it
// lists for both forms of `#include` and for the quoted form alone, in its order and spelling.
// queried: gcc was run to list them. problem, missing: why it has none, and the file or directory
// named, empty when nothing is wrong.
struct CompilerHeaders {
    CompilerKind kind = CompilerKind::other;
    std::string bin; // the directory of the file found
    std::string resource;
    std::vector<std::string> gcc;
    std::vector<std::string> gccQuote;
    bool queried = false;
    std::string_view problem;
    std::string missing;
};

// The file the program compiler runs, as the build runs it: a path, as written or under directory
// (the command's); a bare name, from the first of PATH's directories that has it, on Windows with
// `.exe` after a name without an extension. file: it, links followed; place: where it is named,
// links followed but the last, which for a link is the link. Both empty when there is none.
struct CompilerFile {
    std::string file;
    std::string place;
};
CompilerFile compilerFile(std::string_view compiler, std::string_view directory)
{
    std::error_code error;
    auto found = [&](const std::string& path) {
        const std::filesystem::path named = std::filesystem::absolute(pathFromUtf8(path), error);
        const std::filesystem::path real = std::filesystem::canonical(named, error);
        if (error || !std::filesystem::is_regular_file(real, error))
            return CompilerFile();
        const std::filesystem::path place = std::filesystem::canonical(named.parent_path(), error) / named.filename();
        return error ? CompilerFile() : CompilerFile{ pathToUtf8(real), pathToUtf8(place) };
    };
    if (compiler.find_first_of("/\\") != std::string_view::npos)
        return found(isAbsolutePath(compiler) ? std::string(compiler) : joinPath(directory, compiler));
#ifdef _WIN32
    const std::string_view suffix = compiler.find('.') == std::string_view::npos ? ".exe" : "";
#else
    const std::string_view suffix;
#endif
    CompilerFile made;
    eachListEntry(environmentValue("PATH"), pathListSeparator, [&](std::string_view directory) {
        if (made.file.empty())
            made = found(joinPath(directory, std::string(compiler).append(suffix)));
    });
    return made;
}

// Asks the gcc at file which directories it searches for a unit of C (c) or C++: runs `<file> -x c
// -E -v -` (`-x c++`) on empty input in its own directory, bin, so that nothing of the repository
// is its working directory, and reads what it writes to stderr between `#include "..." search
// starts here:`, `#include <...> search starts here:` and `End of search list.`, as gcc 13 of
// Ubuntu 24.04 and gcc 15.2.0 of MinGW write them (`gccOnPathSearchesAsItSays`, in CI): a directory
// is a line after one space, and a CR before a line's end is dropped. The first list is the
// directories of the quoted form alone, which gcc searches before the second, of both forms. made
// gets them, or a problem with the file and why: an exit code, a run that did not start, no list.
void askGcc(CompilerHeaders& made, const std::string& file, bool c)
{
    made.queried = true;
    const std::vector<std::string> arguments{ "-x", c ? "c" : "c++", "-E", "-v", "-" };
    const auto ran = runProcess(file, arguments, "", made.bin);
    std::string why;
    if (!ran) {
        why = ran.error();
    } else if (ran->exitCode != 0) {
        why = "exit code ";
        appendNumber(why, static_cast<std::uint64_t>(static_cast<std::uint32_t>(ran->exitCode)));
    } else {
        std::vector<std::string>* list = nullptr;
        bool ended = false;
        eachLine(ran->err, [&](std::string_view line) {
            if (line.ends_with('\r'))
                line.remove_suffix(1);
            if (ended)
                return;
            if (line == "#include \"...\" search starts here:")
                list = &made.gccQuote;
            else if (line == "#include <...> search starts here:")
                list = &made.gcc;
            else if (line == "End of search list.")
                ended = list == &made.gcc;
            else if (list != nullptr && line.size() > 1 && line[0] == ' ')
                list->emplace_back(line.substr(1));
        });
        if (!ended)
            why = "no search list";
    }
    if (why.empty())
        return;
    made.gcc.clear();
    made.gccQuote.clear();
    made.problem = "gcc that did not list its include directories under -E -v:";
    made.missing.assign(file).append(" (").append(why).append(")");
}

// The own headers of the compiler a command runs, for a unit of C (c) or C++ (compiler: its first
// argument as written, directory: the command's, top: the repository's, `canonicalTop`). clang's
// resource directory is `clangResourceDirectory` of the directory of the file found; forge does not
// run clang. A gcc is asked (`askGcc`) when the file and the directory that names it are outside
// top: a compiler inside the repository is code of whatever was cloned, and is a problem, not run.
// A compiler that is not there, or whose kind forge does not know, is a problem; a cl (one a link
// leads to) has no headers of its own, and one named cl is not looked for (`readCommand`).
CompilerHeaders compilerHeaders(std::string_view compiler, std::string_view directory, bool c, std::string_view top)
{
    CompilerHeaders made;
    made.kind = compilerKind(compiler);
    const CompilerFile found = compilerFile(compiler, directory);
    auto fail = [&](std::string_view problem, std::string missing) {
        made.problem = problem;
        made.missing = std::move(missing);
        made.resource.clear();
        return std::move(made);
    };
    if (found.file.empty())
        return fail("compiler that is not on this machine:", std::string(compiler));
    if (made.kind == CompilerKind::other)
        made.kind = compilerKind(found.file);
    const std::filesystem::path bin = pathFromUtf8(found.file).parent_path();
    made.bin = pathToUtf8(bin);
    if (made.kind == CompilerKind::clang) {
        const std::string resource = clangResourceDirectory(pathToUtf8(bin));
        if (resource.empty())
            return fail("clang without its own headers, no lib/clang/<version>/include under:", pathToUtf8(bin.parent_path()));
        made.resource = appendPath(resource, { "include" });
    } else if (made.kind == CompilerKind::gcc) {
        if (top.empty() || isPathUnderRoot(found.place, top))
            return fail("compiler inside the repository is not run:", found.place);
        if (isPathUnderRoot(found.file, top))
            return fail("compiler inside the repository is not run:", found.file);
        askGcc(made, found.file, c);
    } else if (made.kind == CompilerKind::other) {
        return fail("compiler whose own headers forge does not know:", found.file);
    }
    return made;
}

// A version of gcc as clang 23.1.1 reads and orders them (`Generic_GCC::GCCVersion`): the numbers
// of major.minor.patch, -1 for one not written, and the text after the last number read. A text
// that starts with no number is no version (major -1).
struct GccVersion {
    int major = -1;
    int minor = -1;
    int patch = -1;
    std::string_view suffix;
    std::string_view majorText, minorText;
};
GccVersion gccVersion(std::string_view text)
{
    GccVersion made;
    auto number = [](std::string_view digits, int& out) {
        const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), out);
        return !digits.empty() && error == std::errc() && end == digits.data() + digits.size();
    };
    // The number segment starts with, the rest of it the suffix.
    auto last = [&](std::string_view segment, int& out, std::string_view& numberText) {
        const std::size_t end = std::min(segment.find_first_not_of("0123456789"), segment.size());
        if (end == 0 || !number(segment.substr(0, end), out))
            return false;
        numberText = segment.substr(0, end);
        made.suffix = segment.substr(end);
        return true;
    };
    const std::size_t first = text.find('.');
    const std::string_view majorPart = text.substr(0, first);
    const std::string_view rest = first == std::string_view::npos ? std::string_view() : text.substr(first + 1);
    const std::size_t second = rest.find('.');
    const std::string_view minorPart = rest.substr(0, second);
    const std::string_view patchPart = second == std::string_view::npos ? std::string_view() : rest.substr(second + 1);
    if (minorPart.empty())
        return last(majorPart, made.major, made.majorText) ? made : GccVersion();
    if (!number(majorPart, made.major))
        return GccVersion();
    made.majorText = majorPart;
    std::string_view ignored;
    if (patchPart.empty())
        return last(minorPart, made.minor, made.minorText) ? made : GccVersion();
    if (!number(minorPart, made.minor))
        return GccVersion();
    made.minorText = minorPart;
    last(patchPart, made.patch, ignored);
    return made;
}

// Whether gcc a is older than b as clang orders them (`GCCVersion::isOlderThan`): by major, then
// minor, patch and suffix, where one not written (-1, empty) is newer than any written.
bool gccOlder(const GccVersion& a, const GccVersion& b)
{
    if (a.major != b.major)
        return a.major < b.major;
    if (a.minor != b.minor)
        return b.minor == -1 || (a.minor != -1 && a.minor < b.minor);
    if (a.patch != b.patch)
        return b.patch == -1 || (a.patch != -1 && a.patch < b.patch);
    if (a.suffix != b.suffix)
        return b.suffix.empty() || (!a.suffix.empty() && a.suffix < b.suffix);
    return false;
}

// The directories clang 23.1.1 searches for a Linux target (`Linux::AddClangSystemIncludeArgs`,
// `Generic_GCC::addGCCLibStdCxxIncludePaths`), each that exists, spelled as `clang -v` lists them:
// cxx, libstdc++'s of the gcc installation clang picks, searched first for C++; system, those after
// clang's resource directory. problem, missing: what forge does not follow, and where, empty for
// nothing.
struct LinuxClangHeaders {
    std::vector<std::string> cxx;
    std::vector<std::string> system;
    std::string_view problem;
    std::string missing;
};

// path with tail put after it as clang's `concat` (posix `llvm::sys::path::append`) does: tail
// starts with '/', and path's own separator at its end stands for it.
std::string concatPath(std::string_view path, std::string_view tail)
{
    std::string made(path);
    if (!made.empty() && isSeparator(made.back()))
        tail.remove_prefix(1);
    return made.append(tail);
}

// What clang (bin: the directory of the file the command runs) searches for a Linux target triple
// (normalized: arch-vendor-system-environment, `x86_64-unknown-linux-gnu`) with sysroot (empty for
// none), a relative path in it under directory (the command's). The gcc installation is clang's
// (`GCCInstallationDetector::init`): under the prefixes sysroot, sysroot/usr and bin/.. (without a
// sysroot bin/.. and /usr), the first with one; in lib64 and lib, gcc/<triple> and
// gcc-cross/<triple>, for the triple, the triple without its vendor `unknown` and clang's names of
// the processor's (x86_64 and aarch64 only); the newest version (`gccOlder`), from 4.1.1, whose
// directory holds crtbegin.o; on a tie the first found. A Gentoo configuration, a Red Hat toolset
// (/opt/rh) and a 64-bit multilib directory, which clang also reads, are problems.
LinuxClangHeaders linuxClangHeaders(std::string_view bin, std::string_view triple, std::string_view sysroot, std::string_view directory)
{
    LinuxClangHeaders made;
    auto exists = [&](const std::string& spelled) {
        std::error_code error;
        return std::filesystem::exists(pathFromUtf8(isAbsolutePath(spelled) ? spelled : joinPath(directory, spelled)), error);
    };
    auto fail = [&](std::string_view problem, std::string missing) {
        made.problem = problem;
        made.missing = std::move(missing);
        made.cxx.clear();
        made.system.clear();
        return std::move(made);
    };
    const std::size_t dash = triple.find('-');
    const std::string_view arch = triple.substr(0, dash);
    const std::size_t vendorEnd = triple.find('-', dash + 1);
    const std::string_view vendor = triple.substr(dash + 1, vendorEnd - dash - 1);
    const std::string_view systemAndEnvironment = triple.substr(vendorEnd + 1);
    static constexpr std::string_view x86Triples[] = { "x86_64-linux-gnu", "x86_64-unknown-linux-gnu", "x86_64-pc-linux-gnu", "x86_64-redhat-linux6E",
                                                       "x86_64-redhat-linux", "x86_64-suse-linux", "x86_64-manbo-linux-gnu", "x86_64-slackware-linux",
                                                       "x86_64-unknown-linux", "x86_64-amazon-linux" };
    static constexpr std::string_view armTriples[] = { "aarch64-none-linux-gnu", "aarch64-redhat-linux", "aarch64-suse-linux" };
    static constexpr std::string_view x32Triples[] = { "x86_64-linux-gnux32", "x86_64-pc-linux-gnux32" };
    static constexpr std::string_view x86Triples32[] = { "i586-linux-gnu", "i686-linux-gnu", "i686-pc-linux-gnu", "i386-redhat-linux6E",
                                                         "i686-redhat-linux", "i386-redhat-linux", "i586-suse-linux", "i686-montavista-linux" };
    const std::span<const std::string_view> aliases = arch == "aarch64" ? std::span<const std::string_view>(armTriples) : std::span<const std::string_view>(x86Triples);
    std::vector<std::string> candidates{ std::string(triple) };
    if (vendor == "unknown")
        candidates.push_back(std::string(arch).append("-").append(systemAndEnvironment));
    for (const std::string_view alias : aliases)
        candidates.emplace_back(alias);

    const std::string root(sysroot);
    if (exists(concatPath(root, "/etc/env.d/gcc")))
        return fail("clang reads a Gentoo gcc configuration forge does not:", concatPath(root, "/etc/env.d/gcc"));
    if (root.empty() && exists("/opt/rh"))
        return fail("clang looks for gcc in Red Hat's toolsets, which forge does not:", "/opt/rh");
    const std::string up = std::string(bin) + "/.."; // clang's `D.Dir + "/.."`
    std::vector<std::string> prefixes;
    if (!root.empty())
        prefixes = { root, concatPath(root, "/usr"), up };
    else
        prefixes = { up, "/usr" };
    GccVersion chosen;
    std::string install, gccTriple; // of the installation chosen
    for (const std::string& prefix : prefixes) {
        if (!exists(prefix))
            continue;
        for (const std::string_view libraries : { "/lib64", "/lib" }) {
            const std::string library = concatPath(prefix, libraries);
            if (!exists(library))
                continue;
            for (const std::string& candidate : candidates)
                for (const std::string_view kind : { "/gcc/", "/gcc-cross/" }) {
                    const std::string versions = library + std::string(kind) + candidate;
                    std::error_code error;
                    for (std::filesystem::directory_iterator it(pathFromUtf8(isAbsolutePath(versions) ? versions : joinPath(directory, versions)), error), end; !error && it != end; it.increment(error)) {
                        const std::string name = pathToUtf8(it->path().filename());
                        const GccVersion version = gccVersion(name);
                        if (gccOlder(version, GccVersion{ 4, 1, 1, {}, {}, {} }) || (!install.empty() && !gccOlder(chosen, version)))
                            continue;
                        const std::string path = versions + "/" + name;
                        if (exists(path + "/64/crtbegin.o"))
                            return fail("gcc with a 64-bit multilib directory, which forge does not read:", path);
                        if (!exists(path + "/crtbegin.o"))
                            continue;
                        install = path;
                        gccTriple = candidate;
                        // The version's text, kept in install, outlives the name.
                        chosen = gccVersion(std::string_view(install).substr(install.size() - name.size()));
                    }
                }
        }
        // A 32-bit gcc (or x32's) with a 64-bit multilib, which clang scans after the others of the
        // prefix and takes when it is newer (`clang -v`: i686-linux-gnu/10 with 64/crtbegin.o over
        // x86_64-linux-gnu/9, and not an i686-linux-gnu/8).
        if (arch == "x86_64")
            for (const std::string_view libraries : { "/libx32", "/lib", "/lib32" }) {
                const std::string library = concatPath(prefix, libraries);
                if (!exists(library))
                    continue;
                std::vector<std::string> biarch;
                if (vendor == "unknown")
                    biarch.push_back(std::string("i386-").append(systemAndEnvironment));
                for (const std::string_view other : x32Triples)
                    biarch.emplace_back(other);
                for (const std::string_view other : x86Triples32)
                    biarch.emplace_back(other);
                for (const std::string& candidate : biarch)
                    for (const std::string_view kind : { "/gcc/", "/gcc-cross/" }) {
                        const std::string versions = library + std::string(kind) + candidate;
                        std::error_code error;
                        for (std::filesystem::directory_iterator it(pathFromUtf8(isAbsolutePath(versions) ? versions : joinPath(directory, versions)), error), end; !error && it != end;
                             it.increment(error)) {
                            const std::string name = pathToUtf8(it->path().filename());
                            const GccVersion version = gccVersion(name);
                            if (!gccOlder(version, GccVersion{ 4, 1, 1, {}, {}, {} }) && (install.empty() || gccOlder(chosen, version)) &&
                                exists(versions + "/" + name + "/64/crtbegin.o"))
                                return fail("32-bit gcc with a 64-bit multilib directory, which forge does not read:", versions + "/" + name);
                        }
                    }
            }
        if (!install.empty())
            break;
    }
    auto add = [&](std::vector<std::string>& list, std::string spelled) {
        if (exists(spelled))
            list.push_back(std::move(spelled));
    };
    if (!install.empty()) {
        const std::string parent = install + "/../../..";
        const std::string version(std::string_view(install).substr(install.rfind('/') + 1));
        // libstdc++'s directories at include (`addLibStdCXXIncludePaths`): it, then its directory
        // of the triple, Debian's (include's sibling <triple>/c++/<version>) when debian, then
        // backward; none when include is not there.
        auto library = [&](const std::string& include, bool debian) {
            const std::string debianPath = parent + "/../include/" + gccTriple + "/c++/" + version;
            if (!exists(include) || (debian && !exists(debianPath)))
                return false;
            add(made.cxx, include);
            add(made.cxx, debian ? debianPath : include + "/" + gccTriple);
            add(made.cxx, include + "/backward");
            return true;
        };
        const GccVersion parsed = gccVersion(version);
        (void)(library(parent + "/../" + gccTriple + "/include/c++/" + version, false) ||
               library(parent + "/gcc/" + gccTriple + "/" + version + "/include/c++/", false) ||
               library(parent + "/../include/c++/" + version, true) || library(parent + "/../include/c++/" + version, false) ||
               library(install + "/include/g++-v" + version, false) ||
               library(install + "/include/g++-v" + std::string(parsed.majorText) + "." + std::string(parsed.minorText), false) ||
               library(install + "/include/g++-v" + std::string(parsed.majorText), false));
    }
    add(made.system, appendPath(std::string(bin), { "..", "include", triple }));
    add(made.system, concatPath(root, "/usr/local/include"));
    if (!install.empty())
        add(made.system, install + "/../../../../" + gccTriple + "/include");
    add(made.system, concatPath(root, "/usr/include/" + std::string(arch) + "-linux-gnu"));
    add(made.system, concatPath(root, "/include"));
    add(made.system, concatPath(root, "/usr/include"));
    return made;
}

// What the directories of commands are derived from, each derived once: the machine's MSVC
// (`machineMsvc`), each distinct `MsvcOptions` with its `msvcHeaderDirectories`, and each compiler
// (a command's first argument as written, with the command's directory when that is a relative
// path) with its `compilerHeaders` for each language, so a gcc runs once for C and once for C++.
// Deques, since a unit's `CommandOptions` point into them; a lookup of one already derived
// allocates nothing. top: the repository's, `canonicalTop`, inside which no compiler is run.
struct HeaderLookups {
    std::string top;
    std::optional<InstalledMsvc> installed;
    std::deque<std::pair<MsvcOptions, MsvcDirectories>> msvcSets;
    struct Compiler {
        std::string written;
        std::string directory;
        bool c = false;
        CompilerHeaders headers;
    };
    std::deque<Compiler> compilers;
    struct LinuxClang {
        std::string bin, triple, sysroot, directory;
        LinuxClangHeaders headers;
    };
    std::deque<LinuxClang> linuxClangs;

    const MsvcDirectories& msvc(const MsvcOptions& options)
    {
        for (const auto& [known, directories] : msvcSets)
            if (known == options)
                return directories;
        if (!installed)
            installed = machineMsvc();
        return msvcSets.emplace_back(options, msvcHeaderDirectories(options, *installed)).second;
    }

    // c: for a unit of C, or of C++ under -nostdinc++, whose directories gcc lists for C.
    const CompilerHeaders& compiler(std::string_view written, std::string_view directory, bool c)
    {
        if (written.find_first_of("/\\") == std::string_view::npos || isAbsolutePath(written))
            directory = {};
        for (const Compiler& known : compilers)
            if (known.written == written && known.directory == directory && known.c == c)
                return known.headers;
        return compilers.emplace_back(std::string(written), std::string(directory), c, compilerHeaders(written, directory, c, top)).headers;
    }

    const LinuxClangHeaders& linuxClang(std::string_view bin, std::string_view triple, std::string_view sysroot, std::string_view directory)
    {
        if (sysroot.empty() || isAbsolutePath(sysroot))
            directory = {};
        for (const LinuxClang& known : linuxClangs)
            if (known.bin == bin && known.triple == triple && known.sysroot == sysroot && known.directory == directory)
                return known.headers;
        return linuxClangs.emplace_back(std::string(bin), std::string(triple), std::string(sysroot), std::string(directory), linuxClangHeaders(bin, triple, sysroot, directory))
            .headers;
    }
};

// The directories of the platform's installed headers on the machine forge runs on, for a unit of C
// (c) or C++, in the order of the compiler such a unit is read as. On Windows that is clang 23.1.1
// for the host, whose macros it starts with: the include directory of clang's resource directory,
// the pinned LLVM's (`clangResourceDirectory` of `toolchainDirectory`), else a release's beside
// forge.exe (of `forgeExecutable`), then `windowsHeaderDirectories`, as `clang -v` lists INCLUDE's
// directories after its own. On Linux those the gcc (C) or g++ on PATH lists (`compilerHeaders` of
// lookups), whose own include directory holds gcc's copies of clang's headers (cpuid.h,
// x86intrin.h); without one outside the repository, `linuxHeaderDirectories`.
// quote: the directories of the quoted form alone, searched before the others. resource: how many
// of the first directories are clang's resource directory's (`IncludeRoot::resource`). note: what
// was not found and what such a unit then reads, in words, said once a run; empty when nothing was.
// problem, missing: the gcc's that failed when asked, a problem of each such unit (`CompilerHeaders`).
// msvc: on Windows, why no MSVC or Windows SDK was found (`MissingHeaders`); empty when they were.
struct InstalledHeaders {
    std::vector<std::string> directories;
    std::vector<std::string> quote;
    std::size_t resource = 0;
    std::string note;
    std::string msvc;
    std::string_view problem;
    std::string_view missing;
};
InstalledHeaders installedHeaderDirectories(bool c, HeaderLookups& lookups)
{
    InstalledHeaders made;
#ifdef _WIN32
    (void)c;
    (void)lookups;
    // clang's own: the pinned LLVM's, which a build from source fetches and the release's are a
    // copy of, else a release's, beside forge.exe as an LLVM's are beside clang's bin (the parent
    // of the path given).
    const std::string& forge = forgeExecutable();
    const std::string llvm = toolchainDirectory(toolchainCacheRoot());
    std::string resource = llvm.empty() ? std::string() : clangResourceDirectory(llvm);
    if (resource.empty() && !forge.empty())
        resource = clangResourceDirectory(forge);
    if (!resource.empty()) {
        made.directories.push_back(appendPath(resource, { "include" }));
        made.resource = 1;
    }
    const std::string include = environmentValue("INCLUDE");
    std::vector<std::string> found = windowsHeaderDirectories(include.empty() ? std::nullopt : std::optional<std::string_view>(include), programFilesDirectories());
    if (found.empty())
        made.msvc = include.empty() ? "INCLUDE is not set, and no Visual Studio or Windows SDK is under ProgramFiles or ProgramFiles(x86)" : "INCLUDE names no directory";
    if (resource.empty())
        made.note.assign("no clang's own headers beside forge or in the toolchain cache (no lib/clang/<version>/include beside ")
            .append(forge.empty() ? std::string_view("forge.exe, whose path Windows did not give") : std::string_view(forge))
            .append(" or ")
            .append(llvm.empty() ? std::string_view("LOCALAPPDATA's toolchains, LOCALAPPDATA not set") : std::string_view(llvm))
            .append("): units without a compile command read none of them");
    for (std::string& directory : found)
        made.directories.push_back(std::move(directory));
#elif defined(__linux__)
    const std::string_view gcc = c ? "gcc" : "g++";
    if (const CompilerHeaders& own = lookups.compiler(gcc, {}, c); own.queried) {
        made.directories = own.gcc;
        made.quote = own.gccQuote;
        made.problem = own.problem;
        made.missing = own.missing;
        return made;
    }
    made.directories = linuxHeaderDirectories("/", hostArch, c);
    if (made.directories.empty())
        made.note.assign("no installed headers found (no ")
            .append(gcc)
            .append(" on PATH outside the repository, and none of gcc's directories is under /usr): units without a compile command read only the repository's headers");
    else
        made.note.assign("no ").append(gcc).append(" on PATH outside the repository to ask for its include directories: units without a compile command read gcc's directories found under /usr");
#else
    (void)c;
    (void)lookups;
    made.note = "no installed headers found (forge knows where they are only on Windows and Linux): units without a compile command read only the repository's headers";
#endif
    return made;
}

// command: the unit's, or null for a unit read with no options. c: the unit is C. installed: for a
// unit without a command, the platform's headers (`installedHeaderDirectories`), searched after any
// other as the compiler's own; null for one with a command. lookups: a clang-cl command's
// `msvcHeaderDirectories`, which clang-cl searches after those of /imsvc, and the command's
// `compilerHeaders`: clang's resource directory is searched after the directories of -isystem and
// /external:I and before those of /imsvc, gcc's directories after those of -isystem (its quoted
// ones after those of -iquote), and neither with -nostdinc; clang's not with -nobuiltininc, and the
// last -resource-dir names clang's in place of the one beside it (`clang -v` and `clang-cl -v`,
// clang 23.1.1).
CommandOptions readCommand(const CompileCommand* command, bool c, const InstalledHeaders* installed, HeaderLookups& lookups)
{
    std::vector<IncludeRoot> lists[5]; // of `CommandOption::searchQuote` to `searchMsvc`
    MsvcOptions msvcOptions;
    bool noStandard = false; // -nostdinc: no directory but the command's -I, -isystem and the like
    bool noBuiltin = false;  // -nobuiltininc: not clang's resource directory
    std::string_view resourceDirectory; // the value of the last -resource-dir
    bool noStandardCxx = false;         // -nostdinc++: not the C++ library's directories
    bool noStandardLibrary = false;     // -nostdlibinc: no directory but clang's own and the command's
    std::optional<std::string_view> sysroot; // the value of the last --sysroot
    CommandOptions options;
    std::string_view microsoftSwitch;
    std::string_view writtenTarget = hostTarget; // the --target as the command has it
    std::string_view stdlib;                     // the value of its last -stdlib
    const bool cl = options.cl = command != nullptr && isClStyle(*command);
    std::string& defines = options.defines;
    if (command == nullptr)
        options.standard = standardWithoutCommand(c);
    if (command != nullptr)
        eachCommandOption(command->arguments, cl, [&](CommandOption option, std::string_view found) {
            switch (option) {
            case CommandOption::searchQuote:
            case CommandOption::searchUser:
            case CommandOption::searchSystem:
            case CommandOption::searchAfter:
            case CommandOption::searchMsvc:   {
                const std::string_view spelled = directoryNamed(found);
                if (!spelled.empty())
                    lists[static_cast<std::size_t>(option)].push_back(
                        IncludeRoot{ lexicallyNormal(isAbsolutePath(spelled) ? std::string(spelled) : joinPath(command->directory, spelled)), std::string(spelled) });
                break;
            }
            case CommandOption::winsysroot:
                msvcOptions.winsysroot = found;
                msvcOptions.diaOfSysroot = true;
                break;
            case CommandOption::diasdkdir:
                msvcOptions.diasdkdir = found;
                msvcOptions.diaOfSysroot = false;
                break;
            case CommandOption::vctoolsdir:
                msvcOptions.vctoolsdir = found;
                break;
            case CommandOption::vctoolsversion:
                msvcOptions.vctoolsversion = found;
                break;
            case CommandOption::winsdkdir:
                msvcOptions.winsdkdir = found;
                break;
            case CommandOption::winsdkversion:
                msvcOptions.winsdkversion = found;
                break;
            case CommandOption::withoutLibraries:
                msvcOptions.withoutLibraries = true;
                break;
            case CommandOption::noStandardIncludes:
                noStandard = true;
                break;
            case CommandOption::noBuiltinIncludes:
                noBuiltin = true;
                break;
            case CommandOption::resourceDirectory:
                resourceDirectory = found;
                break;
            case CommandOption::noStandardCxxIncludes:
                noStandardCxx = true;
                break;
            case CommandOption::noStandardLibraryIncludes:
                noStandardLibrary = true;
                break;
            case CommandOption::sysroot:
                sysroot = found;
                break;
            case CommandOption::unhandledSearch:
                if (options.unread.empty())
                    options.unread = found;
                break;
            case CommandOption::define: {
                // -DNAME is `#define NAME 1`, -DNAME=VALUE is `#define NAME VALUE`.
                const std::size_t equal = found.find('=');
                defines += "#define ";
                defines += found.substr(0, equal);
                defines += ' ';
                defines += equal == std::string_view::npos ? std::string_view("1") : found.substr(equal + 1);
                defines += '\n';
                break;
            }
            case CommandOption::undefine:
                defines += "#undef ";
                defines += found;
                defines += '\n';
                break;
            case CommandOption::standard:
                // A -std of the other language is not this unit's.
                if ((found.find("++") == std::string_view::npos) == c)
                    options.standard = found;
                break;
            case CommandOption::target:
                writtenTarget = found;
                options.target = knownTarget(found);
                if (options.target.empty()) {
                    options.unknownTarget = found;
                    options.target = hostTarget;
                }
                break;
            case CommandOption::stdlib:
                stdlib = found;
                break;
            case CommandOption::ansi:
                options.standard = c ? "c89" : "c++98";
                break;
            case CommandOption::language:
                // The language of the files after it: `c`, `c++` and the kinds of their headers.
                if (found.starts_with("c++") == c && options.unread.empty())
                    options.unread.assign("-x ").append(found);
                break;
            case CommandOption::clLanguage:
                if ((found.back() == 'C') != c && options.unread.empty())
                    options.unread = found;
                break;
            case CommandOption::trigraphs:
                options.trigraphs = found != "-fno-trigraphs";
                break;
            case CommandOption::forcedInclude:
                if (options.unread.empty())
                    options.unread.assign("forced include ").append(found);
                break;
            case CommandOption::microsoft:
                microsoftSwitch = found;
                break;
            }
        });
    // The last of these switches says whether the unit has Microsoft's extensions, which the
    // predefined macros of its target say otherwise.
    if (!microsoftSwitch.empty() && microsoftSwitch.starts_with("-fms") != (options.target.find("windows") != std::string_view::npos) && options.unread.empty())
        options.unread = microsoftSwitch;
    const std::optional<SourceLibrary> library = libraryOf(c, cl, writtenTarget, stdlib);
    options.library = library.value_or(SourceLibrary::none);
    if (!library && options.unread.empty())
        options.unread.assign("-stdlib=").append(stdlib);
    if (command != nullptr && !noStandard && !command->arguments.empty()) {
        // The compiler is looked for only when its own headers are read from where it is.
        CompilerKind kind = compilerKind(command->arguments.front());
        const bool linuxTarget = !cl && options.unknownTarget.empty() && options.target.ends_with("-linux-gnu");
        const CompilerHeaders* own = nullptr;
        if (kind != CompilerKind::cl && (kind != CompilerKind::clang || (!noBuiltin && resourceDirectory.empty()) || (linuxTarget && !noStandardLibrary))) {
            // gcc's directories of C are those of C++ without libstdc++'s, which -nostdinc++ leaves
            // out (gcc's `add_standard_paths` skips the C++ ones for C and under it).
            own = &lookups.compiler(command->arguments.front(), command->directory, c || noStandardCxx);
            kind = own->kind;
            options.compilerProblem = own->problem;
            options.compilerMissing = own->missing;
        }
        // To the list of -isystem, or of -iquote (quoted).
        auto add = [&](std::string_view spelled, bool quoted = false) {
            lists[quoted ? 0 : 2].push_back(IncludeRoot{ lexicallyNormal(isAbsolutePath(spelled) ? std::string(spelled) : joinPath(command->directory, spelled)), std::string(spelled) });
        };
        // clang for Linux: libstdc++'s directories, its own, then the system's; with -nostdlibinc
        // only its own.
        const LinuxClangHeaders* linuxHeaders = nullptr;
        if (kind == CompilerKind::clang && linuxTarget && !noStandardLibrary && own != nullptr && own->problem.empty()) {
            std::string triple(writtenTarget); // normalized as clang does: an `unknown` vendor written
            if (const std::size_t dash = triple.find('-'); dash != std::string::npos && std::string_view(triple).substr(dash + 1).starts_with("linux"))
                triple.insert(dash, "-unknown");
            linuxHeaders = &lookups.linuxClang(own->bin, triple, sysroot.value_or(std::string_view()), command->directory);
            if (!linuxHeaders->problem.empty()) {
                options.compilerProblem = linuxHeaders->problem;
                options.compilerMissing = linuxHeaders->missing;
            }
            if (!c && stdlib == "libc++") {
                options.compilerProblem = "libc++ for a Linux target, whose headers forge does not look for:";
                options.compilerMissing = "-stdlib=libc++";
            } else if (!c && !noStandardCxx) {
                for (const std::string& directory : linuxHeaders->cxx)
                    add(directory);
            }
        }
        if (kind == CompilerKind::clang && !noBuiltin && !resourceDirectory.empty()) {
            const std::string spelled = appendPath(std::string(resourceDirectory), { "include" });
            add(spelled);
            lists[2].back().resource = true;
            // Named and not there, as `msvcHeaderDirectories` has it: clang only skips it.
            if (!isDirectory(lists[2].back().path)) {
                lists[2].pop_back();
                options.compilerProblem = "-resource-dir without an include directory:";
                options.compilerMissing = resourceDirectory;
            }
        } else if (kind == CompilerKind::clang && !noBuiltin && own != nullptr && !own->resource.empty()) {
            add(own->resource);
            lists[2].back().resource = true;
        }
        if (linuxHeaders != nullptr) {
            for (const std::string& directory : linuxHeaders->system)
                add(directory);
        } else if (kind == CompilerKind::gcc && own != nullptr) {
            for (const std::string& directory : own->gccQuote)
                add(directory, true);
            for (const std::string& directory : own->gcc)
                add(directory);
        }
        // clang with its GNU driver for another target (Windows, macOS, bare metal) searches the
        // directories of that system (MSVC's found by INCLUDE or Visual Studio's installation, an
        // SDK, a MinGW sysroot) that forge does not derive.
        if (kind == CompilerKind::clang && !cl && !linuxTarget && !noStandardLibrary && options.compilerProblem.empty()) {
            options.compilerProblem = "clang for a target whose system headers forge does not look for:";
            options.compilerMissing = writtenTarget;
        }
        // What the compiler takes and forge does not follow for it.
        const std::string_view unfollowed = sysroot && linuxHeaders == nullptr                        ? "--sysroot"
                                            : kind == CompilerKind::gcc && noStandardLibrary          ? "-nostdlibinc"
                                            : kind == CompilerKind::gcc && noBuiltin                  ? "-nobuiltininc"
                                            : kind == CompilerKind::gcc && !resourceDirectory.empty() ? "-resource-dir"
                                                                                                      : std::string_view();
        if (!unfollowed.empty() && options.unread.empty())
            options.unread = unfollowed;
    }
    if (!noStandard) {
        for (IncludeRoot& root : lists[4])
            lists[2].push_back(std::move(root));
        // `-nostdlibinc` through `/clang:` is clang-cl's `/X` (`clang-cl -v` keeps the DIA SDK's).
        if (cl) {
            msvcOptions.directory = command->directory;
            msvcOptions.withoutLibraries = msvcOptions.withoutLibraries || noStandardLibrary;
            const MsvcDirectories& derived = lookups.msvc(msvcOptions);
            for (const std::string& directory : derived.directories)
                lists[2].push_back(IncludeRoot{ lexicallyNormal(isAbsolutePath(directory) ? directory : joinPath(command->directory, directory)), directory });
            options.msvcProblem = derived.problem;
            options.msvcMissing = derived.missing;
            options.msvcToolsScanned = derived.toolsScanned;
            options.msvcKitScanned = derived.kitScanned;
        }
    }
    if (installed != nullptr) {
        for (const std::string& directory : installed->quote)
            lists[0].push_back(IncludeRoot{ lexicallyNormal(directory), directory });
        for (std::size_t i = 0; i < installed->directories.size(); ++i)
            lists[2].push_back(IncludeRoot{ lexicallyNormal(installed->directories[i]), installed->directories[i], i < installed->resource });
        options.compilerProblem = installed->problem;
        options.compilerMissing = installed->missing;
    }
    options.roots = searchOrder(std::span<std::vector<IncludeRoot>, 4>(lists, 4));
    return options;
}

} // namespace

CommandSearch commandSearchList(const CompileCommand& command, bool c, std::string_view top)
{
    HeaderLookups lookups;
    lookups.top = canonicalTop(top);
    CommandOptions options = readCommand(&command, c, nullptr, lookups);
    CommandSearch made;
    for (std::size_t i = options.roots.angled; i < options.roots.all.size(); ++i)
        made.directories.push_back(std::move(options.roots.all[i].spelled));
    for (const auto& [problem, missing] : { std::pair{ options.msvcProblem, options.msvcMissing }, std::pair{ options.compilerProblem, options.compilerMissing } })
        if (made.problem.empty() && !problem.empty())
            made.problem.assign(problem).append(" ").append(missing);
    return made;
}

namespace {

// The dialect of a unit of C (c) or C++ that starts with the lines text, the macros clang
// predefines for it: its standard is what `__STDC_VERSION__` or `__cplusplus` is there, Microsoft's
// extensions are on when `_MSC_EXTENSIONS` is, and `wchar_t` has the bits of `__WCHAR_WIDTH__`.
// standard: the unit's -std as written, empty for none; gcc's extensions are on without one and
// with one named `gnu...`, which no macro says for a Windows target.
SourceMode modeOf(std::string_view text, bool c, std::string_view standard)
{
    SourceMode mode{ .c = c, .gnu = standard.empty() || standard.starts_with("gnu"), .standard = 0 };
    eachLine(text, [&](std::string_view line) {
        const bool define = line.starts_with("#define ");
        if (!define && !line.starts_with("#undef "))
            return;
        const std::string_view rest = line.substr(define ? 8 : 7);
        const std::size_t space = std::min(rest.find(' '), rest.size());
        const std::string_view name = rest.substr(0, space);
        const std::string_view value = rest.substr(std::min(space + 1, rest.size()));
        // The number the macro is, 0 after its #undef.
        auto number = [&] {
            std::uint32_t read = 0;
            std::from_chars(value.data(), value.data() + value.size(), read);
            return read;
        };
        if (name == (c ? "__STDC_VERSION__" : "__cplusplus"))
            mode.standard = number();
        else if (name == "_MSC_EXTENSIONS")
            mode.microsoft = define;
        else if (name == "__WCHAR_WIDTH__")
            mode.wideBits = static_cast<std::uint8_t>(number());
    });
    return mode;
}

// What the scanner could make no token of, in words. spelled: the token's text, one with
// `tokenFault`.
std::string_view faultOf(std::string_view spelled)
{
    if (spelled.starts_with("/*"))
        return "block comment that never closes";
    const std::size_t quote = spelled.find_first_of("\"'");
    if (quote == std::string_view::npos)
        return "what is no token";
    if (spelled[quote] == '\'')
        return spelled.size() == quote + 2 && spelled[quote + 1] == '\'' ? "character literal with nothing in it" : "character literal without its closing quote";
    if (quote == 0 || spelled[quote - 1] != 'R')
        return "string without its closing quote";
    return rawDelimiterEnd(spelled, quote) == std::string_view::npos ? "raw string with a delimiter the language does not take" : "raw string that never closes";
}

// One run of `forge tokens`: the files read, their repository and its compile database.
struct Session {
    SourceNames names;
    SourceFiles files{ names };
    Repository repository;
    Preprocessor preprocessor{ files, names, repository };
    std::vector<DatabaseUnit> units;
    bool cRepositoryKnown = false; // cRepository: whether cAlone was found
    bool cAlone = false;
    std::unordered_map<std::string, std::size_t, TextHash, std::equal_to<>> unitOf; // `normalizedPath` of a unit's file to its index
    std::vector<IncludeRoots> rootLists;                                             // each distinct list of include directories
    // What clang predefines and answers for each kind of unit met, put together once:
    // `appendPredefined` reads all of predefines.txt. standardFound: what it returned.
    struct Predefined {
        bool c = false;
        bool cl = false;
        std::string_view target;
        std::string_view standard;
        SourceLibrary library = SourceLibrary::none;
        std::string text;
        Answers answers;
        bool standardFound = false;
        SourceMode mode;            // the dialect: `modeOf` of the text
        std::vector<bool> keywords; // by name: clang has the word as a keyword of the dialect
        // By a command's defines: the file of the text and those lines, which a unit starts with.
        std::unordered_map<std::string, SourceFile*, TextHash, std::equal_to<>> starts;
    };
    std::deque<Predefined> predefinedSets; // a deque: replay keys a reading by its set's `answers`, which stay where they are
    std::string predefines;             // the lines a unit starts with, while their file is made
    std::vector<std::uint32_t*> marks;  // of the unit being finished: its indices into its tokens
    std::vector<std::uint64_t> markOrder; // finish: each mark's token, then its place in marks
    std::vector<std::uint32_t*> markCopy; // finish: marks before they are put in order
    StringJoins joins;                    // finish: the strings mergeAdjacentStrings joins
    std::string mainPath;                 // SourceSession::preprocess: the unit's path, `canonical`
    std::string unitKey;                  // entryOf: `normalizedPath` of a unit's path
    bool rootCanonical = false;           // `repository.root` is as `canonicalPath` makes it (start)
    std::vector<std::uint32_t> nullCalls; // of the unit being finished, by invocation: the call of NULL it is under
    std::string headerName;               // of an `import` being folded
    // The platform's installed headers (`installedHeaderDirectories`), for C++ and for C, looked
    // for once a session when a unit without a command is first read; their notes of what was not
    // found are said once (`SourceSession::missingHeaders`).
    std::optional<InstalledHeaders> installedSets[2];
    std::vector<std::string> withoutMsvc; // the units read without a command and with no MSVC found
    HeaderLookups lookups;
    // Whether a command's MSVC, its Windows SDK came from the scan of ProgramFiles
    // (`MsvcDirectories`), said once by `forge tokens` (`msvcScanNote`).
    bool msvcToolsScanned = false;
    bool msvcKitScanned = false;

    const InstalledHeaders& installed(bool c)
    {
        std::optional<InstalledHeaders>& set = installedSets[c];
        if (!set)
            set = installedHeaderDirectories(c, lookups);
        return *set;
    }

    // Finds the repository of the working directory, or outside one takes that directory, and reads
    // the compile_commands.json at its top when there is one.
    std::expected<void, std::string> start()
    {
        if (auto position = repositoryPosition()) {
            repository.root = position->root;
            repository.git = true;
        } else {
            // git's message, of as many lines as git wrote, on one: its lines trimmed and joined by
            // a space, as the walk note and a failed walk's error quote it inside a line of their
            // own (`Repository::notListed`).
            for (const std::string_view line : splitLines(position.error()))
                if (const std::string_view part = trim(line); !part.empty())
                    repository.notGit.append(repository.notGit.empty() ? "" : " ").append(part);
            std::error_code error;
            repository.root = longPath(slashes(pathToUtf8(std::filesystem::current_path(error))));
            if (error)
                return std::unexpected("cannot tell the working directory: " + error.message());
        }
        lookups.top = canonicalTop(repository.root);
        files.within(repository.root);
        const std::string database = joinPath(repository.root, "compile_commands.json");
        std::error_code error;
        if (std::filesystem::is_regular_file(pathFromUtf8(database), error)) {
            auto read = readDatabaseUnits(repository.root, database);
            if (!read)
                return std::unexpected(read.error());
            units = std::move(*read);
            for (std::size_t i = 0; i < units.size(); ++i)
                unitOf.emplace(normalizedPath(units[i].absolute), i);
        }
        // `isCanonicalUnder` holds for root, then a name, only when canonicalPath leaves root so.
        const std::string probe = joinPath(repository.root, "a");
        rootCanonical = !repository.root.ends_with('/') && canonicalPath(probe, repository.root) == probe;
        return {};
    }

    // path, as the user gave it, in the form every file of the run has (canonicalPath), written to
    // out. A path already in that form (`isCanonicalUnder`), as `sources` gives each, is copied:
    // made anew for each unit, it allocated 8,519 times in `Ipopt`'s 390 units after the first 20
    // (2026-12-19).
    void canonicalInto(std::string& out, std::string_view path) const
    {
        if (rootCanonical && isCanonicalUnder(path, repository.root))
            out.assign(path);
        else
            out = canonicalPath(path, repository.root);
    }

    std::string canonical(std::string_view path) const
    {
        std::string out;
        canonicalInto(out, path);
        return out;
    }

    // path as it is shown: below the repository's top when it is there.
    std::string_view shown(std::string_view path) const
    {
        if (path.size() > repository.root.size() + 1 && path.starts_with(repository.root) && path[repository.root.size()] == '/')
            return path.substr(repository.root.size() + 1);
        return path;
    }

    // The entry of the file at path (`canonical`) in the database: own when given (the database has
    // several for the file), else the file's first, null for none.
    const DatabaseUnit* entryOf(const std::string& path, const DatabaseUnit* own)
    {
        if (own != nullptr)
            return own;
        unitKey.assign(path);
        normalizePath(unitKey);
        const auto found = unitOf.find(unitKey);
        return found != unitOf.end() ? &units[found->second] : nullptr;
    }

    // What a file is read with: the options of its command, and which of `predefinedSets` and of
    // `rootLists` they give.
    struct Configured {
        std::size_t set = 0;
        std::size_t roots = 0;
        CommandOptions options;
        bool withoutMsvc = false; // no command, and no MSVC found: counted in `withoutMsvc` once read
    };
    // Each configuration configure made, kept for the session by its key (setConfigureKey):
    // readCommand and the searches of the root lists and of the predefined sets ran for each unit,
    // and in `Ipopt`'s 390 units after the first 20 allocated 33,540 times, though none has a
    // command of its own (2026-12-19).
    struct ConfiguredCommand {
        std::string key;
        Configured made;
        std::uint32_t next = none32; // the next whose key has the same hash
    };
    std::deque<ConfiguredCommand> configured; // a deque: configure returns references into it
    KeyTable configuredByHash;                // the hash of a key to the first with it
    std::string configureKey;                 // configure: the key of the command it configures

    // Puts in configureKey all that readCommand reads of command (null for none) for a unit of C
    // (c) or C++: c; whether the command is clang-cl's; its compiler as written and its directory;
    // and each option eachCommandOption reports, with its value, in the order written. Byte for
    // byte: two commands with one key are one to readCommand. The rest it reads is the session's
    // and fixed: `installed(c)`, found once a session for c; `msvc`, derived once for each
    // `MsvcOptions`, which are values of the options and the directory; and `hostTarget`. The
    // compiler, which readCommand reads only for whether it is clang-cl, is there whole for what
    // else may come to be read of it. The arguments it passes over (the source file, -c, -o, /Fo,
    // warnings) are not: with them, each command of `Forge`'s database, which names its own file,
    // was a configuration of its own, and readCommand allocated 3,602 times in 30 units after the
    // first 20 (2026-12-19).
    void setConfigureKey(const CompileCommand* command, bool c)
    {
        std::string& key = configureKey;
        // Each text after its length, so no two sequences of texts make one key.
        auto text = [&](std::string_view part) {
            const auto size = static_cast<std::uint32_t>(part.size());
            key.append(reinterpret_cast<const char*>(&size), sizeof size);
            key += part;
        };
        key.assign(1, c ? 'c' : '+');
        if (command == nullptr)
            return;
        const bool cl = isClStyle(*command);
        key += cl ? 'l' : 'g';
        text(command->arguments.empty() ? std::string_view() : std::string_view(command->arguments.front()));
        text(command->directory);
        eachCommandOption(command->arguments, cl, [&](CommandOption option, std::string_view value) {
            key += static_cast<char>(option);
            text(value);
        });
    }

    // Whether the repository's C and C++ files are C's alone, a `.c` file among them: its `.h`
    // files are then read as C, as every unit that includes one is C (`.h` is both languages';
    // `.hh`, `.hpp`, `.hxx` and `.inl` hold C++). Read as C++, a C header's functions were keyed as
    // C++'s (`one()@h.h` for `one@h.h`), and a C unit's calls of them linked to none. Outside a
    // repository: false. Listed once a session.
    bool cRepository()
    {
        if (!cRepositoryKnown) {
            cRepositoryKnown = true;
            bool anyC = false;
            bool anyCxx = false;
            for (const std::string& file : repository.sources()) {
                anyC = anyC || isCSource(file);
                anyCxx = anyCxx || (!isCSource(file) && !file.ends_with(".h"));
            }
            cAlone = anyC && !anyCxx;
        }
        return cAlone;
    }

    // What the file at path (`canonical`) is read with: the options of its entry in the database,
    // entry (`entryOf`); a file the database does not name gets those of the database's first unit
    // of its language, and without a database none. Made once for each key (ConfiguredCommand).
    const Configured& configure(const std::string& path, const DatabaseUnit* entry)
    {
        const bool c = isCSource(path) || (path.ends_with(".h") && cRepository());
        for (std::size_t i = 0; entry == nullptr && i < units.size(); ++i)
            if (isCSource(units[i].file) == c)
                entry = &units[i];
        const CompileCommand* command = entry != nullptr ? &entry->command : nullptr;
        setConfigureKey(command, c);
        std::uint64_t key = fnv1a64(configureKey);
        if (key == ~std::uint64_t{ 0 }) // KeyTable's empty slot
            key = 0;
        std::uint32_t last = none32;
        for (std::uint32_t at = configuredByHash.find(key); at != none32; at = configured[at].next) {
            if (configured[at].key == configureKey)
                return configured[at].made;
            last = at;
        }
        const auto index = static_cast<std::uint32_t>(configured.size());
        Configured& made = configured.emplace_back(ConfiguredCommand{ configureKey, {}, none32 }).made;
        if (last == none32)
            configuredByHash.add(key, index);
        else
            configured[last].next = index;
        made.withoutMsvc = command == nullptr && !installed(c).msvc.empty();
        CommandOptions& options = made.options = readCommand(command, c, command != nullptr ? nullptr : &installed(c), lookups);
        msvcToolsScanned = msvcToolsScanned || options.msvcToolsScanned;
        msvcKitScanned = msvcKitScanned || options.msvcKitScanned;
        while (made.roots < rootLists.size() && rootLists[made.roots] != options.roots)
            ++made.roots;
        if (made.roots == rootLists.size())
            rootLists.push_back(std::move(options.roots));
        auto set = std::find_if(predefinedSets.begin(), predefinedSets.end(), [&](const Predefined& known) {
            return known.c == c && known.cl == options.cl && known.target == options.target && known.standard == options.standard && known.library == options.library;
        });
        if (set == predefinedSets.end()) {
            predefinedSets.push_back(Predefined{ c, options.cl, options.target, options.standard, options.library, {}, {}, false, {}, {}, {} });
            set = predefinedSets.end() - 1;
            set->standardFound = appendPredefined(set->text, set->answers, names, c ? "c" : "c++", options.target, options.cl ? "cl" : "clang", options.standard);
            set->mode = modeOf(set->text, c, options.standard);
            set->mode.library = options.library;
            for (const auto& [key, answer] : set->answers) {
                if (key >> 32 != files.special.keyword)
                    continue;
                const std::size_t name = static_cast<std::size_t>(key & 0xFFFFFFFFu);
                if (name >= set->keywords.size())
                    set->keywords.resize(name + 1);
                set->keywords[name] = true;
            }
        }
        made.set = static_cast<std::size_t>(set - predefinedSets.begin());
        return made;
    }

    // The file at path (`canonical`) scanned in the dialect of its command, and what that is.
    std::pair<SourceFile*, const Predefined*> open(const std::string& path)
    {
        const Predefined& set = predefinedSets[configure(path, entryOf(path, nullptr)).set];
        return { &files.open(path, set.mode), &set };
    }

    // Gives each word of tokens the kind its unit's dialect has for it, as clang answers
    // `__is_identifier`: the scanner knows the keywords of the newest standard only, and none of
    // clang's own (`__attribute__`, `_Float16`). `NULL`, and in a C before C23 `true` and `false`,
    // are macros of headers forge does not read: they are literals after an `#include` no file was
    // found for (`guesses`), and names before it and after their `#undef`. An `import` or a
    // `module` the scanner made a keyword, by where it stands, stays one.
    // each: called with every token, a word after it has its kind, in the same pass: a pass over a
    // unit's tokens costs as much as reading them did.
    void classify(std::vector<SourceToken>& tokens, const Predefined& set, std::span<const std::pair<std::uint32_t, std::uint32_t>> guesses, auto&& each) const
    {
        // Whether NULL, true and false may each be a header's here.
        bool guessed[3] = {};
        std::size_t next = 0;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            for (; next < guesses.size() && guesses[next].second <= i; ++next)
                guess(guessed, guesses[next].first);
            SourceToken& token = tokens[i];
            if (token.flags & tokenWord) {
                const bool keyword = (token.spelling < set.keywords.size() && set.keywords[token.spelling]) ||
                                     (token.kind == TokenKind::keyword && (token.spelling == files.special.importWord || token.spelling == files.special.moduleWord));
                const bool fromHeader = token.kind == TokenKind::literal && token.literal != LiteralClass::null && guessed[token.literal == LiteralClass::trueValue ? 1 : 2];
                if (token.spelling == files.special.nullWord ? guessed[0] : token.kind == TokenKind::literal && (keyword || fromHeader)) {
                    token.kind = TokenKind::literal;
                } else {
                    token.kind = keyword ? TokenKind::keyword : TokenKind::name;
                    token.literal = LiteralClass::none;
                }
            }
            each(token);
        }
    }

    // Applies one of a unit's `guesses`, the word of an `#undef` or 0 for an `#include` no file was
    // found for, to guessed: whether NULL, true and false may each be a header's.
    void guess(bool (&guessed)[3], std::uint32_t word) const
    {
        if (word == 0)
            guessed[0] = guessed[1] = guessed[2] = true;
        else
            guessed[word == files.special.nullWord ? 0 : names.text(word) == "true" ? 1
                                                                                    : 2] = false;
    }

    // Makes one token of what each call of a macro named NULL came to in unit, one of set: a null
    // whatever the macro's header spells it as (`0`, `((void*)0)`, `__null`), spelled NULL and
    // placed where the call is; not asClang, where the tokens are to be clang's. And from C++20 one
    // header token of the `<`, the `>` and what stands between them on the line after an `import`
    // keyword that starts a line, alone or after `export`, and a header of a string a macro made
    // there: clang reads a header's name there as after `#include`, and the scanner has done so for
    // one written out.
    void fold(SourceUnit& unit, const Predefined& set, bool asClang)
    {
        const SpecialNames& special = files.special;
        nullCalls.assign(unit.invocations.size(), 0);
        bool anyNull = false;
        // A call is numbered after the one it is inside.
        for (std::uint32_t id = 1; id < unit.invocations.size() && !asClang; ++id) {
            nullCalls[id] = unit.invocations[id].macro == special.nullWord ? id : nullCalls[unit.invocations[id].parent];
            anyNull = anyNull || nullCalls[id] != 0;
        }
        const bool imports = !set.mode.c && set.mode.standard >= 202002 && preprocessor.importSeen;
        if (!anyNull && !imports)
            return;
        std::vector<SourceToken>& tokens = unit.tokens;
        auto isWord = [&](const SourceToken& token, std::uint32_t word) { return (token.flags & (tokenWord | tokenInactive)) == tokenWord && token.spelling == word; };
        std::size_t kept = 0;
        std::size_t mark = 0;
        std::uint32_t last = 0; // the call of NULL the token before came from
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            for (; mark < marks.size() && *marks[mark] <= i; ++mark)
                *marks[mark] = static_cast<std::uint32_t>(kept);
            SourceToken token = tokens[i];
            const std::uint32_t call = (token.flags & tokenInactive) ? 0 : nullCalls[token.invocation];
            if (call != 0 && call == last)
                continue;
            last = call;
            if (call != 0) {
                SourceToken null;
                null.spelling = special.nullWord;
                null.file = unit.invocations[call].file;
                null.offset = unit.invocations[call].begin;
                null.invocation = call;
                null.branch = token.branch;
                null.kind = TokenKind::literal;
                null.literal = LiteralClass::null;
                null.origin = TokenOrigin::computed;
                null.flags = static_cast<std::uint8_t>((token.flags & (tokenSpaceBefore | tokenLineStart)) | tokenBody);
                token = null;
            }
            // Most units fold nothing: no token is written before the first fold.
            if (kept != i || call != 0)
                tokens[kept] = token;
            ++kept;
            const bool atStart = (token.flags & tokenLineStart) || (kept > 1 && (tokens[kept - 2].flags & tokenLineStart) && isWord(tokens[kept - 2], special.exportWord));
            // The keyword: the scanner made it one where a name, a header or a `:` follows it on
            // its line, which a written `<...>` there it made a header already.
            if (!imports || !isWord(token, special.importWord) || token.kind != TokenKind::keyword || !atStart || i + 1 == tokens.size() ||
                (tokens[i + 1].flags & tokenLineStart))
                continue;
            if (const SourceToken& next = tokens[i + 1];
                next.literal == LiteralClass::string && next.suffix == 0 && names.text(next.spelling).starts_with('"') && !(next.flags & tokenInactive)) {
                SourceToken header = next;
                header.kind = TokenKind::header;
                header.literal = LiteralClass::none;
                header.origin = TokenOrigin::computed;
                tokens[kept++] = header;
                ++i;
                continue;
            }
            if (!isPunctuator(tokens[i + 1], Punctuator::less))
                continue;
            std::size_t close = i + 2;
            while (close < tokens.size() && !(tokens[close].flags & (tokenLineStart | tokenInactive)) && !isPunctuator(tokens[close], Punctuator::greater))
                ++close;
            if (close == tokens.size() || !isPunctuator(tokens[close], Punctuator::greater) || (tokens[close].flags & (tokenLineStart | tokenInactive)))
                continue;
            // Spelled as the header of an `#include` a macro gives: a space where the body has one.
            headerName.clear();
            for (std::size_t part = i + 1; part <= close; ++part) {
                if (part > i + 1 && (tokens[part].flags & tokenSpaceBefore))
                    headerName += ' ';
                headerName += names.text(tokens[part].spelling);
            }
            SourceToken header = tokens[i + 1];
            header.kind = TokenKind::header;
            header.punctuator = Punctuator::none;
            header.origin = TokenOrigin::computed;
            header.spelling = names.id(headerName);
            tokens[kept++] = header;
            i = close;
        }
        for (; mark < marks.size(); ++mark)
            *marks[mark] = static_cast<std::uint32_t>(kept);
        tokens.resize(kept);
    }

    // Ends the reading of unit, one of set: what `fold` folds, adjacent strings joined, each word
    // given its kind, and what the program holds that is no token or no literal of the language
    // named. asClang: for a comparison with clang's tokens.
    void finish(SourceUnit& unit, const Predefined& set, bool asClang)
    {
        marks.clear();
        for (SourceLineChange& change : unit.lineChanges) {
            marks.push_back(&change.firstToken);
            if (change.endToken != none32)
                marks.push_back(&change.endToken);
        }
        for (auto& guess : unit.guesses)
            marks.push_back(&guess.second);
        for (SourceReading& reading : unit.readings) {
            marks.push_back(&reading.firstToken);
            marks.push_back(&reading.endToken);
        }
        for (SourceInvocation& invocation : unit.invocations) {
            if (invocation.firstToken == invocation.endToken && invocation.endToken == 0)
                continue;
            marks.push_back(&invocation.firstToken);
            marks.push_back(&invocation.endToken);
        }
        // In the order of their tokens, those of one token in the order added: sorted on (token,
        // place in marks), which takes no buffer, where `stable_sort` took one for each unit of
        // more marks than its buffer on the stack holds (368 of `Ipopt`'s 390 units after the first
        // 20, 2026-12-19).
        markOrder.clear();
        for (std::size_t i = 0; i < marks.size(); ++i)
            markOrder.push_back((std::uint64_t{ *marks[i] } << 32) | i);
        std::ranges::sort(markOrder);
        markCopy.assign(marks.begin(), marks.end());
        for (std::size_t i = 0; i < markOrder.size(); ++i)
            marks[i] = markCopy[markOrder[i] & 0xFFFFFFFFu];
        fold(unit, set, asClang);
        mergeAdjacentStrings(unit.tokens, names, unit.pieces, joins, marks);
        const std::uint32_t own = unit.readings[0].file;
        unit.includedTokens = 0;
        classify(unit.tokens, set, unit.guesses, [&](const SourceToken& token) {
            unit.includedTokens += unit.place(token).file != own;
            if (token.flags & tokenInactive)
                return;
            std::string_view what;
            if (token.kind == TokenKind::other)
                what = token.flags & tokenFault ? faultOf(names.text(token.spelling)) : "character that starts no token:";
            else if (token.kind == TokenKind::literal && token.literal == LiteralClass::none)
                what = stringPieces(token, unit.pieces).empty() ? "literal the language does not take:" : "strings joined across two prefixes or two suffixes:";
            if (what.empty())
                return;
            const SourcePlace where = unit.place(token);
            unit.problems.push_back(SourceProblem{ where.file, where.begin, what, token.kind == TokenKind::other && (token.flags & tokenFault) ? 0 : token.spelling });
        });
        // Each kept reading's variant as `SourceReading::variant` has it, with what NULL, true and
        // false were where it starts.
        bool guessed[3] = {};
        std::size_t next = 0;
        for (SourceReading& reading : unit.readings) {
            for (; next < unit.guesses.size() && unit.guesses[next].second <= reading.firstToken; ++next)
                guess(guessed, unit.guesses[next].first);
            reading.variant = preprocessor.publishedVariant(reading.variant, static_cast<std::uint8_t>(guessed[0] | guessed[1] << 1 | guessed[2] << 2));
        }
    }

    // With `SourceReplay::check`: the units read, and those whose reading with replay differed from
    // the one without; the one without.
    std::size_t replayChecked = 0;
    std::size_t replayDiffer = 0;
    SourceUnit withoutReplay;
    double finishSeconds = 0; // in `finish`, with replay on: what a unit's tokens cost after they are read

    // Preprocesses the file at path (`canonical`) into unit, with what `configure` gives for it.
    // asClang: for a comparison with clang's tokens. Returns the file, or why it cannot be read.
    // With `SourceReplay::check` or `checkResource` the unit is read again without replay, and a
    // difference is a problem of the unit.
    std::expected<SourceFile*, std::string> preprocess(const std::string& path, SourceUnit& unit, bool asClang = false, const DatabaseUnit* own = nullptr)
    {
        const auto read = preprocessOnce(path, unit, asClang, own);
        if (!read || !checksReplay(preprocessor.replayMode))
            return read;
        const SourceReplay mode = std::exchange(preprocessor.replayMode, SourceReplay::off);
        const auto again = preprocessOnce(path, withoutReplay, asClang, own);
        preprocessor.replayMode = mode;
        ++replayChecked;
        if (again && withoutReplay.readings.size() == unit.readings.size())
            for (std::size_t i = 0; i < unit.readings.size(); ++i)
                withoutReplay.readings[i].variant = unit.readings[i].variant;
        if (!again || unit != withoutReplay) {
            ++replayDiffer;
            unit.problems.push_back(SourceProblem{ (*read)->id, 0, "reading with replay that differs from the reading without it" });
        }
        return read;
    }

    std::expected<SourceFile*, std::string> preprocessOnce(const std::string& path, SourceUnit& unit, bool asClang, const DatabaseUnit* own)
    {
        const DatabaseUnit* entry = entryOf(path, own);
        const Configured& with = configure(path, entry);
        Predefined& set = predefinedSets[with.set];
        SourceFile& main = files.open(path, set.mode);
        if (!main.error.empty())
            return std::unexpected(main.error);
        if (with.withoutMsvc)
            withoutMsvc.push_back(path);
        const std::string_view mainName = entry != nullptr ? std::string_view(entry->command.file) : shown(path);
        auto start = set.starts.find(with.options.defines);
        if (start == set.starts.end()) {
            predefines.assign(set.text).append(with.options.defines);
            start = set.starts.emplace(with.options.defines, &files.predefined(predefines, set.mode)).first;
        }
        preprocessor.run(main, *start->second, set.answers, rootLists[with.roots], static_cast<std::uint32_t>(with.roots), mainName, directoryOf(path), with.options.trigraphs,
                         unit);
        if (!with.options.unread.empty())
            unit.problems.push_back(SourceProblem{ main.id, 0, "option of the compile command that forge does not read:", names.id(with.options.unread) });
        if (!with.options.msvcProblem.empty())
            unit.problems.push_back(SourceProblem{ main.id, 0, with.options.msvcProblem, names.id(with.options.msvcMissing) });
        if (!with.options.compilerProblem.empty())
            unit.problems.push_back(SourceProblem{ main.id, 0, with.options.compilerProblem, names.id(with.options.compilerMissing) });
        if (!with.options.unknownTarget.empty())
            unit.problems.push_back(SourceProblem{ main.id, 0, "no predefined macros for the target", names.id(with.options.unknownTarget) });
        else if (!set.standardFound && !with.options.standard.empty())
            unit.problems.push_back(SourceProblem{ main.id, 0, "no predefined macros for the standard", names.id(with.options.standard) });
        unit.mode = set.mode;
        const auto finishing = std::chrono::steady_clock::now();
        finish(unit, set, asClang);
        if (preprocessor.replayMode != SourceReplay::off)
            finishSeconds += secondsSince(finishing);
        return &main;
    }
};

// The lines of text: its line ends, and one more for a last line without one.
std::size_t lineCount(std::string_view text)
{
    return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) + (!text.empty() && text.back() != '\n');
}

// What a run read, summed over its units. includedTokens: the tokens that came from included files.
// unresolved, ambiguous: how often each header was not found. undefined: how often a condition
// asked for each macro that was not defined. queries, unanswered, assumed: how often each compiler
// query was called in a condition, each call had no answer, and each header was taken as there.
struct Totals {
    std::size_t files = 0;
    std::size_t unreadable = 0;
    std::size_t lines = 0;
    std::size_t tokens = 0;
    std::size_t macrosDefined = 0;
    std::size_t expansions = 0;
    std::size_t includesResolved = 0;
    std::size_t includesSkipped = 0;
    std::size_t includedTokens = 0;
    std::size_t includesUnresolved = 0;
    std::size_t conditions = 0;
    std::size_t truncated = 0;
    std::size_t problems = 0;
    std::unordered_map<std::uint32_t, std::size_t> unresolved;
    std::unordered_map<std::uint32_t, std::size_t> ambiguous;
    std::unordered_map<std::uint32_t, std::size_t> undefined;
    std::unordered_map<std::uint32_t, std::size_t> queries;
    std::unordered_map<std::uint32_t, std::size_t> unanswered;
    std::unordered_map<std::uint32_t, std::size_t> assumed;
    std::size_t definedFromExpansion = 0;

    void add(const SourceUnit& unit, const SourceFile& main)
    {
        ++files;
        lines += lineCount(main.text);
        tokens += unit.tokens.size();
        macrosDefined += unit.macrosDefined;
        expansions += unit.expansions;
        includesResolved += unit.includesResolved;
        includesSkipped += unit.includesSkipped;
        includedTokens += unit.includedTokens;
        includesUnresolved += unit.unresolved.size();
        conditions += unit.conditions;
        truncated += !unit.truncated.empty();
        problems += unit.problems.size();
        for (std::uint32_t header : unit.unresolved)
            ++unresolved[header];
        for (std::uint32_t header : unit.ambiguous)
            ++ambiguous[header];
        for (const SourceUndefinedTest& test : unit.undefinedTests)
            ++undefined[test.name];
        for (std::uint32_t query : unit.queries)
            ++queries[query];
        for (std::uint32_t call : unit.unanswered)
            ++unanswered[call];
        for (std::uint32_t header : unit.assumedHeaders)
            ++assumed[header];
        definedFromExpansion += unit.definedFromExpansion;
    }
};

// counts as (spelling, count), the most frequent first and equal counts by spelling. keep: which
// names count.
template <class Keep>
std::vector<std::pair<std::string_view, std::size_t>> ranked(const std::unordered_map<std::uint32_t, std::size_t>& counts, const SourceNames& names, const Keep& keep)
{
    std::vector<std::pair<std::string_view, std::size_t>> list;
    for (const auto& [name, count] : counts)
        if (keep(name))
            list.emplace_back(names.text(name), count);
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
    return list;
}

std::size_t sum(std::span<const std::pair<std::string_view, std::size_t>> list)
{
    std::size_t total = 0;
    for (const auto& entry : list)
        total += entry.second;
    return total;
}

// Appends value with three decimals.
void appendSeconds(std::string& text, double value)
{
    char digits[32];
    text.append(digits, std::to_chars(digits, digits + sizeof digits, value, std::chars_format::fixed, 3).ptr);
}

// The `#line` of unit that its token numbered index, a token of file, was read under; null when
// none was.
const SourceLineChange* lineChangeOf(const SourceUnit& unit, std::size_t index, std::uint32_t file)
{
    // The last one met before the token, or one further back when that one is of a file included
    // from the token's and ended before it.
    auto change = std::upper_bound(unit.lineChanges.begin(), unit.lineChanges.end(), index, [](std::size_t at, const SourceLineChange& entry) { return at < entry.firstToken; });
    while (change != unit.lineChanges.begin())
        if ((--change)->file == file && index < change->endToken)
            return &*change;
    return nullptr;
}

// The summary of a run with macros expanded: text rows on out, or with json the members of the open
// object of document. top: how many names each list shows.
void summarize(Session& session, const Totals& totals, std::size_t top, JsonWriter* document, std::string& text)
{
    const auto all = [](std::uint32_t) { return true; };
    const auto unresolved = ranked(totals.unresolved, session.names, all);
    // A macro some file of the run defines was only not defined yet, or not in this unit.
    const auto undefined = ranked(totals.undefined, session.names, [&](std::uint32_t name) { return !session.files.definesSomewhere(name); });
    const auto queries = ranked(totals.queries, session.names, all);
    const auto unanswered = ranked(totals.unanswered, session.names, all);
    const auto assumed = ranked(totals.assumed, session.names, all);
    if (document != nullptr) {
        auto list = [&](std::string_view key, std::string_view member, std::span<const std::pair<std::string_view, std::size_t>> entries) {
            document->key(key).beginArray();
            for (std::size_t i = 0; i < entries.size() && i < top; ++i)
                document->beginObject().key(member).string(entries[i].first).key("count").integer(entries[i].second).endObject();
            document->endArray();
        };
        document->key("macrosDefined").integer(totals.macrosDefined).key("macroExpansions").integer(totals.expansions);
        document->key("includesResolved").integer(totals.includesResolved).key("includesSkipped").integer(totals.includesSkipped);
        document->key("includedTokens").integer(totals.includedTokens).key("includesUnresolved").integer(totals.includesUnresolved);
        list("unresolved", "header", unresolved);
        document->key("conditions").integer(totals.conditions).key("undefinedInConditions").integer(sum(undefined));
        list("undefined", "macro", undefined);
        document->key("queriesAsked").integer(sum(queries));
        list("queries", "macro", queries);
        document->key("queriesUnanswered").integer(sum(unanswered));
        list("unanswered", "query", unanswered);
        document->key("headersAssumed").integer(sum(assumed));
        list("assumed", "header", assumed);
        document->key("definedFromExpansion").integer(totals.definedFromExpansion);
        document->key("truncated").integer(totals.truncated).key("problems").integer(totals.problems);
        return;
    }
    auto row = [&](std::string_view label, std::size_t value) {
        text += label;
        appendNumber(text, value);
    };
    auto list = [&](std::span<const std::pair<std::string_view, std::size_t>> entries) {
        for (std::size_t i = 0; i < entries.size() && i < top; ++i) {
            text += i == 0 ? ": " : ", ";
            text += entries[i].first;
            row(" ", entries[i].second);
        }
        text += '\n';
    };
    row("macros defined ", totals.macrosDefined);
    row("\nmacro expansions ", totals.expansions);
    row("\nincludes resolved ", totals.includesResolved);
    row(": ", totals.includesResolved - totals.includesSkipped);
    row(" read in place, ", totals.includesSkipped);
    row(" skipped by a guard or #pragma once\ntokens from included files ", totals.includedTokens);
    row("\nincludes unresolved ", totals.includesUnresolved);
    list(unresolved);
    row("conditions ", totals.conditions);
    row("\nundefined macros in conditions ", sum(undefined));
    list(undefined);
    row("compiler queries ", sum(queries));
    list(queries);
    row("compiler queries without an answer ", sum(unanswered));
    list(unanswered);
    row("headers taken as present ", sum(assumed));
    list(assumed);
    row("defined from a macro's expansion ", totals.definedFromExpansion);
    text += '\n';
    row("truncated ", totals.truncated);
    row("\nproblems ", totals.problems);
    text += '\n';
}

// Says on err what was wrong with unit, read from the file shown as file: the limit that stopped
// it, then its problems while budget, which they use up, lasts.
void report(Session& session, const SourceUnit& unit, std::string_view file, std::size_t& budget, Sink err)
{
    std::string text;
    if (!unit.truncated.empty()) {
        text += "forge tokens: ";
        text += file;
        text += ": read in part: ";
        text += unit.truncated;
        text += '\n';
    }
    for (std::size_t i = 0; i < unit.problems.size() && budget > 0; ++i, --budget) {
        const SourceProblem& problem = unit.problems[i];
        SourceFile& where = session.files.at(problem.file);
        text += "forge tokens: ";
        text += session.shown(where.path);
        text += ':';
        appendNumber(text, static_cast<std::uint64_t>(lineAndColumn(where.lines(), problem.offset).first));
        text += ": ";
        text += problem.what;
        if (problem.name != 0) {
            text += ' ';
            text += session.names.text(problem.name);
        }
        if (problem.otherFile != none32) {
            SourceFile& other = session.files.at(problem.otherFile);
            text += " than the one at ";
            text += session.shown(other.path);
            text += ':';
            appendNumber(text, static_cast<std::uint64_t>(lineAndColumn(other.lines(), problem.otherOffset).first));
        }
        text += '\n';
    }
    if (!text.empty())
        say(err, text);
}

// Says on err each header several files of the repository could be, and why the repository could
// not be listed if it could not. Returns whether the run is good.
bool reportRepository(Session& session, const Totals& totals, Sink err)
{
    std::string text;
    for (const auto& [header, count] : ranked(totals.ambiguous, session.names, [](std::uint32_t) { return true; })) {
        text += "forge tokens: #include ";
        text += header;
        text += ": several files of the repository end with that name (";
        appendNumber(text, count);
        text += count == 1 ? " include)\n" : " includes)\n";
    }
    if (!session.repository.error.empty())
        text += "forge tokens: " + session.repository.error + "\n";
    if (!text.empty())
        say(err, text);
    return session.repository.error.empty();
}

// Says on the error stream, so that the output is the same with replay and without, what replay did
// in the run: the inclusions it replayed and read, the variants it kept and their bytes, the
// seconds spent matching keys and copying; with `SourceReplay::check` the units read both ways and
// how many differ.
void reportReplay(const Session& session, Sink err)
{
    const Preprocessor& preprocessor = session.preprocessor;
    if (preprocessor.replayMode == SourceReplay::off)
        return;
    const auto& counts = preprocessor.replayCounts;
    std::string text = "forge tokens: replay: ";
    appendNumber(text, counts.replayed);
    text += " inclusions replayed, ";
    appendNumber(text, counts.read);
    text += " read (";
    appendNumber(text, counts.kept);
    text += " kept as variants, ";
    appendNumber(text, counts.notKept);
    text += " not); ";
    appendNumber(text, preprocessor.replayBytes() >> 20);
    text += " MiB kept; seconds: match ";
    appendSeconds(text, counts.verifySeconds);
    text += ", copy ";
    appendSeconds(text, counts.copySeconds);
    text += ", finish ";
    appendSeconds(text, session.finishSeconds);
    text += "\n";
    if (checksReplay(preprocessor.replayMode)) {
        text += "forge tokens: replay checked ";
        appendNumber(text, session.replayChecked);
        text += " units: ";
        appendNumber(text, session.replayDiffer);
        text += " differ\n";
    }
    say(err, text);
}

// `forge tokens --all`: scans, and with expanded preprocesses, every C and C++ file of the
// repository and prints what that came to and how long it took.
int tokensOfAll(Session& session, bool expanded, bool json, std::size_t top, Sink out, Sink err)
{
    const auto start = std::chrono::steady_clock::now();
    Totals totals;
    SourceUnit unit;
    std::size_t budget = top;
    for (const std::string& path : session.repository.sources()) {
        const SourceFile& file = *session.open(path).first;
        // With expanded the reading itself says whether the file could be read.
        const std::expected<SourceFile*, std::string> read = expanded ? session.preprocess(path, unit) : std::expected<SourceFile*, std::string>(nullptr);
        if (const std::string_view error = read ? std::string_view(file.error) : std::string_view(read.error()); !error.empty()) {
            ++totals.unreadable;
            say(err, "forge tokens: " + std::string(error) + "\n");
        } else if (expanded) {
            totals.add(unit, file);
            report(session, unit, session.shown(path), budget, err);
        } else {
            ++totals.files;
            totals.lines += lineCount(file.text);
            totals.tokens += file.tokens.size();
        }
    }
    const double seconds = secondsSince(start);
    const double list = session.repository.listSeconds;
    const double read = session.files.readSeconds;
    const double scan = session.files.scanSeconds;

    std::string text;
    JsonWriter document;
    if (json) {
        document.beginObject().key("files").integer(totals.files).key("unreadable").integer(totals.unreadable).key("lines").integer(totals.lines);
        document.key("tokens").integer(totals.tokens).key("expanded").boolean(expanded);
        if (expanded)
            summarize(session, totals, top, &document, text);
        document.key("seconds").number(seconds, 3).key("listSeconds").number(list, 3).key("readSeconds").number(read, 3).key("scanSeconds").number(scan, 3);
        if (expanded)
            document.key("expandSeconds").number(seconds - list - read - scan, 3);
        document.endObject();
        text = document.text() + "\n";
    } else {
        auto row = [&](std::string_view label, std::size_t value) {
            text += label;
            appendNumber(text, value);
        };
        row("files ", totals.files);
        row(" (", totals.unreadable);
        row(" unreadable)\nlines ", totals.lines);
        row("\ntokens ", totals.tokens);
        text += '\n';
        if (expanded)
            summarize(session, totals, top, nullptr, text);
        auto time = [&](std::string_view label, double value) {
            text += label;
            appendSeconds(text, value);
        };
        time("seconds ", seconds);
        time(" (list ", list);
        time(", read ", read);
        time(", scan ", scan);
        if (expanded)
            time(", expand ", seconds - list - read - scan);
        text += ")\n";
    }
    say(out, text);
    if (!reportRepository(session, totals, err) || totals.unreadable != 0)
        return 2;
    if (totals.truncated == 0 && totals.problems == 0)
        return 0;
    // The counts are of what was read: a unit cut at a limit or with a problem makes that less than
    // the repository, and the run says by how much.
    std::string count = "forge tokens: ";
    appendNumber(count, totals.truncated);
    count += totals.truncated == 1 ? " file read in part, " : " files read in part, ";
    appendNumber(count, totals.problems);
    count += totals.problems == 1 ? " problem\n" : " problems\n";
    say(err, count);
    return 1;
}

// Appends token's spelling with a line end and a tab written as `\n` and `\t`, so a row is a line.
void appendSpelling(std::string& row, std::string_view spelling)
{
    for (char c : spelling) {
        if (c == '\n')
            row += "\\n";
        else if (c == '\t')
            row += "\\t";
        else
            row += c;
    }
}

// Adds the members of token that say what it is to the open object of document.
void describe(JsonWriter& document, const SourceToken& token, const SourceNames& names)
{
    document.key("kind").string(kindName(token.kind)).key("spelling").string(names.text(token.spelling));
    if (const std::string_view literal = className(token.literal); !literal.empty())
        document.key("class").string(literal);
    if (const auto value = printedValue(token))
        document.key("value").integer(*value);
    if (token.suffix != 0)
        document.key("suffix").string(names.text(token.suffix));
    if (token.kind == TokenKind::punctuator)
        document.key("punctuator").string(punctuatorSpellings[static_cast<std::size_t>(token.punctuator)]);
}

// `forge tokens <file>`: the tokens of the file as its text has them, in the dialect of its
// command: no directive is obeyed, so every header counts as not read.
int tokensAsWritten(Session& session, const std::string& given, std::optional<LineRange> range, bool json, Sink out, Sink err)
{
    const auto [opened, set] = session.open(session.canonical(given));
    SourceFile& file = *opened;
    if (!file.error.empty()) {
        say(err, "forge tokens: " + file.error + "\n");
        return 2;
    }
    const SourceNames& names = session.names;
    std::vector<SourceToken> pieces;
    StringJoins joins;
    mergeAdjacentStrings(file.tokens, session.names, pieces, joins);
    // No include is followed: the words of headers are literals from the start.
    const std::pair<std::uint32_t, std::uint32_t> unread[] = { { 0, 0 } };
    session.classify(file.tokens, *set, unread, [](const SourceToken&) {});

    std::string rows;
    JsonWriter document;
    if (json)
        document.beginObject().key("file").string(slashes(given)).key("tokens").beginArray();
    for (const SourceToken& token : file.tokens) {
        const auto [line, column] = lineAndColumn(file.lines(), token.offset);
        if (range && (line < range->first || line > range->last))
            continue;
        if (json) {
            document.beginObject().key("line").integer(line).key("column").integer(column);
            describe(document, token, names);
            const std::span<const SourceToken> joined = stringPieces(token, pieces);
            if (!joined.empty())
                document.key("pieces").beginArray();
            for (const SourceToken& piece : joined) {
                const auto [pieceLine, pieceColumn] = lineAndColumn(file.lines(), piece.offset);
                document.beginObject().key("line").integer(pieceLine).key("column").integer(pieceColumn).key("spelling").string(names.text(piece.spelling)).endObject();
            }
            if (!joined.empty())
                document.endArray();
            document.endObject();
            continue;
        }
        appendNumber(rows, static_cast<std::uint64_t>(line));
        rows += ':';
        appendNumber(rows, static_cast<std::uint64_t>(column));
        rows += "  ";
        rows += kindName(token.kind);
        rows += "  ";
        appendClass(rows, token, names);
        rows += "  ";
        appendSpelling(rows, names.text(token.spelling));
        rows += '\n';
    }
    if (json) {
        document.endArray().endObject();
        rows = document.text() + "\n";
    }
    say(out, rows);
    return 0;
}

// `forge tokens <file> --expanded`: the file preprocessed, each token with the macro call and the
// conditional branch it comes from.
int tokensExpanded(Session& session, const std::string& given, std::optional<LineRange> range, bool json, std::size_t top, Sink out, Sink err)
{
    const std::string path = session.canonical(given);
    SourceUnit unit;
    // The preprocessing alone is timed, apart from printing the rows: a row per token is most of a
    // run's time on a large unit, and a comparison with a compiler's preprocessor needs the work
    // without it.
    const auto started = std::chrono::steady_clock::now();
    const auto opened = session.preprocess(path, unit);
    const double preprocessSeconds = secondsSince(started);
    if (!opened) {
        say(err, "forge tokens: " + opened.error() + "\n");
        return 2;
    }
    const SourceFile& main = **opened;
    const SourceNames& names = session.names;
    auto place = [&](std::uint32_t file, std::uint32_t offset) {
        SourceFile& where = session.files.at(file);
        return lineAndColumn(where.lines(), offset);
    };

    std::string rows;
    JsonWriter document;
    if (json)
        document.beginObject().key("file").string(session.shown(path)).key("tokens").beginArray();
    auto shownFile = [&](std::uint32_t file) { return session.shown(session.files.at(file).path); };
    for (const SourceToken& token : unit.tokens) {
        // A row is where its token stands in the program's text.
        const SourcePlace where = unit.place(token);
        const auto [line, column] = place(where.file, where.begin);
        if (range && (where.file != main.id || line < range->first || line > range->last))
            continue;
        if (json) {
            document.beginObject();
            if (where.file != main.id)
                document.key("file").string(shownFile(where.file));
            document.key("line").integer(line).key("column").integer(column);
            describe(document, token, names);
            if (token.invocation != 0)
                document.key("invocation").integer(token.invocation - 1).key("argument").boolean(!(token.flags & tokenBody));
            // A macro's token: how it was made when no text holds it, and its spelling location.
            if (token.flags & tokenBody) {
                constexpr std::string_view origins[] = { "written", "pasted", "stringified", "computed" };
                const auto [spelledLine, spelledColumn] = place(token.file, token.offset);
                if (token.origin != TokenOrigin::written)
                    document.key("origin").string(origins[static_cast<std::size_t>(token.origin)]);
                document.key("spelledFile").string(shownFile(token.file)).key("spelledLine").integer(spelledLine).key("spelledColumn").integer(spelledColumn);
            }
            if (token.branch != 0)
                document.key("branch").integer(token.branch - 1);
            // Each string a joined one was made of, where it is written and the call it comes from.
            const std::span<const SourceToken> joined = stringPieces(token, unit.pieces);
            if (!joined.empty())
                document.key("pieces").beginArray();
            for (const SourceToken& piece : joined) {
                const SourcePlace pieceAt = unit.place(piece);
                const auto [pieceLine, pieceColumn] = place(pieceAt.file, pieceAt.begin);
                document.beginObject();
                if (pieceAt.file != main.id)
                    document.key("file").string(shownFile(pieceAt.file));
                document.key("line").integer(pieceLine).key("column").integer(pieceColumn).key("spelling").string(names.text(piece.spelling));
                if (piece.invocation != 0)
                    document.key("invocation").integer(piece.invocation - 1).key("argument").boolean(!(piece.flags & tokenBody));
                document.endObject();
            }
            if (!joined.empty())
                document.endArray();
            if (const SourceLineChange* change = lineChangeOf(unit, static_cast<std::size_t>(&token - unit.tokens.data()), where.file)) {
                document.key("presumedLine").integer(static_cast<std::int64_t>(line) + change->delta);
                if (change->name != 0)
                    document.key("presumedFile").string(names.text(change->name));
            }
            document.endObject();
            continue;
        }
        if (where.file != main.id) {
            rows += shownFile(where.file);
            rows += ':';
        }
        appendNumber(rows, static_cast<std::uint64_t>(line));
        rows += ':';
        appendNumber(rows, static_cast<std::uint64_t>(column));
        rows += "  ";
        rows += kindName(token.kind);
        rows += "  ";
        appendClass(rows, token, names);
        // The innermost call the token went through, in parentheses when the token is the user's
        // text, an argument, and not a macro's; then each call that one is inside.
        rows += token.invocation == 0 ? "  -" : "  ";
        for (std::uint32_t id = token.invocation; id != 0; id = unit.invocations[id].parent) {
            const bool argument = id == token.invocation && !(token.flags & tokenBody);
            rows += id != token.invocation ? "<" : argument ? "("
                                                            : "";
            rows += names.text(unit.invocations[id].macro);
            rows += argument ? ")" : "";
        }
        // The line of the branch's directive, after `!` when the branch is not part of the program.
        rows += token.branch == 0 ? "  -" : unit.branches[token.branch].active ? "  "
                                                                               : "  !";
        if (token.branch != 0)
            appendNumber(rows, static_cast<std::uint64_t>(place(unit.branches[token.branch].file, unit.branches[token.branch].begin).first));
        rows += "  ";
        appendSpelling(rows, names.text(token.spelling));
        rows += '\n';
    }
    Totals totals;
    totals.add(unit, main);
    if (json) {
        document.endArray().key("invocations").beginArray();
        // A place as its members of the open object: the file, then the line and column under the
        // names given.
        auto stretch = [&](std::string_view fileKey, std::uint32_t file, std::string_view lineKey, std::string_view columnKey, std::uint32_t offset) {
            const auto [line, column] = place(file, offset);
            if (!fileKey.empty())
                document.key(fileKey).string(shownFile(file));
            document.key(lineKey).integer(line).key(columnKey).integer(column);
        };
        for (std::uint32_t id = 1; id < unit.invocations.size(); ++id) {
            const SourceInvocation& invocation = unit.invocations[id];
            document.beginObject().key("macro").string(names.text(invocation.macro));
            stretch("file", invocation.file, "line", "column", invocation.begin);
            stretch(invocation.endFile != invocation.file ? "endFile" : "", invocation.endFile, "endLine", "endColumn", invocation.end);
            if (invocation.parent != 0)
                document.key("parent").integer(invocation.parent - 1);
            if (invocation.written != id)
                document.key("written").integer(invocation.written - 1);
            if (invocation.outer != id)
                document.key("outer").integer(invocation.outer - 1);
            if (invocation.copyOf != 0)
                document.key("copyOf").integer(invocation.copyOf - 1);
            if (invocation.definitionFile != none32)
                stretch("definitionFile", invocation.definitionFile, "definitionLine", "definitionColumn", invocation.definition);
            if (invocation.inDirective)
                document.key("inDirective").boolean(true);
            else if (invocation.parent == 0)
                document.key("firstToken").integer(invocation.firstToken).key("endToken").integer(invocation.endToken);
            if (invocation.argumentCount != 0 && invocation.copyOf == 0) {
                document.key("arguments").beginArray();
                for (const SourceArgument& argument : std::span<const SourceArgument>(unit.arguments).subspan(invocation.firstArgument, invocation.argumentCount)) {
                    document.beginObject();
                    stretch(argument.file != invocation.file ? "file" : "", argument.file, "line", "column", argument.begin);
                    stretch(argument.endFile != argument.file ? "endFile" : "", argument.endFile, "endLine", "endColumn", argument.end);
                    document.key("uses").integer(argument.uses).endObject();
                }
                document.endArray();
            }
            document.endObject();
        }
        document.endArray().key("branches").beginArray();
        for (std::size_t id = 1; id < unit.branches.size(); ++id) {
            const SourceBranch& branch = unit.branches[id];
            // The directive's text: to the end of its line, past any spliced line end.
            const std::string_view text = session.files.at(branch.file).text;
            std::size_t end = text.find('\n', branch.begin);
            while (end != std::string_view::npos && end > 0 && text[end - 1] == '\\')
                end = text.find('\n', end + 1);
            document.beginObject();
            stretch("file", branch.file, "line", "column", branch.begin);
            document.key("arm").integer(branch.arm).key("group").integer(branch.group - 1);
            document.key("active").boolean(branch.active).key("condition").string(text.substr(branch.begin, std::min(end, text.size()) - branch.begin));
            if (branch.parent != 0)
                document.key("parent").integer(branch.parent - 1);
            document.endObject();
        }
        document.endArray().key("readings").beginArray();
        for (const SourceReading& reading : unit.readings) {
            document.beginObject().key("file").string(shownFile(reading.file)).key("firstToken").integer(reading.firstToken).key("endToken").integer(reading.endToken);
            if (reading.parent != none32)
                document.key("parent").integer(reading.parent).key("line").integer(place(unit.readings[reading.parent].file, reading.at).first);
            document.endObject();
        }
        document.endArray();
        summarize(session, totals, top, &document, rows);
        document.endObject();
        rows = document.text() + "\n";
    }
    say(out, rows);
    // What was not read is said, so that rows without it are not taken for the whole program.
    std::string status = "forge tokens: ";
    auto count = [&](std::size_t value, std::string_view what) {
        appendNumber(status, value);
        status += what;
    };
    count(unit.tokens.size(), " tokens, ");
    count(unit.expansions, " macro expansions, ");
    count(unit.includesResolved - unit.includesSkipped, " includes read, ");
    count(unit.unresolved.size(), " not found, ");
    count(sum(ranked(totals.undefined, names, [&](std::uint32_t name) { return !session.files.definesSomewhere(name); })),
          " undefined macros in conditions, ");
    // The answers forge gave without knowing them.
    count(unit.assumedHeaders.size(), " headers taken as present, ");
    count(unit.unanswered.size(), " compiler queries without an answer\n");
    std::string timing = "forge tokens: preprocessed in ";
    appendNumber(timing, static_cast<std::size_t>(preprocessSeconds * 1000));
    timing += " ms, of which reading files ";
    appendNumber(timing, static_cast<std::size_t>(session.files.readSeconds * 1000));
    timing += " ms\n";
    say(err, timing + status);
    std::size_t budget = top;
    report(session, unit, session.shown(path), budget, err);
    if (!reportRepository(session, totals, err))
        return 2;
    return unit.problems.empty() && unit.truncated.empty() ? 0 : 1;
}

// What comparing units with clang came to. systemMacros, conditions: the differences of those two
// causes by their macro. headerNames: the differences that are the name of a header forge chose.
// helped: the units with clang's tokens whose clang read a file forge made or chose for it, which
// are not counted equal.
struct Reference {
    PinnedClangs clangs;
    std::size_t units = 0;
    std::size_t equal = 0;
    std::size_t helped = 0;
    std::size_t failed = 0;
    std::size_t differences = 0;
    std::size_t other = 0;
    std::size_t headerNames = 0;
    std::unordered_map<std::uint32_t, std::size_t> systemMacros;
    std::unordered_map<std::uint32_t, std::size_t> conditions;
};

// Moves each run of unmatched elements as late as it goes: a run that stands before an element
// equal to its first can as well start one later, and a diff is free in that. The latest place puts
// a run of whole statements after the `;` before them, not before it. ids: the sequence.
// unmatched: its flags from `unmatchedElements`.
void slideLate(const std::vector<int>& ids, std::vector<bool>& unmatched)
{
    for (std::size_t begin = 0; begin < ids.size(); ++begin) {
        if (!unmatched[begin])
            continue;
        std::size_t end = begin;
        for (;; ++begin) {
            while (end < ids.size() && unmatched[end])
                ++end;
            if (end == ids.size() || ids[begin] != ids[end])
                break;
            unmatched[begin] = false;
            unmatched[end] = true;
        }
        begin = end;
    }
}

// What a preprocessing token is to a lexer, in the classes clang's token kinds fall in: the two
// sides of a comparison agree on a token when they have its spelling and this.
enum class Lexed : std::uint8_t {
    name,
    keyword,
    number,
    character,
    string,
    punctuator,
    header,
    other
};

// The class of a token kind as the pinned clang's `-dump-tokens` names it (`identifier`,
// `numeric_constant`, `l_paren`, `while`): a kind that is none of the others is a keyword.
Lexed lexedOfClang(std::string_view kind)
{
    constexpr std::string_view punctuators[] = { "l_square", "r_square", "l_paren", "r_paren", "l_brace", "r_brace", "period", "ellipsis", "amp", "ampamp",
                                                 "ampequal", "star", "starequal", "plus", "plusplus", "plusequal", "minus", "arrow", "minusminus", "minusequal",
                                                 "tilde", "exclaim", "exclaimequal", "slash", "slashequal", "percent", "percentequal", "less", "lessless", "lessequal",
                                                 "lesslessequal", "spaceship", "greater", "greatergreater", "greaterequal", "greatergreaterequal", "caret", "caretequal", "pipe", "pipepipe",
                                                 "pipeequal", "question", "colon", "semi", "equal", "equalequal", "comma", "hash", "hashhash", "hashat",
                                                 "periodstar", "arrowstar", "coloncolon", "at", "lesslessless", "greatergreatergreater", "caretcaret" };
    if (kind == "identifier" || kind == "raw_identifier")
        return Lexed::name;
    if (kind == "numeric_constant")
        return Lexed::number;
    if (kind.ends_with("char_constant"))
        return Lexed::character;
    if (kind.ends_with("string_literal"))
        return Lexed::string;
    if (kind == "header_name")
        return Lexed::header;
    if (kind == "unknown")
        return Lexed::other;
    return std::find(std::begin(punctuators), std::end(punctuators), kind) != std::end(punctuators) ? Lexed::punctuator : Lexed::keyword;
}

// The same class of one of forge's tokens. text: its spelling. `true`, `false` and `nullptr` are
// keywords to clang; a literal of class none is told by its first quote, and is a number without.
Lexed lexedOf(const SourceToken& token, std::string_view text)
{
    switch (token.kind) {
    case TokenKind::name:       return Lexed::name;
    case TokenKind::keyword:    return Lexed::keyword;
    case TokenKind::punctuator: return Lexed::punctuator;
    case TokenKind::header:     return Lexed::header;
    case TokenKind::literal:    break;
    default:                    return Lexed::other;
    }
    switch (token.literal) {
    case LiteralClass::string:     return Lexed::string;
    case LiteralClass::nul:
    case LiteralClass::character:  return Lexed::character;
    case LiteralClass::null:
    case LiteralClass::trueValue:
    case LiteralClass::falseValue: return Lexed::keyword;
    case LiteralClass::none:       break;
    default:                       return Lexed::number;
    }
    const std::size_t quote = text.find_first_of("\"'");
    if (quote == std::string_view::npos || isDecimalDigit(text[0]) || text[0] == '.')
        return Lexed::number;
    return text[quote] == '"' ? Lexed::string : Lexed::character;
}

// One token of clang's dump. kind: what clang calls it, as an id of SourceNames. line, column: its
// place in the text clang read, counted from 1.
struct ClangToken {
    std::uint32_t spelling = 0;
    std::uint32_t kind = 0;
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    Lexed lexed = Lexed::other;
};

// Reads what the pinned clang's `-dump-tokens` wrote to dump, one line a token:
// `<kind> '<spelling>' ... Loc=<<file>:<line>:<column>> ...`, the spelling with a backslash before
// a backslash and a double quote, `\t`, `\n`, and three octal digits for any other byte that does
// not print. A carriage return before a line end is left out: the two are one line end (translation
// phase 1), which clang's spelling of a raw string keeps as written. A line that is no such record
// is a diagnostic of clang's and is passed over; the record of the end of the file is left out.
// names: takes the spellings and the kinds. Returns the tokens, or the record whose place cannot be
// read.
std::expected<std::vector<ClangToken>, std::string> readTokenDump(std::string_view dump, SourceNames& names)
{
    constexpr std::size_t none = std::string_view::npos;
    std::vector<ClangToken> tokens;
    std::string spelling;
    for (std::size_t at = 0; at < dump.size();) {
        const std::size_t end = std::min(dump.find('\n', at), dump.size());
        std::string_view row = dump.substr(at, end - at);
        at = end + 1;
        if (row.ends_with('\r'))
            row.remove_suffix(1);
        const std::size_t kindEnd = static_cast<std::size_t>(std::find_if_not(row.begin(), row.end(), isIdentifierByte) - row.begin());
        const std::size_t open = row.find_first_not_of(' ', kindEnd);
        const std::size_t place = row.rfind(" Loc=<");
        if (kindEnd == 0 || open == none || open == kindEnd || row[open] != '\'' || place == none || place <= open)
            continue;
        const std::size_t close = row.rfind('\'', place);
        const std::string_view kind = row.substr(0, kindEnd);
        if (close <= open || kind == "eof")
            continue;
        const std::string_view written = row.substr(open + 1, close - open - 1);
        spelling.clear();
        for (std::size_t i = 0; i < written.size(); ++i) {
            if (written[i] != '\\' || i + 1 == written.size()) {
                spelling += written[i];
                continue;
            }
            const char next = written[++i];
            unsigned byte = 0;
            if (next >= '0' && next <= '7' && i + 2 < written.size() && std::from_chars(written.data() + i, written.data() + i + 3, byte, 8).ec == std::errc()) {
                spelling += static_cast<char>(byte);
                i += 2;
            } else if (next == 'n') {
                if (spelling.ends_with('\r'))
                    spelling.pop_back();
                spelling += '\n';
            } else if (next == 't') {
                spelling += '\t';
            } else {
                spelling += next;
            }
        }
        const std::string_view where = row.substr(place + 6, row.find('>', place) - place - 6);
        const std::size_t columnAt = where.rfind(':');
        const std::size_t lineAt = columnAt == none || columnAt == 0 ? none : where.rfind(':', columnAt - 1);
        ClangToken token;
        const auto number = [&](std::size_t from, std::size_t to, std::uint32_t& value) {
            const std::string_view digits = where.substr(from, to - from);
            const auto read = std::from_chars(digits.data(), digits.data() + digits.size(), value);
            return !digits.empty() && read.ec == std::errc() && read.ptr == digits.data() + digits.size() && value != 0;
        };
        if (lineAt == none || !number(lineAt + 1, columnAt, token.line) || !number(columnAt + 1, where.size(), token.column))
            return std::unexpected("clang's token dump has a place forge cannot read: " + std::string(row));
        token.spelling = names.id(spelling);
        token.kind = names.id(kind);
        token.lexed = lexedOfClang(kind);
        tokens.push_back(token);
    }
    return tokens;
}

// The first line of what clang said that names an error, from the word on; a line of its token dump
// is none. ran: the run, which did not exit with 0.
std::string firstError(const ProcessResult& ran)
{
    const std::string_view said = ran.err;
    for (std::size_t at = 0; at < said.size();) {
        const std::size_t end = std::min(said.find_first_of("\r\n", at), said.size());
        const std::string_view row = said.substr(at, end - at);
        at = end + 1;
        if (row.find(" Loc=<") != std::string_view::npos)
            continue;
        const std::size_t fatal = row.find("fatal error:");
        if (const std::size_t error = fatal != std::string_view::npos ? fatal : row.find("error:"); error != std::string_view::npos)
            return std::string(row.substr(error));
    }
    std::string exit = "exit code ";
    appendNumber(exit, static_cast<std::uint64_t>(ran.exitCode));
    return exit;
}

// Compares forge's reading of the unit of the file at path (`Session::canonical`) with the pinned
// clang's. entry: the unit's entry in the database, whose arguments clang gets; null without a
// database, when it gets none. label: what the unit's row starts with. clang preprocesses the unit
// (`-E -dD`), and the lines its output has for the files of the repository are read back by clang
// itself (`-dump-tokens`), which gives each token's spelling and kind as clang's lexer has them;
// forge's scanner reads the output only to find its lines: a line marker, a `#define`, an `#undef`
// and a `#pragma` are told from the program's text by their tokens, so one inside a raw string is
// none. Those tokens are set against forge's expanded tokens in the same files, a joined string
// piece by piece. Each difference gets a cause: a macro that clang's output shows defined outside
// the repository (a system header's, or clang's own) and not undefined since, where the difference
// stands; a condition that asked forge for a macro it does not have and that clang's output shows
// defined where the condition stands; the name of a header clang read from a directory forge chose
// for it, which the two spell differently; or none, which is forge's to explain. Appends the unit's
// row and its first top differences to text and adds to reference. Returns why the unit could not
// be compared.
std::expected<void, std::string> compareWithClang(Session& session, Reference& reference, const std::string& path, const DatabaseUnit* entry, std::string_view label, std::size_t top,
                                                  std::string& text)
{
    constexpr std::size_t none = std::string_view::npos;
    auto failed = [&](std::string_view why) { return std::unexpected(std::string(label).append(": ").append(why)); };
    if (entry == nullptr && !session.units.empty())
        return failed("compile_commands.json has no entry for it");
    SourceUnit unit;
    const auto opened = session.preprocess(path, unit, true, entry);
    if (!opened)
        return std::unexpected(opened.error());
    SourceFile& main = **opened;
    SourceNames& names = session.names;

    const std::string_view shown = session.shown(path);
    const CompileCommand plain{ session.repository.root, std::string(shown), { main.mode.c ? "clang" : "clang++", "-std=" + std::string(standardWithoutCommand(main.mode.c)), std::string(shown) } };
    const CompileCommand& command = entry != nullptr ? entry->command : plain;
    const auto clang = reference.clangs.find(command);
    if (!clang)
        return std::unexpected(clang.error());
    const std::string directory = session.canonical(command.directory);
    // Each of the two clang runs, once its jobs are clang's own; path is forge's own file in it.
    auto runChecked = [&](std::vector<std::string>& arguments, std::string_view path) -> std::expected<ProcessResult, std::string> {
        if (auto jobs = checkClangJobs(*clang, arguments, command, UnitOutput::none, std::array<std::string_view, 1>{ path }); !jobs)
            return failed(jobs.error());
        return runProcess(*clang, arguments, "", directory);
    };
    auto stripped = stripCompileOutputArgs(command);
    if (!stripped)
        return failed(stripped.error());
    std::vector<std::string> arguments = std::move(stripped->arguments);
    // -dD keeps each #define and #undef where it stands, which says what clang had defined at any
    // place and from which file.
    arguments.push_back(stripped->clStyle ? "/E" : "-E");
    arguments.push_back(stripped->clStyle ? "/clang:-dD" : "-dD");
    // The clock's macros are given clang as forge has them, by name, so that the two sides do not
    // differ by the hour.
    for (std::string_view fixed : { "__DATE__=\"??? ?? ????\"", "__TIME__=\"??:??:??\"", "__TIMESTAMP__=\"??? ??? ?? ??:??:?? ????\"" })
        arguments.push_back(std::string(stripped->clStyle ? "/D" : "-D").append(fixed));
    arguments.push_back(stripped->clStyle ? "/clang:-Wno-builtin-macro-redefined" : "-Wno-builtin-macro-redefined");
    // Searched after the command's own directories and the system's: clang reads a file from one of
    // these only when it has none of its own.
    auto searchLast = [&](std::string_view directory) {
        std::string argument = stripped->clStyle ? "/clang:-idirafter" : "-idirafter";
        arguments.push_back(argument += directory);
    };
    // A header forge found as the one file ending with its name: clang gets the directory that name
    // is below, since its command names none (there is no database, or a build generates it). The
    // directory is spelled with a `/.` at its end, which clang's line markers repeat: a header
    // clang found through it is known by that. A directory the command names is clang's already,
    // and clang drops a -I directory that a later system directory repeats (measured, clang 23.1.1:
    // with `-Ideep -idirafter <root>/deep/.` the marker is of the second), which would move it
    // behind the system's.
    const IncludeRoots& roots = session.rootLists[session.configure(path, session.entryOf(path, entry)).roots];
    std::vector<std::string> chosen;
    for (const auto& [header, file] : unit.included) {
        const std::string_view spelled = names.text(header);
        const std::string_view target = session.files.at(file).path;
        if (spelled.size() < 3 || target.size() <= spelled.size() - 2 || !target.ends_with(spelled.substr(1, spelled.size() - 2)))
            continue;
        std::string below(target.substr(0, target.size() - (spelled.size() - 2) - 1));
        if (std::any_of(roots.all.begin(), roots.all.end(), [&](const IncludeRoot& root) { return normalizedPath(root.path) == normalizedPath(below); }))
            continue;
        below += "/.";
        if (std::find(chosen.begin(), chosen.end(), below) == chosen.end()) {
            searchLast(below);
            chosen.push_back(std::move(below));
        }
    }
    // An empty file for each header forge did not find, in a directory of this unit alone: a header
    // neither side has (a library that is not installed) is then nothing to both, and clang reads
    // on. Another unit's stubs would answer this one's `__has_include`.
    auto made = createTempDirectory("forge-tokens");
    if (!made)
        return std::unexpected(made.error());
    const TempDirectory scratch = std::move(*made);
    const std::string stubs = slashes(pathToUtf8(scratch.path / "stubs"));
    for (const std::uint32_t header : unit.unresolved) {
        const std::string_view spelled = names.text(header);
        if (spelled.size() < 3 || spelled.find("..") != none || isAbsolutePath(spelled.substr(1)))
            continue;
        const std::filesystem::path stub = scratch.path / "stubs" / pathFromUtf8(spelled.substr(1, spelled.size() - 2));
        std::error_code error;
        std::filesystem::create_directories(stub.parent_path(), error);
        if (const auto saved = writeFileAtomically(pathToUtf8(stub), ""); !saved)
            return std::unexpected(saved.error());
    }
    if (!unit.unresolved.empty())
        searchLast(stubs);
    arguments.insert(arguments.end(), stripped->tail.begin(), stripped->tail.end());
    const auto ran = runChecked(arguments, stubs);
    if (!ran)
        return std::unexpected(ran.error());
    // A unit clang names an error in has no reading to compare with, whatever it printed.
    if (ran->exitCode != 0)
        return failed("clang: " + firstError(*ran));

    // clang's output is the unit's lines under markers `# <line> "<file>"`. Each file named is one
    // of the repository's, whose lines are compared; or outside it or clang's own `<built-in>`,
    // whose macros forge does not have; or `<command line>`, whose macros it has.
    struct Marked {
        std::uint32_t key = 0; // `normalizedPath` of its path, as an id of SourceNames
        std::string shown;
        bool compared = false;
        bool outside = false;
        bool chosen = false; // clang found it in a directory forge chose
    };
    // A stretch of the output under one marker: its first line is `line` of the file, and it is the
    // output's lines [physical, end), counted from 1.
    struct Segment {
        std::uint32_t line = 0;
        std::uint32_t physical = 0;
        std::uint32_t end = 0;
    };
    // A #define or an #undef of a macro, at its offset in the output.
    struct Event {
        std::uint32_t offset = 0;
        bool defined = false;
        bool outside = false;
    };
    // A line of the text clang reads back: its file and line, the offset in the output it was at,
    // and whether a `;` was put before it.
    struct Written {
        const Marked* file = nullptr;
        std::uint32_t line = 0;
        std::uint32_t offset = 0;
        bool guarded = false;
    };
    const std::string_view output = ran->out;
    const SourceLines outputLines(output);
    auto lineStart = [&](std::uint32_t physical) { return physical <= outputLines.count() ? outputLines.start(physical) : static_cast<std::uint32_t>(output.size()); };
    std::vector<SourceToken> lexed;
    lexSource(output, 0, main.mode, names, lexed);
    std::unordered_map<std::uint32_t, Marked> marked; // by the spelling of the marker's string
    std::unordered_map<std::uint32_t, std::vector<Segment>> segments;
    std::unordered_map<std::uint32_t, std::vector<Event>> events;
    std::unordered_set<std::uint32_t> stubsRead;
    std::unordered_set<std::uint32_t> chosenRead;
    // Each stub clang read, by the header's name. One that clang did not read still answers its
    // `__has_include` where forge found nothing, and so may have chosen clang's branch: it helped
    // all the same.
    for (const std::uint32_t header : unit.unresolved)
        if (const std::string_view spelled = names.text(header); spelled.starts_with('"') && std::ranges::find(unit.absentHeaders, header) != unit.absentHeaders.end())
            stubsRead.insert(names.id(spelled.substr(1, spelled.size() - 2)));
    std::string own;
    std::vector<Written> written;
    const Marked* current = nullptr;
    std::vector<Segment>* open = nullptr;
    std::uint32_t presumed = 0;         // this line of the current file is
    std::uint32_t presumedPhysical = 0; // this line of the output
    std::string spelled;
    auto isNumber = [&](const SourceToken& token) {
        const std::string_view digits = names.text(token.spelling);
        return std::all_of(digits.begin(), digits.end(), isDecimalDigit);
    };
    for (std::size_t i = 0; i < lexed.size();) {
        std::size_t next = i + 1;
        while (next < lexed.size() && !(lexed[next].flags & tokenLineStart))
            ++next;
        const SourceToken& first = lexed[i];
        const std::uint32_t physical = outputLines.line(first.offset);
        // clang writes its own lines from the first column, with nothing between the # and the
        // word; a # of the program that is first on its line has a space after it.
        const bool hash = first.punctuator == Punctuator::hash && output[first.offset] == '#' && (first.offset == 0 || output[first.offset - 1] == '\n');
        const std::size_t count = next - i;
        if (hash && count >= 3 && isNumber(lexed[i + 1]) && names.text(lexed[i + 2].spelling).starts_with('"') &&
            std::all_of(lexed.begin() + static_cast<std::ptrdiff_t>(i) + 3, lexed.begin() + static_cast<std::ptrdiff_t>(next), isNumber)) {
            auto known = marked.find(lexed[i + 2].spelling);
            if (known == marked.end()) {
                // A path is written as a string literal, each backslash doubled.
                const std::string_view file = names.text(lexed[i + 2].spelling);
                spelled.clear();
                for (std::size_t k = 1; k + 1 < file.size(); ++k) {
                    k += file.substr(k).starts_with("\\\\");
                    spelled += file[k] == '\\' ? '/' : file[k];
                }
                Marked made;
                if (spelled.starts_with('<')) {
                    made.outside = spelled != "<command line>";
                    made.key = names.id(spelled);
                } else {
                    const std::string canonical = session.canonical(isAbsolutePath(spelled) ? spelled : joinPath(directory, spelled));
                    made.compared = isPathUnderRoot(canonical, session.repository.root);
                    made.outside = !made.compared;
                    made.key = names.id(normalizedPath(canonical));
                    made.shown = session.shown(canonical);
                    if (spelled.starts_with(stubs) && spelled.substr(stubs.size()).starts_with('/'))
                        stubsRead.insert(names.id(spelled.substr(stubs.size() + 1)));
                    for (const std::string& below : chosen)
                        if (spelled.starts_with(below) && spelled.substr(below.size()).starts_with('/')) {
                            made.chosen = true;
                            chosenRead.insert(lexed[i + 2].spelling);
                        }
                }
                known = marked.emplace(lexed[i + 2].spelling, std::move(made)).first;
            }
            if (open != nullptr)
                open->back().end = physical;
            current = &known->second;
            presumed = 0;
            const std::string_view digits = names.text(lexed[i + 1].spelling);
            std::from_chars(digits.data(), digits.data() + digits.size(), presumed);
            presumedPhysical = physical + 1;
            open = &segments[current->key];
            open->push_back(Segment{ presumed, presumedPhysical, outputLines.count() + 1 });
            i = next;
            continue;
        }
        if (hash && count >= 2 && !(lexed[i + 1].flags & tokenSpaceBefore)) {
            const std::string_view word = names.text(lexed[i + 1].spelling);
            if (count >= 3 && (word == "define" || word == "undef"))
                events[lexed[i + 2].spelling].push_back(Event{ first.offset, word == "define", current != nullptr && current->outside });
            if (word == "define" || word == "undef" || word == "pragma") {
                i = next;
                continue;
            }
        }
        if (current != nullptr && current->compared) {
            // The whole lines the tokens stand on, which a raw string can make several. clang would
            // read a # that is first on its line as a directive: a `;` before it, which is left out
            // of what clang then reports, makes it the token it is.
            const std::uint32_t end = next < lexed.size() ? outputLines.line(lexed[next].offset) : outputLines.count() + 1;
            const bool guarded = first.punctuator == Punctuator::hash;
            if (guarded)
                own += ';';
            own += output.substr(lineStart(physical), lineStart(end) - lineStart(physical));
            if (!own.ends_with('\n'))
                own += '\n';
            for (std::uint32_t line = physical; line < end; ++line)
                written.push_back(Written{ current, presumed + (line - presumedPhysical), lineStart(line), guarded && line == physical });
        }
        i = next;
    }

    // clang reads those lines back as text that is preprocessed already, in the unit's language:
    // the command's arguments without the unit's file, and without what names a language, which the
    // file's extension does here.
    auto kept = libClangArguments(command);
    if (!kept)
        return failed(kept.error());
    std::vector<std::string> reading;
    for (std::size_t i = 0; i < kept->size(); ++i) {
        const std::string_view argument = (*kept)[i];
        if (argument == "-x")
            ++i;
        else if (argument != "/TP" && argument != "/TC" && !argument.starts_with("-x") && !argument.starts_with("/clang:-x"))
            reading.push_back((*kept)[i]);
    }
    const std::string readBack = slashes(pathToUtf8(scratch.path / (main.mode.c ? "unit.i" : "unit.ii")));
    if (const auto saved = writeFileAtomically(readBack, own); !saved)
        return std::unexpected(saved.error());
    for (std::string_view more : { stripped->clStyle ? "/Zs" : "-fsyntax-only", stripped->clStyle ? "/w" : "-w", "-Xclang", "-dump-tokens" })
        reading.emplace_back(more);
    reading.push_back(readBack);
    const auto dumped = runChecked(reading, readBack);
    if (!dumped)
        return std::unexpected(dumped.error());
    if (dumped->exitCode != 0)
        return failed("clang, reading its own output: " + firstError(*dumped));
    auto theirs = readTokenDump(dumped->err, names);
    if (!theirs)
        return failed(theirs.error());
    std::erase_if(*theirs, [&](const ClangToken& token) { return token.line <= written.size() && written[token.line - 1].guarded && token.column == 1; });
    for (const ClangToken& token : *theirs)
        if (token.line > written.size())
            return failed("clang's token dump names a line its text does not have");

    // Forge's side: the tokens that stand in a file of the repository and are part of the program,
    // a joined string as the strings it was joined from. A macro's body stands where its call does,
    // so a call in a file is there whatever header defines the macro.
    std::unordered_map<std::uint32_t, std::uint32_t> keys; // a file to `normalizedPath` of its path, as an id of SourceNames
    auto keyOf = [&](std::uint32_t file) {
        const auto [known, isNew] = keys.try_emplace(file, 0);
        if (isNew)
            known->second = names.id(normalizedPath(std::string(session.files.at(file).path)));
        return known->second;
    };
    std::unordered_map<std::uint32_t, bool> inRepository;  // by file
    std::unordered_map<std::uint64_t, int> elements;       // a spelling and its class to the number they are compared by
    auto element = [&](std::uint32_t spelling, Lexed lexedAs) {
        return elements.emplace((static_cast<std::uint64_t>(spelling) << 8) | static_cast<std::uint64_t>(lexedAs), static_cast<int>(elements.size())).first->second;
    };
    std::vector<int> ours;
    std::vector<std::uint32_t> oursAt;         // each one's token, by its index in unit.tokens
    std::vector<const SourceToken*> oursToken; // that token, or the piece of it
    for (std::uint32_t i = 0; i < unit.tokens.size(); ++i) {
        const SourceToken& token = unit.tokens[i];
        // A pragma is a line of clang's output, which is no token of it.
        if ((token.flags & tokenInactive) || token.kind == TokenKind::pragma)
            continue;
        const std::uint32_t file = unit.place(token).file;
        const auto [known, isNew] = inRepository.try_emplace(file, false);
        if (isNew)
            known->second = isPathUnderRoot(session.files.at(file).path, session.repository.root);
        if (!known->second)
            continue;
        const std::span<const SourceToken> pieces = stringPieces(token, unit.pieces);
        for (const SourceToken& piece : pieces.empty() ? std::span<const SourceToken>(&token, 1) : pieces) {
            ours.push_back(element(piece.spelling, lexedOf(piece, names.text(piece.spelling))));
            oursAt.push_back(i);
            oursToken.push_back(&piece);
        }
    }
    std::vector<int> theirIds;
    for (const ClangToken& token : *theirs)
        theirIds.push_back(element(token.spelling, token.lexed));
    auto [unmatchedOurs, unmatchedTheirs] = unmatchedElements(ours, theirIds);
    slideLate(ours, unmatchedOurs);
    slideLate(theirIds, unmatchedTheirs);

    // The last #define or #undef of name that clang's output has before the offset `before`.
    auto lastEvent = [&](std::uint32_t name, std::uint32_t before) -> const Event* {
        const auto found = events.find(name);
        if (found == events.end())
            return nullptr;
        const auto after = std::partition_point(found->second.begin(), found->second.end(), [&](const Event& event) { return event.offset < before; });
        return after == found->second.begin() ? nullptr : &*(after - 1);
    };
    // Whether clang had the macro of test defined where the test stands: at that line of the last
    // stretch of the test's file that clang's output has before the offset `before`.
    auto clangHas = [&](const SourceUndefinedTest& test, std::uint32_t before) {
        SourceFile& file = session.files.at(test.file);
        const std::uint32_t line = file.lines().line(file.tokens[file.directives[test.directive].first].offset);
        const auto found = segments.find(keyOf(test.file));
        const Segment* in = nullptr;
        for (const Segment& segment : found != segments.end() ? std::span<const Segment>(found->second) : std::span<const Segment>()) {
            if (lineStart(segment.physical) >= before)
                break;
            if (segment.line <= line)
                in = &segment;
        }
        if (in == nullptr)
            return false;
        const Event* last = lastEvent(test.name, lineStart(std::min(in->physical + (line - in->line), in->end)));
        return last != nullptr && last->defined;
    };

    // Where each condition that asked for a macro forge does not have decides: from its directive
    // to the #endif of its conditional, a stretch of its file as offsets, and the macros defined
    // there, which clang may have otherwise or not at all.
    struct Extent {
        std::uint32_t file = 0;
        std::uint32_t begin = 0;
        std::uint32_t end = 0;
        const SourceUndefinedTest* test = nullptr;
    };
    std::vector<Extent> extents;
    std::unordered_map<std::uint32_t, const SourceUndefinedTest*> decided; // a macro to the test its definition hangs on
    for (const SourceUndefinedTest& test : unit.undefinedTests) {
        // A macro some file of the run defines is no cause: an include guard is such a test.
        if (session.files.definesSomewhere(test.name))
            continue;
        const SourceFile& file = session.files.at(test.file);
        std::uint32_t last = test.directive;
        while (last < file.directives.size() && file.directives[last].kind != DirectiveKind::endif)
            last = file.directives[last].next;
        for (std::uint32_t inside = test.directive + 1; inside < last && inside < file.directives.size(); ++inside)
            if (file.directives[inside].kind == DirectiveKind::define)
                decided[file.macros[file.directives[inside].operand].name] = &test; // the innermost test is the last
        extents.push_back(Extent{ test.file, file.tokens[file.directives[test.directive].first].offset,
                                  last < file.directives.size() ? file.tokens[file.directives[last].first].offset : none32, &test });
    }

    std::size_t differences = 0;
    std::size_t counts[4] = {};
    std::size_t callEnd = 0; // in ours: one past the call of callMacro
    std::uint32_t callMacro = 0;
    constexpr std::string_view causes[] = { "system macro ", "condition on ", "other", "header name" };
    std::string rows;
    for (std::size_t i = 0, j = 0; i < ours.size() || j < theirIds.size();) {
        if (!(i < ours.size() && unmatchedOurs[i]) && !(j < theirIds.size() && unmatchedTheirs[j])) {
            ++i;
            ++j;
            continue;
        }
        const std::size_t oursBegin = i;
        const std::size_t theirsBegin = j;
        while (i < ours.size() && unmatchedOurs[i])
            ++i;
        while (j < theirIds.size() && unmatchedTheirs[j])
            ++j;
        // Where the difference stands in clang's output: at its first token there, else at the next
        // one clang has.
        const std::uint32_t at = theirsBegin < theirs->size() ? written[(*theirs)[theirsBegin].line - 1].offset : static_cast<std::uint32_t>(output.size());
        // The cause. A word of forge's that clang has as a macro from outside there, and when a
        // parenthesis follows the word every difference up to the one that closes it: clang has the
        // call's arguments inside the macro's body. Else a condition whose reach holds a token
        // forge has between the tokens around the difference, the inactive ones too.
        // A difference of clang's alone could stand as far back as the tokens before it repeat its
        // last ones (`slideLate` moved it on): its earliest place says whether the call reaches it.
        std::size_t earliest = oursBegin;
        if (i == oursBegin)
            for (std::size_t first = theirsBegin, last = j; first > 0 && earliest > callEnd && !unmatchedTheirs[first - 1] && theirIds[first - 1] == theirIds[last - 1]; --first, --last)
                --earliest;
        int cause = callMacro != 0 && (oursBegin < callEnd || (i == oursBegin && earliest == callEnd)) ? 0 : 2;
        std::uint32_t macro = cause == 0 ? callMacro : 0;
        for (std::size_t k = oursBegin; k < i && cause == 2; ++k) {
            const SourceToken& token = *oursToken[k];
            const Event* last = (token.flags & tokenWord) ? lastEvent(token.spelling, at) : nullptr;
            if (last != nullptr && last->defined && last->outside) {
                cause = 0;
                macro = callMacro = token.spelling;
                callEnd = k + 1;
                for (int depth = 0; callEnd < ours.size(); ++callEnd) {
                    const SourceToken& inCall = *oursToken[callEnd];
                    depth += isPunctuator(inCall, Punctuator::leftParen) - isPunctuator(inCall, Punctuator::rightParen);
                    if (depth <= 0)
                        break;
                }
                // One past the parenthesis, where a difference with nothing of forge's stands.
                callEnd += callEnd < ours.size() && isPunctuator(*oursToken[callEnd], Punctuator::rightParen);
            }
        }
        const std::uint32_t from = oursBegin == 0 ? 0 : oursAt[oursBegin - 1] + 1;
        const std::uint32_t to = i < oursAt.size() ? oursAt[i] : static_cast<std::uint32_t>(unit.tokens.size());
        for (std::uint32_t k = from; k < to && cause == 2; ++k) {
            const SourcePlace place = unit.place(unit.tokens[k]);
            for (const Extent& extent : extents)
                if (place.file == extent.file && place.begin >= extent.begin && place.begin < extent.end && clangHas(*extent.test, at)) {
                    cause = 1;
                    macro = extent.test->name;
                    break;
                }
        }
        // Else a macro such a condition decides: one forge left a word, or one called between the
        // tokens around the difference, whatever the call gave.
        auto hangsOn = [&](std::uint32_t name) {
            const auto found = cause == 2 ? decided.find(name) : decided.end();
            if (found != decided.end() && clangHas(*found->second, at)) {
                cause = 1;
                macro = found->second->name;
            }
        };
        for (std::size_t k = oursBegin; k < i; ++k)
            if (oursToken[k]->flags & tokenWord)
                hangsOn(oursToken[k]->spelling);
        // The calls written between the tokens around the difference, in the file both stand in.
        const SourcePlace before = oursBegin == 0 ? SourcePlace{ main.id, 0, 0 } : unit.place(unit.tokens[oursAt[oursBegin - 1]]);
        const SourcePlace after = i < oursAt.size() ? unit.place(unit.tokens[oursAt[i]]) : SourcePlace{ before.file, none32, none32 };
        for (std::size_t k = 1; k < unit.invocations.size() && cause == 2; ++k) {
            // The text of the program the call stands for, whatever macro's body holds its name.
            const SourceInvocation& site = unit.invocations[unit.invocations[k].written];
            if (site.file == before.file && site.file == after.file && site.begin + 1 > before.begin + (oursBegin != 0) && site.begin < after.begin)
                hangsOn(unit.invocations[k].macro);
        }
        // Else the name of a header that clang read through a directory forge chose: `__FILE__`
        // there is spelled through that directory by clang and from the repository's top by forge,
        // and no command names the header, so neither spelling is a compiler's.
        if (cause == 2 && i - oursBegin == 1 && j - theirsBegin == 1 && (*theirs)[theirsBegin].lexed == Lexed::string) {
            const Marked& file = *written[(*theirs)[theirsBegin].line - 1].file;
            // forge's spelling without its quotes, each separator a '/': a header found beside such
            // a one has this machine's separator before its name, escaped in the string.
            const std::string_view ours = names.text(oursToken[oursBegin]->spelling);
            std::string plain;
            for (std::size_t at = 1; at + 1 < ours.size(); ++at) {
                at += ours[at] == '\\' && ours[at + 1] == '\\';
                plain += ours[at] == '\\' ? '/' : ours[at];
            }
            if (file.chosen && plain == file.shown)
                cause = 3;
        }
        ++differences;
        ++counts[cause];
        if (cause == 0)
            ++reference.systemMacros[macro];
        else if (cause == 1)
            ++reference.conditions[macro];
        if (differences > top)
            continue;
        // The place: of forge's first token there, else of clang's, with the file when it is not
        // the unit's own.
        rows += "  ";
        if (oursBegin < i) {
            const SourcePlace place = unit.place(unit.tokens[oursAt[oursBegin]]);
            SourceFile& file = session.files.at(place.file);
            if (place.file != main.id)
                rows.append(session.shown(file.path)).append(":");
            appendNumber(rows, file.lines().line(place.begin));
        } else if (theirsBegin < theirs->size()) {
            const Written& line = written[(*theirs)[theirsBegin].line - 1];
            if (line.file->key != keyOf(main.id))
                rows.append(line.file->shown).append(":");
            appendNumber(rows, line.line);
        }
        rows += ": ";
        rows += causes[cause];
        rows += names.text(macro);
        // Each side's tokens, the first sixteen; with what each side takes them for when the two
        // sides spell them alike.
        bool alike = i - oursBegin == j - theirsBegin;
        for (std::size_t k = 0; alike && k < i - oursBegin; ++k)
            alike = oursToken[oursBegin + k]->spelling == (*theirs)[theirsBegin + k].spelling;
        for (const bool forge : { true, false }) {
            const std::size_t begin = forge ? oursBegin : theirsBegin;
            const std::size_t end = forge ? i : j;
            rows += forge ? "\n    forge:" : "\n    clang:";
            for (std::size_t k = begin; k < end && k < begin + 16; ++k) {
                rows += ' ';
                appendSpelling(rows, names.text(forge ? oursToken[k]->spelling : (*theirs)[k].spelling));
                if (alike)
                    rows.append(" (").append(forge ? kindName(oursToken[k]->kind) : names.text((*theirs)[k].kind)).append(")");
            }
            rows += end > begin + 16 ? " ..." : "";
        }
        rows += '\n';
    }
    ++reference.units;
    auto count = [&](std::string_view before, std::size_t value) {
        text += before;
        appendNumber(text, value);
    };
    // What clang read that is forge's doing and not the command's.
    const std::size_t help = stubsRead.size() + chosenRead.size();
    auto helpedBy = [&](std::string_view before) {
        text += before;
        if (!stubsRead.empty()) {
            count("", stubsRead.size());
            text += stubsRead.size() == 1 ? " header stubbed" : " headers stubbed";
        }
        if (!chosenRead.empty()) {
            count(stubsRead.empty() ? "" : " and ", chosenRead.size());
            text += !stubsRead.empty() ? "" : chosenRead.size() == 1 ? " header"
                                                                     : " headers";
            text += " found by forge's search";
        }
    };
    // What forge did not read, or could make no sense of, is not compared: such a unit is never
    // equal, whatever its tokens. Nor is one whose clang read a stub or a header forge chose.
    const bool whole = unit.truncated.empty() && unit.problems.empty();
    reference.equal += differences == 0 && whole && help == 0;
    reference.helped += differences == 0 && whole && help != 0;
    reference.differences += differences;
    reference.other += counts[2];
    reference.headerNames += counts[3];
    text += label;
    if (differences == 0 && whole && help == 0) {
        count(": equal, ", theirIds.size());
        text += " tokens";
    } else if (differences == 0 && whole) {
        count(": the same ", theirIds.size());
        helpedBy(" tokens, compared with ");
    } else if (differences == 0) {
        count(": not equal, the same ", theirIds.size());
        if (!unit.truncated.empty()) {
            text += " tokens of a unit forge read in part";
        } else {
            count(" tokens of a unit with ", unit.problems.size());
            text += unit.problems.size() == 1 ? " problem" : " problems";
        }
    } else {
        count(": ", differences);
        count(differences == 1 ? " difference in " : " differences in ", theirIds.size());
        count(" tokens: ", counts[0]);
        count(" system macro, ", counts[1]);
        count(" condition, ", counts[2]);
        text += " other";
        if (counts[3] != 0) {
            count(", ", counts[3]);
            text += counts[3] == 1 ? " header name" : " header names";
        }
        if (help != 0)
            helpedBy(", compared with ");
    }
    text += '\n';
    text += rows;
    return {};
}

// `forge tokens --reference`: compares the units of the files at paths, or with all every unit of
// the database, with clang, and with more than one sums the differences by cause. A path the
// database has several entries for is compared once for each, since each is another unit.
int tokensReference(Session& session, std::span<const std::string_view> paths, bool all, std::size_t top, Sink out, Sink err)
{
    if (all && session.units.empty()) {
        say(err, "forge tokens: --reference --all compares the units of compile_commands.json, and the repository's top has none\n");
        return 2;
    }
    struct Asked {
        std::string path;
        const DatabaseUnit* entry = nullptr;
        std::string label;
    };
    std::vector<Asked> asked;
    std::unordered_map<std::string, std::vector<const DatabaseUnit*>, TextHash, std::equal_to<>> entries; // by `normalizedPath` of the file
    for (const DatabaseUnit& unit : session.units)
        entries[normalizedPath(unit.absolute)].push_back(&unit);
    auto ask = [&](const std::string& path, std::span<const DatabaseUnit* const> same, const DatabaseUnit* entry) {
        std::string label(session.shown(path));
        if (same.size() > 1) {
            label += " (entry ";
            appendNumber(label, static_cast<std::uint64_t>(std::find(same.begin(), same.end(), entry) - same.begin()) + 1);
            label += ')';
        }
        asked.push_back(Asked{ path, entry, std::move(label) });
    };
    for (std::string_view path : paths) {
        const std::string file = session.canonical(path);
        const auto found = entries.find(normalizedPath(file));
        if (found == entries.end())
            ask(file, {}, nullptr);
        for (const DatabaseUnit* entry : found != entries.end() ? std::span<const DatabaseUnit* const>(found->second) : std::span<const DatabaseUnit* const>())
            ask(file, found->second, entry);
    }
    for (const DatabaseUnit& unit : all ? std::span<const DatabaseUnit>(session.units) : std::span<const DatabaseUnit>())
        ask(unit.absolute, entries.find(normalizedPath(unit.absolute))->second, &unit);

    Reference reference;
    std::string text;
    for (const Asked& unit : asked) {
        if (const auto compared = compareWithClang(session, reference, unit.path, unit.entry, unit.label, top, text); !compared) {
            ++reference.failed;
            say(err, "forge tokens: " + compared.error() + "\n");
        }
        // A row as soon as its unit is compared: two runs of clang for each are not instant.
        say(out, std::exchange(text, {}));
    }
    if (asked.size() > 1) {
        const auto every = [](std::uint32_t) { return true; };
        const auto systemMacros = ranked(reference.systemMacros, session.names, every);
        const auto conditions = ranked(reference.conditions, session.names, every);
        auto count = [&](std::string_view before, std::size_t value) {
            text += before;
            appendNumber(text, value);
        };
        auto list = [&](std::span<const std::pair<std::string_view, std::size_t>> entries) {
            for (std::size_t i = 0; i < entries.size() && i < top; ++i) {
                text += i == 0 ? ": " : ", ";
                text += entries[i].first;
                count(" ", entries[i].second);
            }
        };
        count("units ", asked.size());
        count(": ", reference.equal);
        count(" equal, ", reference.helped);
        count(" the same with help, ", reference.units - reference.equal - reference.helped);
        count(" different, ", reference.failed);
        count(" not compared\ndifferences ", reference.differences);
        count("\nsystem macro ", sum(systemMacros));
        list(systemMacros);
        count("\ncondition ", sum(conditions));
        list(conditions);
        count("\nother ", reference.other);
        if (reference.headerNames != 0)
            count("\nheader name ", reference.headerNames);
        text += '\n';
        say(out, text);
    }
    return reference.failed != 0 ? 2 : reference.equal == reference.units ? 0
                                                                          : 1;
}

// What a run says of the scan that stood in for clang-cl's own search: of MSVC (tools), of the
// Windows SDK (kit), or of both.
std::string msvcScanNote(bool tools, bool kit)
{
    // By which: the SDK alone, MSVC alone, both.
    static constexpr std::string_view found[] = { "the Windows SDK", "MSVC", "MSVC and the Windows SDK" };
    static constexpr std::string_view asked[] = { "the registry", "the Visual Studio setup API", "the Visual Studio setup API and of the registry" };
    const std::size_t which = static_cast<std::size_t>(tools) + static_cast<std::size_t>(tools && kit);
    return std::string(found[which]).append(" found by scanning ProgramFiles and ProgramFiles(x86), in place of clang-cl's query of ").append(asked[which]);
}

constexpr std::string_view tokensHelp =
    "usage: forge tokens <file>[:<first>-<last>] [--expanded [--replay M]] [--json]\n"
    "       forge tokens --all [--expanded [--replay M]] [--top N] [--json]\n"
    "       forge tokens --reference (<file>... | --all) [--replay M] [--top N]\n"
    "       forge tokens (<file>[:<first>-<last>] | --all) (--resolved | --facts)\n"
    "         what each token is: forge tokens --resolved --help\n"
    "\n"
    "Print the tokens of a C or C++ file as forge reads them, one a line, so that\n"
    "what forge reads can be read and checked. Nothing is compiled. A .c file is C;\n"
    "any other file is C++. A file is read in the dialect of its compile command,\n"
    "the -std and target of its compile_commands.json entry, as clang 23.1.1 reads\n"
    "that dialect: where a token ends, which words are keywords, which literals\n"
    "it takes. An included file is read in the dialect of the unit including it.\n"
    "Without a database a file is read for the host in the newest standards\n"
    "forge knows, with GNU's extensions: gnu++23, and gnu23 for a .c file,\n"
    "and its headers are searched for in the platform's installed ones too:\n"
    "on Windows clang's own (the pinned LLVM's, else lib/clang/<version>/include\n"
    "beside forge.exe, as a release has it), then\n"
    "INCLUDE's directories, else the newest Visual Studio and Windows SDK;\n"
    "on Linux those the gcc or g++ on PATH lists, else gcc's directories under\n"
    "/usr. With a database, a clang or gcc command's headers include its\n"
    "compiler's own: forge may run a gcc outside the repository, with -E -v on\n"
    "empty input, to ask which directories it searches, and never one inside\n"
    "it (a problem of the unit); a clang-cl command's headers include the\n"
    "MSVC and Windows SDK it names, else those clang-cl finds installed: INCLUDE,\n"
    "VCToolsInstallDir, VCINSTALLDIR (as forge was started with them), cl.exe on\n"
    "PATH, else the newest under ProgramFiles, which the run then says it scanned.\n"
    "\n"
    "  <file>:<first>-<last>  only the tokens that start on those lines\n"
    "  --expanded   the file preprocessed: macros expanded, #include followed\n"
    "               wherever the header is found, each #if decided\n"
    "  --all        every C and C++ file of the repository; prints the counts\n"
    "               and the seconds only\n"
    "  --reference  compare forge's --expanded tokens of each file's unit with\n"
    "               the pinned clang's (clang -E with the arguments of the file's\n"
    "               compile_commands.json entry, each one it has; --all: every\n"
    "               entry), read back by clang's own lexer; an entry whose\n"
    "               arguments load code or run a program from inside the\n"
    "               repository (-fplugin=, -Xclang -load, -B, ...) or name a\n"
    "               configuration file is not run: that is the unit's problem\n"
    "  --replay M   on, off, check, resource or check-resource, with --expanded\n"
    "               or --reference: on reads a file included again under the\n"
    "               same macros, directories and dialect once, and copies what\n"
    "               it came to (default off); check reads each unit both ways\n"
    "               and makes a difference a problem; resource and\n"
    "               check-resource do so for clang's own headers alone (its\n"
    "               resource directory's) and what they include; each says on\n"
    "               stderr what it did; on keeps every variant with no bound on\n"
    "               its memory, so resource is the mode for large trees\n"
    "  --top N      how many names a list of the summary shows, and how many\n"
    "               problems or differences are named (default 10)\n"
    "  --json       one JSON document instead of the rows\n"
    "\n"
    "A row is <line>:<column>, kind, class and spelling, two spaces apart; the\n"
    "column counts characters. kind: name, keyword, literal, operator, header (the\n"
    "file of an #include, a __has_include or a C++20 import), pragma (with\n"
    "--expanded) or other (what starts no token: @, a quote that does not close\n"
    "on its line). class:\n"
    "  NULL            nullptr, NULL and what a macro named NULL expands to\n"
    "  ZERO, ONE       an integer 0 or 1, however written (0x0, 1u)\n"
    "  INT=<value>     any other integer\n"
    "  FLOAT=0, FLOAT=1, FLOAT   a floating literal\n"
    "  NUL, CHAR=<code>          '\\0', any other character literal\n"
    "  true, false     themselves\n"
    "  STR             a string with any prefix; adjacent strings are one token\n"
    "  +<suffix>       after any of these: a user-defined suffix (INT=100+ms)\n"
    "  <operator>      for a digraph or alternative token, what it stands for\n"
    "  -               anything else, and a literal clang does not take (0x, 1__x)\n"
    "A line end or tab in a spelling is printed as \\n or \\t. Line splices are\n"
    "removed and comments dropped.\n"
    "\n"
    "With --expanded two columns stand before the spelling. The first is the calls\n"
    "a token went through: M for a token of a macro's text that came through a\n"
    "call of M last, (M) for one the user wrote that M took as an argument last,\n"
    "then <N for each call that call is inside, and - for a token of the file's\n"
    "own text. A macro's token has the place of the call in the program's text;\n"
    "--json adds where the macro has it, each call's arguments and how often the\n"
    "macro uses each. The second is the line of the #if, #elif or #else the token is\n"
    "under, !<line> when that branch is not part of the program (its tokens are\n"
    "kept, unexpanded), and - outside every conditional. A token of an included\n"
    "file has that file before its line: a header is read in place, with the\n"
    "macros of that place, and once a unit when it has an include guard or\n"
    "#pragma once. A macro no file defines is 0 in an #if and not defined.\n"
    "What the program holds that is no token or no literal of the dialect is a\n"
    "problem of the unit, named on stderr.\n"
    "A pragma is one token of kind pragma where it stands, its text; once,\n"
    "push_macro and pop_macro are obeyed instead and leave none.\n"
    "#line moves __LINE__ and __FILE__ and no token's place: --json gives a\n"
    "token read under one its presumedLine and presumedFile as well.\n"
    "The unit starts with the macros clang 23.1.1 predefines for the target,\n"
    "the driver (clang, or clang-cl for a cl-style command) and the -std of its\n"
    "compile_commands.json entry (the file at the repository's top; without\n"
    "one, for the host and gnu++23 or gnu23), then the entry's -D macros.\n"
    "__has_include is answered from the repository, and a <header> it lacks is\n"
    "taken as there and counted; __has_feature and the compiler's other\n"
    "questions get clang 23.1.1's answers\n"
    "for that target and standard, and one without an answer is 0 and counted.\n"
    "A header is searched for as clang does: a quoted name beside the including\n"
    "file (for a Windows target then beside the files that include that one),\n"
    "then in the entry's -iquote directories; both forms in its -I, -isystem\n"
    "and -idirafter ones. The first that has the file ends the search: outside\n"
    "the repository it is not read and counts as not found; behind a link that\n"
    "leads outside, or not readable, it is a problem. A header found nowhere is\n"
    "the one file of the repository whose path ends with its name. A line that\n"
    "names no header, or more than one, is a problem. Two names of one file are\n"
    "one file to #pragma once, and __FILE__ is spelled as clang spells it.\n"
    "\n"
    "--reference prints a row a unit: equal, or its differences counted by cause\n"
    "with the first --top of them: the line, forge's tokens and clang's. A token\n"
    "is equal by its spelling and by what clang's lexer calls it (a name, a\n"
    "keyword, a number, a character, a string, a punctuator, a header, other),\n"
    "in every file of the repository the unit reads; tokens spelled alike are\n"
    "shown with what each side calls them. Causes: system macro N (clang's\n"
    "output has N defined outside the repository or among clang's own, and not\n"
    "undefined since, where the difference stands), condition on N (an #if\n"
    "around the place asked forge for N, and clang's output has N defined at\n"
    "that #if), other. A header forge does not find is an empty file to clang\n"
    "when clang does not find it either, and a header forge found only as the\n"
    "one file with its name is given to clang: a unit whose clang read either is\n"
    "\"the same N tokens, compared with ...\" and not equal, and __FILE__ in such\n"
    "a header or one found beside it, which the two spell differently, is the\n"
    "cause header name. A unit clang names an error in is not compared. More\n"
    "than one unit ends with the sums.\n"
    "\n"
    "Exit 0 when the files were read; 1 with --expanded when a unit has a\n"
    "problem (an #error reached, a call with the wrong arguments) or reached a\n"
    "limit, which --all then counts on stderr; 2 for an argument, a file that\n"
    "cannot be read or a repository that cannot be listed. A unit over a limit\n"
    "(200 nested includes, calls 200 deep in arguments, replacements 65536 deep,\n"
    "4194304 tokens, macro calls, arguments or readings of files, 16777216\n"
    "bytes made by # and ##)\n"
    "is named on stderr and counted as truncated. --reference: 0 all equal, 1 a\n"
    "difference, a unit compared with a stub or a header forge chose, or one\n"
    "read in part or with a problem, 2 a unit that could not be compared.\n";

} // namespace

struct SourceSession::State {
    Session session;
};

SourceSession::SourceSession()
    : state(std::make_unique<State>())
{
}

SourceSession::~SourceSession() = default;

std::expected<void, std::string> SourceSession::start()
{
    return state->session.start();
}

SourceNames& SourceSession::names()
{
    return state->session.names;
}

void SourceSession::replay(SourceReplay mode)
{
    state->session.preprocessor.replayMode = mode;
}

std::expected<std::uint32_t, std::string> SourceSession::preprocess(std::string_view path, SourceUnit& unit, std::optional<std::uint32_t> arm)
{
    Session& session = state->session;
    // Only the unit's own file, which is never replayed, is forced: a replayed header's reading is
    // still the one its macros give.
    session.preprocessor.forcedArm = arm.value_or(none32);
    session.canonicalInto(session.mainPath, path);
    const auto main = session.preprocess(session.mainPath, unit);
    if (!main)
        return std::unexpected(main.error());
    return (*main)->id;
}

SourceText SourceSession::text(std::uint32_t file)
{
    SourceFile& read = state->session.files.at(file);
    return SourceText{ read.path, read.text, &read.lines(), read.tokens };
}

std::string_view SourceSession::path(std::uint32_t file)
{
    return state->session.files.at(file).path;
}

std::expected<std::pair<std::string, std::optional<LineRange>>, std::string> splitTarget(std::string_view target)
{
    const std::size_t colon = target.rfind(':');
    const std::string_view tail = colon == std::string_view::npos ? std::string_view() : target.substr(colon + 1);
    const std::size_t dash = tail.find('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 == tail.size() ||
        !std::all_of(tail.begin(), tail.end(), [](char c) { return isDecimalDigit(c) || c == '-'; }))
        return std::pair{ std::string(target), std::optional<LineRange>() };
    auto query = parseQuery(target);
    if (!query)
        return std::unexpected(query.error());
    return std::pair{ query->file, std::optional<LineRange>(LineRange{ query->first, query->last }) };
}

std::expected<std::span<const std::string>, std::string> SourceSession::sources()
{
    Repository& repository = state->session.repository;
    const std::span<const std::string> listed = repository.sources();
    if (!repository.error.empty())
        return std::unexpected(repository.error);
    return listed;
}

std::string_view SourceSession::shown(std::string_view path) const
{
    return state->session.shown(path);
}

std::size_t SourceSession::fileQueries() const
{
    return state->session.files.queries;
}

std::string SourceSession::walkNote() const
{
    const Session& session = state->session;
    if (!session.repository.walkedBelowRoot())
        return std::string();
    return session.repository.notListed() + ": read every file below " + session.repository.root + " that no .gitignore names";
}

void MissingHeaders::add(MissingHeaders other)
{
    for (std::string& note : other.notes)
        notes.push_back(std::move(note));
    std::ranges::sort(notes);
    notes.erase(std::unique(notes.begin(), notes.end()), notes.end());
    if (msvc.empty())
        msvc = std::move(other.msvc);
    for (std::string& unit : other.msvcUnits)
        msvcUnits.push_back(std::move(unit));
    std::ranges::sort(msvcUnits);
    msvcUnits.erase(std::unique(msvcUnits.begin(), msvcUnits.end()), msvcUnits.end());
}

std::vector<std::string> MissingHeaders::lines() const
{
    std::vector<std::string> said = notes;
    if (!msvc.empty() && !msvcUnits.empty())
        said.push_back("no MSVC or Windows SDK found (" + msvc + "): " + std::to_string(msvcUnits.size()) +
                       (msvcUnits.size() == 1 ? " unit without a compile command was read without its headers"
                                              : " units without a compile command were read without their headers") +
                       "; install the Visual Studio Build Tools with the C++ workload, or run toolkit/fetchMsvc.sh from a clone of forge's repository");
    return said;
}

MissingHeaders SourceSession::missingHeaders() const
{
    const Session& session = state->session;
    MissingHeaders missing;
    for (const std::optional<InstalledHeaders>& set : session.installedSets)
        if (set) {
            if (!set->note.empty())
                missing.notes.push_back(set->note);
            if (!set->msvc.empty())
                missing.msvc = set->msvc;
        }
    missing.add({ {}, {}, session.withoutMsvc });
    return missing;
}

int tokensCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (wantsResolvedTokens(args))
        return resolvedCommand(args, out, err);
    auto fail = [&](const std::string& message) {
        say(err, "forge tokens: " + message + "\n");
        return 2;
    };
    bool json = false;
    bool expanded = false;
    bool all = false;
    bool reference = false;
    std::optional<std::size_t> top;
    std::optional<SourceReplay> replay;
    std::vector<std::string_view> targets;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view argument = args[i];
        if (argument == "--help" || argument == "-h") {
            sayHelp(out, tokensHelp);
            return 0;
        }
        if (argument == "--json") {
            json = true;
        } else if (argument == "--expanded") {
            expanded = true;
        } else if (argument == "--all") {
            all = true;
        } else if (argument == "--reference") {
            reference = true;
        } else if (argument == "--top" || argument.starts_with("--top=")) {
            const std::string_view value = argument.size() > 5 ? argument.substr(6) : i + 1 < args.size() ? args[++i]
                                                                                                          : std::string_view();
            top = parseUnsignedInt64(value);
            if (!top)
                return fail("--top expects a nonnegative integer");
        } else if (argument == "--replay" || argument.starts_with("--replay=")) {
            const std::string_view value = argument.size() > 8 ? argument.substr(9) : i + 1 < args.size() ? args[++i]
                                                                                                          : std::string_view();
            replay = value == "on"               ? SourceReplay::on
                     : value == "off"            ? SourceReplay::off
                     : value == "check"          ? SourceReplay::check
                     : value == "resource"       ? SourceReplay::resource
                     : value == "check-resource" ? SourceReplay::checkResource
                                                 : std::optional<SourceReplay>();
            if (!replay)
                return fail("--replay expects on, off, check, resource or check-resource");
        } else if (argument.starts_with('-')) {
            return fail("unknown option " + std::string(argument) + " (see forge tokens --help)");
        } else {
            targets.push_back(argument);
        }
    }
    if (all && !targets.empty())
        return fail("--all takes no file: " + std::string(targets[0]));
    if (!all && targets.empty())
        return fail("no file given (see forge tokens --help)");
    if (targets.size() > 1 && !reference)
        return fail("one file at a time: " + std::string(targets[0]) + " and " + std::string(targets[1]));
    if (reference && (expanded || json))
        return fail("--reference prints its own rows: it takes neither --expanded nor --json");
    if (top && !all && !expanded && !reference)
        return fail("--top goes with --all, --expanded or --reference");
    if (replay && !expanded && !reference)
        return fail("--replay goes with --expanded or --reference");

    std::pair<std::string, std::optional<LineRange>> file;
    if (!targets.empty() && !reference) {
        auto split = splitTarget(targets[0]);
        if (!split)
            return fail(split.error());
        file = std::move(*split);
    }
    SourceSession source;
    if (const auto started = source.start(); !started)
        return fail(started.error());
    Session& session = source.state->session;
    if (!targets.empty() && !reference && !expanded)
        return tokensAsWritten(session, file.first, file.second, json, out, err);
    source.replay(replay.value_or(SourceReplay::off));
    const int code = reference ? tokensReference(session, targets, all, top.value_or(10), out, err)
                     : all     ? tokensOfAll(session, expanded, json, top.value_or(10), out, err)
                               : tokensExpanded(session, file.first, file.second, json, top.value_or(10), out, err);
    if (const std::string walk = source.walkNote(); !walk.empty())
        say(err, "forge tokens: " + walk + "\n");
    if (expanded || reference)
        for (const std::string& line : source.missingHeaders().lines())
            say(err, "forge tokens: " + line + "\n");
    if ((session.msvcToolsScanned || session.msvcKitScanned) && (expanded || reference))
        say(err, "forge tokens: " + msvcScanNote(session.msvcToolsScanned, session.msvcKitScanned) + "\n");
    reportReplay(session, err);
    return code;
}
