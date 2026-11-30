// forge spell: English spelling in C and C++ comments. A word is known when SCOWL's list has it,
// when forge's own list or the code's identifiers have it, or when an English rule derives it: a
// possessive, or an inflection of a word the list does not have.
#include "forge.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace
{
bool isVowel(char c)
{
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u';
}

bool isUpper(char c)
{
    return c >= 'A' && c <= 'Z';
}

bool isLower(char c)
{
    return c >= 'a' && c <= 'z';
}

bool isLetter(char c)
{
    return isUpper(c) || isLower(c);
}

} // namespace

std::string lowered(std::string_view text)
{
    std::string result(text);
    for (char& c : result)
        if (isUpper(c))
            c = static_cast<char>(c - 'A' + 'a');
    return result;
}

namespace {

// The fewest letters a comment word needs to be checked: the word rule the spelling measurements
// used (comment words of three letters or more, camelCase and snake_case split).
constexpr std::ptrdiff_t checkedWordLetters = 3;

// Whether a camelCase part starts at index i of word: a capital after a lower-case letter
// (write|Quads), or the last capital of a run before a lower-case letter (XML|Parser).
bool startsCamelPart(std::string_view word, std::size_t i)
{
    if (i == 0 || i >= word.size())
        return false;
    if (isLower(word[i - 1]) && isUpper(word[i]))
        return true;
    return i + 1 < word.size() && isUpper(word[i - 1]) && isUpper(word[i]) && isLower(word[i + 1]);
}

// Vowel groups in word, y counting as a vowel after the first letter, less one for a silent final
// e after a consonant ("make"): the syllable count the doubling rule needs. word: lower case.
int syllables(std::string_view word)
{
    int count = 0;
    bool inVowels = false;
    for (std::size_t i = 0; i < word.size(); ++i)
    {
        bool vowel = isVowel(word[i]) || (word[i] == 'y' && i > 0);
        if (vowel && !inVowels)
            ++count;
        inVowels = vowel;
    }
    std::size_t n = word.size();
    if (count > 1 && n >= 2 && word[n - 1] == 'e' && !isVowel(word[n - 2]))
        --count;
    return count;
}

// How a stem's last consonant goes before a suffix starting with a vowel: doubled (hop -> hopped),
// single (visit -> visited), or both.
struct Doubling
{
    bool doubled;
    bool single;
};

// The doubling rule: a stem ending consonant, single vowel, consonant (not w, x or y; qu counts as
// a consonant) doubles when that last syllable is stressed. A one-syllable stem always is. In a
// longer stem the stress is not written (commit -> committed, visit -> visited) and British English
// doubles a final l regardless (travelled), so both spellings stand. stem: lower case.
Doubling doubling(std::string_view stem)
{
    std::size_t n = stem.size();
    if (n < 3)
        return {false, true};
    char last = stem[n - 1];
    char vowel = stem[n - 2];
    char before = stem[n - 3];
    bool quBefore = before == 'u' && n >= 4 && stem[n - 4] == 'q';
    bool consonantVowelConsonant = !isVowel(last) && last != 'w' && last != 'x' && last != 'y' && isVowel(vowel) &&
                                   (!isVowel(before) || quBefore);
    if (!consonantVowelConsonant)
        return {false, true};
    if (syllables(stem) == 1)
        return {true, false};
    return {true, true};
}

// Every form the English rules give stem: -s (plural and third person), -ed, -er, -est, -ing, -s
// after the -er and -ing forms (users, encodings), and -ly. stem: lower case, 3 or more letters.
std::vector<std::string> inflections(std::string_view stem)
{
    std::string s(stem);
    std::size_t n = s.size();
    char last = s[n - 1];
    bool consonantY = last == 'y' && !isVowel(s[n - 2]);
    std::string cut = s.substr(0, n - 1);
    std::vector<std::string> forms;

    if (last == 's' || last == 'x' || last == 'z' || s.ends_with("ch") || s.ends_with("sh"))
        forms.push_back(s + "es"); // box -> boxes
    else if (consonantY)
        forms.push_back(cut + "ies"); // copy -> copies
    else if (last == 'o' && !isVowel(s[n - 2]))
    {
        // photo -> photos, potato -> potatoes: the ending is set word by word, and no rule says which.
        forms.push_back(s + "s");
        forms.push_back(s + "es");
    }
    else
        forms.push_back(s + "s");

    std::size_t vowelSuffixForms = forms.size();
    Doubling d = doubling(s);
    for (std::string suffix : {"ed", "er", "est"})
    {
        if (last == 'e')
            forms.push_back(s + suffix.substr(1)); // use -> used, user
        else if (consonantY)
            forms.push_back(cut + "i" + suffix); // copy -> copied, copier
        else
        {
            if (d.doubled)
                forms.push_back(s + last + suffix); // hop -> hopped
            if (d.single)
                forms.push_back(s + suffix); // visit -> visited
        }
    }
    if (s.ends_with("ie"))
        forms.push_back(s.substr(0, n - 2) + "ying"); // die -> dying
    else if (last == 'e' && !s.ends_with("ee") && !s.ends_with("ye") && !s.ends_with("oe"))
        forms.push_back(cut + "ing"); // make -> making; see -> seeing keeps its e
    else
    {
        if (d.doubled)
            forms.push_back(s + last + "ing");
        if (d.single)
            forms.push_back(s + "ing");
    }
    for (std::size_t i = vowelSuffixForms, end = forms.size(); i < end; ++i)
        if (forms[i].ends_with("er") || forms[i].ends_with("ing"))
            forms.push_back(forms[i] + "s"); // user -> users, encoding -> encodings

    if (s.ends_with("ic"))
        forms.push_back(s + "ally"); // basic -> basically
    else if (s.ends_with("le") && !isVowel(s[n - 3]))
        forms.push_back(s.substr(0, n - 2) + "ly"); // simple -> simply
    else if (consonantY)
        forms.push_back(cut + "ily"); // happy -> happily
    else if (s.ends_with("ll"))
        forms.push_back(s + "y"); // full -> fully
    else
        forms.push_back(s + "ly");
    return forms;
}

// Whether word is a form inflections gives a stem that the rules may inflect: one in
// dictionary.added and not in dictionary.listed, whose forms are exactly those SCOWL lists. The
// stems tried are word less its last 1 to 5 letters (the longest ending, a doubled consonant and
// -ings, is 5), each as it stands and with e, y, ie or le put back. word: lower case, no apostrophe.
bool isRuleInflection(const Dictionary& dictionary, std::string_view word)
{
    constexpr std::string_view restored[] = {"", "e", "y", "ie", "le"};
    for (std::size_t removed = 1; removed <= 5 && removed < word.size(); ++removed)
        for (std::string_view ending : restored)
        {
            std::string stem = std::string(word.substr(0, word.size() - removed)) + std::string(ending);
            if (stem.size() < 3 || !dictionary.added.contains(stem) || dictionary.listed.contains(stem))
                continue;
            std::vector<std::string> forms = inflections(stem);
            if (std::find(forms.begin(), forms.end(), word) != forms.end())
                return true;
        }
    return false;
}

// Unknown words found while checking one source, before their lines and columns are worked out.
struct Checking
{
    const Dictionary& dictionary;
    SpellCounts& counts;
    std::vector<std::pair<std::size_t, std::string>> unknown; // source offset of the word's first byte; the word as written
};

// Checks one word of letters and apostrophes. An all-capitals word may end in a lower-case plural s
// ("GPUs") and is never split; a camelCase word the dictionary does not know whole is checked part
// by part. c: where results go. word: as written. offsets: the source offset of each byte of word.
void checkWord(Checking& c, std::string_view word, std::span<const std::size_t> offsets)
{
    if (std::count_if(word.begin(), word.end(), isLetter) < checkedWordLetters)
        return;
    ++c.counts.checked;
    if (isKnownWord(c.dictionary, lowered(word)))
        return;

    std::string_view stem = word.ends_with('s') ? word.substr(0, word.size() - 1) : word;
    if (stem.size() >= 2 && std::all_of(stem.begin(), stem.end(), isUpper))
    {
        if (stem.size() == word.size() || !isKnownWord(c.dictionary, lowered(stem)))
            c.unknown.emplace_back(offsets[0], std::string(word));
        return;
    }

    std::vector<std::size_t> starts{0};
    for (std::size_t i = 1; i < word.size(); ++i)
        if (startsCamelPart(word, i))
            starts.push_back(i);
    if (starts.size() == 1)
    {
        c.unknown.emplace_back(offsets[0], std::string(word));
        return;
    }
    --c.counts.checked; // the parts are counted instead
    starts.push_back(word.size());
    for (std::size_t k = 0; k + 1 < starts.size(); ++k)
        checkWord(c, word.substr(starts[k], starts[k + 1] - starts[k]), offsets.subspan(starts[k], starts[k + 1] - starts[k]));
}

// A run of comment text between spaces or non-ASCII code points: its bytes, with a right single
// quotation mark (U+2019) read as an apostrophe, and each byte's offset in the source.
struct Chunk
{
    std::string text;
    std::vector<std::size_t> offsets;
};

bool isLeadingPunctuation(char c)
{
    return std::string_view("\"'([{<*!").find(c) != std::string_view::npos;
}

bool isTrailingPunctuation(char c)
{
    return std::string_view("\"')]}>.,;:!?*").find(c) != std::string_view::npos;
}

// Checks one chunk: punctuation is stripped from both ends (an apostrophe after a final s stays,
// users', unless the chunk opened with a quote); what remains is skipped as code if it starts or ends
// with a hyphen (--all, -ings) or holds anything but letters, apostrophes and hyphens, and otherwise
// is checked part by part between hyphens.
void checkChunk(Checking& c, const Chunk& chunk)
{
    std::string_view text = chunk.text;
    std::size_t begin = 0;
    std::size_t end = text.size();
    bool quoted = false;
    while (begin < end && isLeadingPunctuation(text[begin]))
        quoted = text[begin++] == '\'' || quoted;
    while (end > begin && isTrailingPunctuation(text[end - 1]))
    {
        if (text[end - 1] == '\'' && !quoted && end - begin >= 2 && text[end - 2] == 's')
            break;
        --end;
    }
    std::string_view word = text.substr(begin, end - begin);
    if (std::none_of(word.begin(), word.end(), isLetter))
        return;
    if (word.front() == '-' || word.back() == '-' ||
        std::any_of(word.begin(), word.end(), [](char ch) { return !isLetter(ch) && ch != '\'' && ch != '-'; }))
    {
        ++c.counts.skipped;
        return;
    }
    std::span<const std::size_t> offsets(chunk.offsets.data() + begin, word.size());
    for (std::size_t start = 0;;)
    {
        std::size_t hyphen = word.find('-', start);
        std::size_t stop = hyphen == std::string_view::npos ? word.size() : hyphen;
        std::string_view part = word.substr(start, stop - start);
        if (!part.empty())
            checkWord(c, part, offsets.subspan(start, stop - start));
        if (hyphen == std::string_view::npos)
            break;
        start = hyphen + 1;
    }
}
} // namespace

void addWordList(std::string_view text, WordSet& set)
{
    std::vector<std::string_view> lines = splitLines(text);
    std::size_t first = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (trim(lines[i]) == "---") {
            first = i + 1;
            break;
        }
    }
    for (std::size_t i = first; i < lines.size(); ++i) {
        std::string_view word = trim(lines[i]);
        if (!word.empty() && word[0] != '#')
            set.insert(lowered(word));
    }
}

std::expected<void, std::string> addIdentifiers(std::string_view source, WordSet& set)
{
    auto comments = findComments(source);
    if (!comments)
        return std::unexpected(comments.error());
    auto addFromCode = [&](std::string_view code)
    {
        for (std::size_t i = 0; i < code.size();)
        {
            if (!isLetter(code[i]) && code[i] != '_')
            {
                ++i;
                continue;
            }
            std::size_t j = i;
            while (j < code.size() && (isLetter(code[j]) || code[j] == '_' || (code[j] >= '0' && code[j] <= '9')))
                ++j;
            std::string_view identifier = code.substr(i, j - i);
            set.insert(lowered(identifier));
            for (std::size_t p = 0; p < identifier.size();)
            {
                if (!isLetter(identifier[p]))
                {
                    ++p;
                    continue;
                }
                std::size_t q = p + 1;
                while (q < identifier.size() && isLetter(identifier[q]) && !startsCamelPart(identifier, q))
                    ++q;
                if (q - p >= 3)
                    set.insert(lowered(identifier.substr(p, q - p)));
                p = q;
            }
            i = j;
        }
    };
    std::size_t codeBegin = 0;
    for (const Comment& comment : *comments)
    {
        addFromCode(source.substr(codeBegin, comment.begin - codeBegin));
        codeBegin = comment.end;
    }
    addFromCode(source.substr(codeBegin));
    return {};
}

bool isKnownWord(const Dictionary& dictionary, std::string_view word)
{
    if (word.empty())
        return false;
    if (dictionary.listed.contains(word) || dictionary.added.contains(word))
        return true;
    // A possessive or a 'd (calloc'd) is spelled right when its word is.
    if (word.ends_with("'s") || word.ends_with("'d"))
        return isKnownWord(dictionary, word.substr(0, word.size() - 2));
    if (word.ends_with("s'"))
        return isKnownWord(dictionary, word.substr(0, word.size() - 1));
    if (word.find('\'') != std::string_view::npos)
        return false; // other contractions are in the list or misspelled
    // No prefix rule (un+X, re+X, co+X): measured on 2026-09-10 against SCOWL's list, it let 69 of
    // Wikipedia's 4,304 common misspellings through (recomend = re+co+mend, untill = un+till, destory
    // = de+story) and 388 of Birkbeck's 33,030, for 73 word uses it made known in Crucible,
    // Performance, ClearView and noema; words.txt lists those words instead.
    return isRuleInflection(dictionary, word);
}

std::expected<std::vector<Misspelling>, std::string> spellCheckSource(const Dictionary& dictionary, std::string_view source,
                                                                      SpellCounts& counts)
{
    auto comments = findComments(source);
    if (!comments)
        return std::unexpected(comments.error());

    Checking c{dictionary, counts, {}};
    for (const Comment& comment : *comments)
    {
        std::size_t begin = comment.begin + 2; // after the // or /*
        std::size_t end = comment.kind == CommentKind::block ? comment.end - 2 : comment.end;
        Chunk chunk;
        auto flush = [&]
        {
            if (!chunk.text.empty())
                checkChunk(c, chunk);
            chunk.text.clear();
            chunk.offsets.clear();
        };
        for (std::size_t i = begin; i < end;)
        {
            unsigned char byte = static_cast<unsigned char>(source[i]);
            if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' || byte == '\f' || byte == '\v')
            {
                flush();
                ++i;
            }
            else if (byte < 0x80)
            {
                chunk.text += source[i];
                chunk.offsets.push_back(i);
                ++i;
            }
            else if (source.substr(i, 3) == "\xE2\x80\x99")
            {
                chunk.text += '\'';
                chunk.offsets.push_back(i);
                i += 3;
            }
            else
            {
                flush();
                ++i;
                while (i < end && (static_cast<unsigned char>(source[i]) & 0xC0) == 0x80)
                    ++i;
            }
        }
        flush();
    }

    std::vector<Misspelling> found;
    std::size_t at = 0;
    int line = 1;
    int column = 1;
    for (auto& [offset, word] : c.unknown)
    {
        for (; at < offset; ++at)
        {
            if (source[at] == '\n')
            {
                ++line;
                column = 1;
            }
            else if ((static_cast<unsigned char>(source[at]) & 0xC0) != 0x80)
                ++column;
        }
        found.push_back(Misspelling{line, column, std::move(word)});
    }
    return found;
}

int spellFiles(std::span<const FormatTarget> targets, Sink out, Sink err)
{
    Dictionary dictionary;
    addWordList(std::string_view(englishWordsText, englishWordsSize), dictionary.listed);
    addWordList(std::string_view(addedWordsText, addedWordsSize), dictionary.added);

    // Every file's identifiers join the dictionary before any file is checked, so a name defined in
    // one file is known in the comments of another.
    struct Loaded
    {
        std::string path;
        std::string text;
        std::vector<LineRange> ranges;
    };
    std::vector<Loaded> loaded;
    int errors = 0;
    auto fail = [&](const std::string& message)
    {
        say(err, "forge spell: " + message + "\n");
        ++errors;
    };
    for (const FormatTarget& target : targets)
    {
        auto bytes = readFile(target.path);
        if (!bytes)
        {
            fail(bytes.error());
            continue;
        }
        auto decoded = decodeSource(*bytes);
        if (!decoded)
        {
            fail(target.path + ": " + decoded.error());
            continue;
        }
        std::string base;
        if (!target.base.empty())
        {
            auto decodedBase = decodeSource(target.base);
            if (!decodedBase)
            {
                fail(target.path + ": HEAD version: " + decodedBase.error());
                continue;
            }
            base = std::move(decodedBase->text);
        }
        auto identifiers = addIdentifiers(decoded->text, dictionary.added);
        if (!identifiers)
        {
            fail(target.path + ": " + identifiers.error());
            continue;
        }
        std::vector<LineRange> ranges = changedLines(base, decoded->text);
        loaded.push_back(Loaded{target.path, std::move(decoded->text), std::move(ranges)});
    }

    SpellCounts counts;
    int unknown = 0;
    for (const Loaded& file : loaded)
    {
        auto found = spellCheckSource(dictionary, file.text, counts);
        if (!found)
        {
            fail(file.path + ": " + found.error());
            continue;
        }
        for (const Misspelling& m : *found)
        {
            auto inRange = [&](const LineRange& r) { return m.line >= r.first && m.line <= r.last; };
            if (std::none_of(file.ranges.begin(), file.ranges.end(), inRange))
                continue;
            ++unknown;
            say(out, file.path + ":" + std::to_string(m.line) + ":" + std::to_string(m.column) + ": " + m.word + "\n");
        }
    }
    say(err, "forge spell: " + std::to_string(loaded.size()) + " files, " + std::to_string(counts.checked) +
                 " words checked, " + std::to_string(counts.skipped) + " skipped as code, " + std::to_string(unknown) +
                 " unknown, " + std::to_string(errors) + " errors\n");
    return unknown == 0 && errors == 0 ? 0 : 1;
}
