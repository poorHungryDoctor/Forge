// forge similar --source: duplicate code found on the parser's trees. Units from the trees, the
// shape alphabet as far as the parser gives it today and the exact alphabet (spellings), winnowed
// windows in an inverted index (bodies equal up to renaming collapsed first), anchors under one
// renaming with containment each way, groups around a medoid, each copy's kind against it, and a
// fixed ranking.
// Not yet: resolved names and types, the other search signals, the local mapping under edits.

#include "forge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <thread>
#include <unordered_map>

namespace {

// Windows of 12 shape tokens, winnowed over 5 windows: any run of 12 + 5 - 1 = 16 equal tokens
// shares a fingerprint, so a pasted run of 16 tokens is never missed by the search.
constexpr std::size_t windowTokens = 12;
constexpr std::size_t winnowWindows = 5;
// Compound statements are units of their own from 20 tokens up to 85% of the block they lie in: a
// smaller block is found through its enclosing unit's anchors, and a larger one is that unit again.
constexpr std::size_t blockTokensMinimum = 20;
// The fewest statements a copy has to rank with production findings: readers of the top 20 on six
// repositories marked copies of two to three statements (an idiom, a loop's head) arguable in every
// round, and a call that replaces a copy is itself a statement.
constexpr std::size_t statementsBar = 4;
constexpr double blockShareMaximum = 0.85;
// A pair passes refinement when its anchors cover half of the smaller enclosing unit on either
// side, or when they hold 30 tokens or more. Both values were fixed before any result was scored:
// 30 is the minimum run the token-run matcher `forge similar --source` had before this engine
// replaced it reported, one half the plainest reading of "contained". The same 30 is the saving
// below which a group goes to the small lanes.
constexpr double containmentBar = 0.5;
constexpr std::size_t anchoredTokensBar = 30;
// Two statements pair as one written twice, edited, when their longest common subsequence of tokens
// (equal in shape, any two names equal) covers containmentBar of the longer: the same "half" as
// above. A statement longer than 512 tokens is not paired: the table of that subsequence is
// quadratic, and 512 squared bounds one pairing to some 262,000 steps (statements that long are
// initialiser tables, not code to grow a copy over).
constexpr std::size_t statementPairTokens = 512;
// How many of the places after it, in the postings' order (class, then position), one place of a
// fingerprint pairs with, so that the pairs are at most postingReach times the postings. Pairing
// each with all of them made one generated body, a fingerprint 41,356 times in it, hold 1.2e9 pairs
// (40 GB). Measured at --jobs 10 against all pairs, top 20 unchanged of 20 and seconds: 1024 left
// `libgit2` at 34.0 s against 62.4; 256 took it to 15.6 s (`mfem` 23.2 to 14.3, `eigen` 10.8 to
// 8.0) and kept 19 or 20 of the top 20 on seven trees and every label; 64 kept 18 on Forge and
// `mfem`.
constexpr std::size_t postingReach = 256;
// Growing copies into the edited whole (growStatements); false only to measure what it does.
constexpr bool growCopies = true;
// Keeping a folded group's copies the larger group does not hold; false only to measure it.
constexpr bool trimFolded = true;
// What a call that replaces a copy costs, in tokens, before its arguments: `name ( ) ;`.
constexpr std::size_t callTokens = 4;
// The head of a file read for a generator's mark: the marks stand in a file's first comment.
constexpr std::size_t generatedMarkBytes = 2048;

constexpr std::uint32_t none32 = 0xFFFFFFFFu;

// The tag in the top byte of a shape symbol.
constexpr std::uint64_t tagName = 0;
constexpr std::uint64_t tagKeyword = 1;
constexpr std::uint64_t tagPunctuator = 2;
constexpr std::uint64_t tagLiteral = 3;
constexpr std::uint64_t tagOther = 4;
constexpr std::uint64_t tagCall = 5; // a macro call that expanded to nothing

std::uint64_t symbol(std::uint64_t tag, std::uint64_t value)
{
    return tag << 56 | value;
}

bool isName(std::uint64_t shape)
{
    return shape >> 56 == tagName;
}

// Sorts items by a key of `bytes` bytes, the least significant first (a radix sort, stable):
// byteOf(item, d) is the key's byte d. A byte that is the same in every item is skipped, so small
// positions cost few passes. Sorting tiny-differentiable-simulator's 40 million pairs of one
// generated body took a comparison sort 4.3 s. buffer: the caller's, kept between calls so a sort
// allocates only when items outgrow it; items and buffer may come back swapped.
template <int bytes, typename T, typename ByteOf>
void radixSort(std::vector<T>& items, std::vector<T>& buffer, ByteOf byteOf)
{
    std::array<std::array<std::size_t, 256>, bytes> counts{};
    for (const T& item : items)
        for (int d = 0; d < bytes; ++d)
            ++counts[static_cast<std::size_t>(d)][byteOf(item, d)];
    for (int d = 0; d < bytes; ++d) {
        auto& count = counts[static_cast<std::size_t>(d)];
        if (std::ranges::find(count, items.size()) != count.end())
            continue;
        buffer.resize(items.size());
        std::size_t start = 0;
        for (std::size_t& slot : count)
            start += std::exchange(slot, start);
        for (const T& item : items)
            buffer[count[byteOf(item, d)]++] = item;
        items.swap(buffer);
    }
}

// One step of a 64-bit hash over symbols.
std::uint64_t mix(std::uint64_t hash, std::uint64_t value)
{
    return splitmix64(std::rotl(hash, 5) ^ value);
}

// text with value appended in decimal.
void appendCount(std::string& text, std::size_t value)
{
    char digits[24];
    const auto [end, error] = std::to_chars(digits, digits + sizeof(digits), value);
    text.append(digits, end);
}

// What a file is to the matcher: the repository's own code, its test code, an example program,
// another project's code by its head comment (credited: matched, in a lane of its own), or code it
// does not match by default: vendored (a copy of another project, by its directory) or generated (a
// generator's mark in its head, or a generator's file name).
enum class FileKind : std::uint8_t { own,
                                     test,
                                     example,
                                     vendored,
                                     generated,
                                     credited };

// The comments of head (a file's first bytes), lowered, a line at a time with the line's number
// from 1; string and character literals are skipped.
std::vector<std::pair<std::uint32_t, std::string>> commentLines(std::string_view head)
{
    std::vector<std::pair<std::uint32_t, std::string>> lines;
    std::uint32_t line = 1;
    auto add = [&](char c) {
        if (lines.empty() || lines.back().first != line)
            lines.emplace_back(line, std::string());
        lines.back().second += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    };
    for (std::size_t i = 0; i < head.size(); ++i) {
        const char c = head[i];
        if (c == '\n') {
            ++line;
        } else if (c == '"' || c == '\'') {
            for (++i; i < head.size() && head[i] != c && head[i] != '\n'; ++i)
                i += head[i] == '\\';
            line += i < head.size() && head[i] == '\n';
        } else if (c == '/' && i + 1 < head.size() && head[i + 1] == '/') {
            for (i += 2; i < head.size() && head[i] != '\n'; ++i)
                add(head[i]);
            ++line;
        } else if (c == '/' && i + 1 < head.size() && head[i + 1] == '*') {
            for (i += 2; i < head.size() && !(head[i] == '*' && i + 1 < head.size() && head[i + 1] == '/'); ++i)
                if (head[i] == '\n')
                    ++line;
                else
                    add(head[i]);
            ++i;
        }
    }
    return lines;
}

// Whether a comment near a copy, text (lowered, its lines joined by spaces), admits that the code
// is copied: "copied from", "is a copy of", "are copies of", "duplicated from", "duplicated in",
// "duplicate of", "same code as", "in sync with", "kept in sync", or "keep" with "in sync" ending
// within 45 characters of its start. Not "copy of" or "must match" alone: on the development trees
// (Forge, folly, imgui, sqlite, `micropython`, AMReX) they mostly describe what code does ("returns
// a copy of").
bool admitsCopy(std::string_view text)
{
    for (const std::string_view phrase :
         { "copied from", "is a copy of", "are copies of", "duplicated from", "duplicated in", "duplicate of", "same code as", "in sync with", "kept in sync" })
        if (text.find(phrase) != std::string_view::npos)
            return true;
    for (std::size_t at = text.find("keep "); at != std::string_view::npos; at = text.find("keep ", at + 1))
        if (text.substr(at, 45).find(" in sync") != std::string_view::npos)
            return true;
    return false;
}

// Whether the comments of head (a file's first bytes) mark the file as a generator's output. Only
// comments count, never string literals (a generator's own source holds its banner as a string),
// and only a mark that names this file: `@generated`; "do not edit" unless its next word names
// another file (a comment saying a header it includes is generated); "this file", "this is the",
// "this is an", "this machine" or "this code" followed by "generated" on its line with only words
// about the file between (is, was, been, auto, machine and the like); and "generated by" or "made
// by gnu bison" only on the first three lines, where a generator writes its banner. On the sqlite
// tree the looser rule (any of these phrases anywhere in the first 2 KB) marked 13 files, of which
// 3 were generated; prose about other files' output made up the other 10.
bool markedGenerated(std::string_view head)
{
    const std::vector<std::pair<std::uint32_t, std::string>> lines = commentLines(head);
    for (const auto& [number, comment] : lines) {
        if (comment.find("@generated") != std::string::npos)
            return true;
        for (std::size_t at = comment.find("do not edit"); at != std::string::npos; at = comment.find("do not edit", at + 1)) {
            std::size_t word = at + 11;
            while (word < comment.size() && comment[word] == ' ')
                ++word;
            std::size_t end = word;
            while (end < comment.size() && comment[end] != ' ')
                ++end;
            const std::string_view next(comment.data() + word, end - word);
            const std::size_t dot = next.find('.');
            if (dot == std::string_view::npos || dot + 1 >= next.size()) // no file name: "this file", "!", "it."
                return true;
        }
        for (std::string_view self : { "this file", "this is the", "this is an", "this machine", "this code" }) {
            const std::size_t at = comment.find(self);
            const std::size_t mark = at == std::string::npos ? at : comment.find("generated", at + self.size());
            if (mark == std::string::npos)
                continue;
            // Only words that keep the phrase about the file itself may stand between: "this file
            // is auto-generated", not "the test vectors in this file were generated".
            bool aboutTheFile = true;
            std::size_t word = at + self.size();
            while (word < mark && aboutTheFile) {
                std::size_t end = word;
                while (end < mark && comment[end] != ' ' && comment[end] != '-')
                    ++end;
                const std::string_view between(comment.data() + word, end - word);
                aboutTheFile = between.empty();
                for (std::string_view allowed : { "is", "was", "has", "been", "the", "an", "a", "auto", "automatically", "machine", "file", "code", "contains" })
                    aboutTheFile = aboutTheFile || between == allowed;
                word = end + 1;
            }
            if (aboutTheFile)
                return true;
        }
        if (number <= 3 && (comment.find("generated by") != std::string::npos || comment.find("made by gnu bison") != std::string::npos))
            return true;
    }
    return false;
}

// Whether the comments of head say the file is someone else's: a line with "this is" or "this file
// is", then "version of", "copy of", "taken from" or "imported from" followed by a C or C++ file's
// name other than the file's own (name, as lowered). On imgui, `imstb_truetype.h` opens "This is a
// slightly modified version of stb_truetype.h 1.27": that library's own repetition took three of
// its top 20 groups.
bool markedCopied(std::string_view head, std::string_view name)
{
    for (const auto& [number, comment] : commentLines(head))
        for (std::string_view phrase : { "version of ", "copy of ", "taken from ", "imported from " })
            for (std::size_t at = comment.find(phrase); at != std::string::npos; at = comment.find(phrase, at + 1)) {
                const std::size_t self = std::min(comment.find("this is "), comment.find("this file is "));
                if (self == std::string::npos || self > at)
                    continue;
                std::size_t end = at + phrase.size();
                while (end < comment.size() && comment[end] != ' ' && comment[end] != ',' && comment[end] != ':')
                    ++end;
                std::string_view file(comment.data() + at + phrase.size(), end - at - phrase.size());
                while (file.ends_with('.'))
                    file.remove_suffix(1);
                if (const std::size_t slash = file.rfind('/'); slash != std::string_view::npos)
                    file.remove_prefix(slash + 1);
                const std::size_t dot = file.rfind('.');
                if (dot == std::string_view::npos || dot == 0 || file == name)
                    continue;
                const std::string_view extension = file.substr(dot + 1);
                for (std::string_view source : { "h", "c", "hpp", "cpp", "cc", "hh", "cxx", "hxx", "inl" })
                    if (extension == source)
                        return true;
            }
    return false;
}

// The submodules a repository's `.gitmodules` declares (their `path =` values), at the top named by
// root (absolute, ending in '/'); none when it has none.
std::vector<std::string> submodulesOf(std::string_view root)
{
    std::vector<std::string> result;
    const auto text = readFile(std::string(root) + ".gitmodules");
    if (!text)
        return result;
    for (std::string_view line : splitLines(*text)) {
        line = trim(line);
        if (!line.starts_with("path"))
            continue;
        line = trim(line.substr(4));
        if (!line.starts_with('='))
            continue;
        line = trim(line.substr(1));
        while (line.ends_with('/'))
            line.remove_suffix(1);
        if (!line.empty())
            result.emplace_back(line);
    }
    return result;
}

// The words of text that can name a project: lowered runs of letters, digits and '+' of three
// characters or more holding a letter, less the words that describe rather than name ("the
// library", "source code", "open source").
std::vector<std::string> nameWords(std::string_view text)
{
    std::vector<std::string> words;
    std::string word;
    auto end = [&] {
        constexpr std::string_view generic[] = { "the", "project", "library", "libraries", "version", "file", "files", "source", "code", "software",
                                                 "package", "distribution", "and", "for", "open", "lib", "src", "stack", "module", "api" };
        if (word.size() >= 3 && std::ranges::any_of(word, [](char c) { return c >= 'a' && c <= 'z'; }) && std::ranges::find(generic, word) == std::end(generic))
            words.push_back(word);
        word.clear();
    };
    for (const char c : text) {
        const char l = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        if ((l >= 'a' && l <= 'z') || (l >= '0' && l <= '9') || l == '+')
            word += l;
        else
            end();
    }
    end();
    return words;
}

// Whether a project's name names the repository: a word of one lies inside a word of the other
// ("clap-wrappers" and a folder `clap-wrapper`, `eigen` and `libeigen`). repository: the name words
// of the folder at the repository's top.
bool namesRepository(std::string_view name, std::span<const std::string> repository)
{
    for (const std::string& a : nameWords(name))
        for (const std::string& b : repository)
            if (a.find(b) != std::string::npos || b.find(a) != std::string::npos)
                return true;
    return false;
}

// A head comment's credit of a file to another project: which mark, and the project's first name
// word for the "part of" and version marks (empty for the others).
struct Credit {
    std::string_view mark;
    std::string project;
};

// What the comments of head (a file's first generatedMarkBytes) say of the file's origin, for
// creditedFiles. name: the file's own name, lowered; held: every file name the repository holds,
// lowered; repository: the name words of its top folder. holder: set to the head's copyright holder
// when the head has a license header (a copyright line with a year, and license words), else left
// empty. Returns the first of these marks that holds:
// - origin: a line with "taken from", "copied from", "imported from", "adapted from", "ported
//   from", "borrowed from", "derived from", "originally from", "obtained from", "extracted from" or
//   "origin:", then on that line a URL or a C or C++ file's name the repository does not hold.
//   "based on" is not one: on the 44 corpus trees it added 40 files, 19 of them sundials' own
//   solvers and examples "based on" older files of sundials since renamed.
// - part of: "file is part of X" or "license agreement for X", X up to five words before a stop,
//   not naming the repository (OpenCV's "This file is part of OpenCV project.").
// - version: the first comment line a banner "X vN.N" or "X version N.N", X one to three words not
//   a license's, not naming the repository (`stb_truetype.h - v1.26`, "CLI11: Version 1.9.0"). Only
//   the first line: further down, "changes from v3.0.0" and "for `mqtt` v5.0" are prose.
std::optional<Credit> headCredit(std::string_view head, std::string_view name, const std::unordered_set<std::string>& held,
                                 std::span<const std::string> repository, std::string& holder)
{
    std::vector<std::pair<std::uint32_t, std::string>> lines = commentLines(head);
    std::erase_if(lines, [](const auto& line) { return trim(line.second).empty(); });
    std::string joined;
    for (const auto& [number, text] : lines)
        joined.append(joined.empty() ? "" : " ").append(trim(text));
    auto isWord = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; };
    // The C or C++ file names in text that the repository does not hold.
    auto foreignFile = [&](std::string_view text) {
        for (std::size_t dot = text.find('.'); dot != std::string_view::npos; dot = text.find('.', dot + 1)) {
            std::size_t start = dot;
            while (start > 0 && isWord(text[start - 1]))
                --start;
            std::size_t end = dot + 1;
            while (end < text.size() && text[end] >= 'a' && text[end] <= 'z')
                ++end;
            if (start == dot || (end < text.size() && isWord(text[end])))
                continue;
            const std::string_view file = text.substr(start, end - start);
            if (hasSourceExtension(file) && file != name && !held.contains(std::string(file)))
                return true;
        }
        return false;
    };
    std::optional<Credit> credit;
    for (const auto& [number, text] : lines) {
        for (std::string_view phrase : { "taken from", "copied from", "imported from", "adapted from", "ported from", "borrowed from", "derived from",
                                         "originally from", "obtained from", "extracted from", "origin:" }) {
            const std::size_t at = text.find(phrase);
            if (at == std::string::npos)
                continue;
            const std::string_view rest = std::string_view(text).substr(at + phrase.size());
            if (rest.find("http://") != std::string_view::npos || rest.find("https://") != std::string_view::npos || rest.find("www.") != std::string_view::npos ||
                foreignFile(rest)) {
                credit = Credit{ "origin", {} };
                break;
            }
        }
        if (credit)
            break;
    }
    // "part of": the first phrase whose X ends at a stop within five words.
    for (std::size_t at = 0; !credit && at < joined.size();) {
        std::size_t found = std::string::npos;
        std::size_t length = 0;
        for (std::string_view phrase : { "file is part of ", "license agreement for " })
            if (const std::size_t p = joined.find(phrase, at); p < found) {
                found = p;
                length = phrase.size();
            }
        if (found == std::string::npos)
            break;
        at = found + 1;
        if (found > 0 && isWord(joined[found - 1]))
            continue;
        std::size_t k = found + length;
        if (std::string_view(joined).substr(k).starts_with("the "))
            k += 4;
        const std::size_t from = k;
        auto stop = [](char c) { return c == '.' || c == ',' || c == ';' || c == ':' || c == '('; };
        for (int words = 0; words < 5; ++words) {
            const std::size_t start = k;
            while (k < joined.size() && joined[k] != ' ' && joined[k] != '\t' && !stop(joined[k]) && joined[k] != ')')
                ++k;
            if (k == start)
                break;
            if (k < joined.size() && joined[k] == ' ')
                ++k;
            if (k == joined.size() || stop(joined[k])) {
                const std::string_view project = std::string_view(joined).substr(from, k - from);
                const std::vector<std::string> words = nameWords(project);
                if (!words.empty() && !namesRepository(project, repository))
                    credit = Credit{ "part of", words[0] };
                break;
            }
        }
    }
    if (!credit && !lines.empty()) {
        const std::string_view first = lines[0].second;
        std::size_t k = first.find_first_not_of(" \t*/!#=-");
        const std::size_t from = k;
        auto digitsDotDigit = [&](std::size_t p) {
            const std::size_t dot = first.find_first_not_of("0123456789", p);
            return dot != p && dot != std::string_view::npos && first[dot] == '.' && dot + 1 < first.size() && first[dot + 1] >= '0' && first[dot + 1] <= '9';
        };
        for (int words = 0; words < 3 && k != std::string_view::npos && k < first.size() && first[k] >= 'a' && first[k] <= 'z'; ++words) {
            while (k < first.size() && (isWord(first[k]) || first[k] == '.' || first[k] == '+') && first[k] != '-')
                ++k;
            const std::size_t wordEnd = k;
            while (k < first.size() && (first[k] == ' ' || first[k] == '\t' || first[k] == ',' || first[k] == ':' || first[k] == '-'))
                ++k;
            if (k == wordEnd)
                break;
            std::size_t version = std::string_view::npos;
            if (first.substr(k).starts_with("version")) {
                version = k + 7;
                while (version < first.size() && (first[version] == ' ' || first[version] == '\t'))
                    ++version;
            } else if (first.substr(k).starts_with("v")) {
                version = k + 1;
            }
            if (version != std::string_view::npos && digitsDotDigit(version)) {
                const std::string_view project = first.substr(from, wordEnd - from);
                const std::vector<std::string> names = nameWords(project);
                if (project.find("licen") == std::string_view::npos && !names.empty() && !namesRepository(project, repository))
                    credit = Credit{ "version", names[0] };
                break;
            }
        }
    }
    // The license header's holder: the first copyright line with a year, cut at the first stop,
    // "and", "all rights reserved", an address or a URL, its first three words.
    holder.clear();
    bool licensed = false;
    for (std::string_view words : { "licen", "public domain", "redistribution and use", "permission is hereby granted", "permission to use" })
        licensed = licensed || joined.find(words) != std::string::npos;
    for (std::size_t line = 0; licensed && line < lines.size(); ++line) {
        const std::string_view text = lines[line].second;
        const std::size_t at = text.find("copyright");
        if (at == std::string_view::npos)
            continue;
        std::size_t k = at + 9;
        auto skip = [&](std::string_view what) {
            if (!text.substr(k).starts_with(what))
                return false;
            k += what.size();
            return true;
        };
        while (k < text.size() && (text[k] == ' ' || text[k] == '\t'))
            ++k;
        skip("(c)") || skip("\xC2\xA9") || skip("\xA9");
        bool year = false;
        for (bool more = true; more;) {
            more = false;
            if (k + 4 <= text.size() && std::all_of(text.begin() + k, text.begin() + k + 4, [](char c) { return c >= '0' && c <= '9'; }) &&
                (k + 4 == text.size() || !(text[k + 4] >= '0' && text[k + 4] <= '9'))) {
                k += 4;
                year = more = true;
            } else if (skip("present") || skip("\xE2\x80\x93") || skip("-") || skip(",") || skip(" ") || skip("\t")) {
                more = true;
            }
        }
        if (!year)
            continue;
        skip("by ");
        std::string_view rest = text.substr(k);
        for (std::string_view cut : { "all rights reserved", "<", "(", ",", ".", "http:", "https:", "email" })
            rest = rest.substr(0, rest.find(cut));
        for (std::size_t a = rest.find("and"); a != std::string_view::npos; a = rest.find("and", a + 1))
            if ((a == 0 || !(rest[a - 1] >= 'a' && rest[a - 1] <= 'z')) && (a + 3 == rest.size() || !(rest[a + 3] >= 'a' && rest[a + 3] <= 'z'))) {
                rest = rest.substr(0, a);
                break;
            }
        int words = 0;
        for (std::size_t i = 0; i < rest.size() && words < 3;) {
            while (i < rest.size() && !(rest[i] >= 'a' && rest[i] <= 'z'))
                ++i;
            const std::size_t start = i;
            while (i < rest.size() && rest[i] >= 'a' && rest[i] <= 'z')
                ++i;
            if (i > start) {
                holder.append(holder.empty() ? "" : " ").append(rest.substr(start, i - start));
                ++words;
            }
        }
        break;
    }
    return credit;
}

// The files of listing (paths below the repository's top, which root names, ending in '/') whose
// head comments credit them to another project, each with its mark (sorted by path): vendored
// code that no directory name gives away. Measured before it was built, on 44 trees of a corpus:
// every mark also marks files a tree's own project wrote (the root finders of `gsl` under their
// contributors' copyright, the fuzz tests of `fmt`, sqlite's "this file is part of the test
// program threadtest3"), so a credited file is matched, in the lane below production, not left
// out. The marks of one file are headCredit's; two more need the whole listing:
// - holder: a license header whose holder heads two or more files, all in one directory below the
//   top in which no file's header names another holder, the holder named neither in the top's
//   license file nor as the repository (the `Xsens` SDK in `ConSLAM`, `nihstro` in `mikage-dev`).
// - named: every file under a directory named as the project (trailing digits aside: opencv2 for
//   OpenCV) that two or more files under it credit by "part of" or version: OpenCV's headers that
//   carry only FLANN's or no license.
std::vector<std::pair<std::string, std::string_view>> creditedFiles(std::string_view root, std::span<const std::string> listing)
{
    const std::size_t slash = root.substr(0, root.size() - 1).rfind('/');
    const std::vector<std::string> repository = nameWords(root.substr(slash == std::string_view::npos ? 0 : slash + 1));
    auto lastName = [](std::string_view path) { return lowered(path.substr(path.rfind('/') + 1)); };
    std::unordered_set<std::string> held;
    for (const std::string& path : listing)
        held.insert(lastName(path));
    std::string license;
    {
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(pathFromUtf8(root), error)) {
            const std::string file = pathToUtf8(entry.path().filename());
            const std::string lower = lowered(file);
            if (lower.starts_with("license") || lower.starts_with("licence") || lower.starts_with("copying") || lower.starts_with("copyright"))
                if (const auto text = readFile(std::string(root) + file))
                    license += lowered(std::string_view(*text).substr(0, 20000));
        }
    }
    std::map<std::string, std::string_view> marked;
    std::vector<std::string> holders(listing.size());
    std::map<std::string, std::vector<std::size_t>> credits; // project word: the files naming it
    std::string holder;
    for (std::size_t f = 0; f < listing.size(); ++f) {
        const auto text = readFile(std::string(root) + listing[f]);
        if (!text)
            continue;
        const std::optional<Credit> credit = headCredit(std::string_view(*text).substr(0, generatedMarkBytes), lastName(listing[f]), held, repository, holder);
        holders[f] = holder;
        if (!credit)
            continue;
        marked.emplace(listing[f], credit->mark);
        if (!credit->project.empty())
            credits[credit->project].push_back(f);
    }
    auto directoryOf = [](std::string_view path) { return path.substr(0, path.rfind('/') + 1); };
    std::map<std::string, std::vector<std::size_t>> byHolder;
    for (std::size_t f = 0; f < listing.size(); ++f)
        if (!holders[f].empty())
            byHolder[holders[f]].push_back(f);
    for (const auto& [key, files] : byHolder) {
        if (files.size() < 2 || license.find(key) != std::string::npos || namesRepository(key, repository))
            continue;
        std::string_view common = directoryOf(listing[files[0]]);
        for (const std::size_t f : files)
            while (!listing[f].starts_with(common))
                common = directoryOf(common.substr(0, common.size() - 1));
        if (common.empty())
            continue;
        bool alone = true;
        for (std::size_t f = 0; f < listing.size() && alone; ++f)
            alone = holders[f].empty() || holders[f] == key || !listing[f].starts_with(common);
        if (alone)
            for (const std::size_t f : files)
                marked.emplace(listing[f], "holder");
    }
    // A directory's name as a project's: lowered letters and digits, trailing digits dropped.
    auto stem = [](std::string_view name) {
        std::string result;
        for (const char c : lowered(name))
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
                result += c;
        while (!result.empty() && result.back() >= '0' && result.back() <= '9')
            result.pop_back();
        return result;
    };
    for (const auto& [project, files] : credits) {
        const std::string name = stem(project);
        if (name.size() < 3)
            continue;
        std::map<std::string, std::size_t> under; // a directory named so: the files naming it under it
        for (const std::size_t f : files)
            for (std::size_t start = 0, end = listing[f].find('/'); end != std::string::npos; start = end + 1, end = listing[f].find('/', start))
                if (stem(std::string_view(listing[f]).substr(start, end - start)) == name) {
                    ++under[listing[f].substr(0, end + 1)];
                    break;
                }
        for (const auto& [directory, count] : under)
            if (count >= 2)
                for (const std::string& path : listing)
                    if (path.starts_with(directory))
                        marked.emplace(path, "named");
    }
    return { marked.begin(), marked.end() };
}

// Whether code of this kind is set aside from production code: tests, example programs and code
// credited to another project.
bool aside(FileKind kind)
{
    return kind == FileKind::test || kind == FileKind::example || kind == FileKind::credited;
}

FileKind fileKindOf(std::string_view shown, std::string_view text, std::span<const std::string> submodules)
{
    for (const std::string& submodule : submodules)
        if (shown.size() > submodule.size() && shown.starts_with(submodule) && shown[submodule.size()] == '/')
            return FileKind::vendored;
    const std::string lower = lowered(shown);
    std::size_t start = 0;
    for (std::size_t slash = lower.find('/'); slash != std::string::npos; slash = lower.find('/', start)) {
        const std::string_view segment(lower.data() + start, slash - start);
        for (std::string_view vendored : { "third_party", "thirdparty", "third-party", "3rdparty", "3rd_party", "vendor", "vendored", "external", "extern", "deps", "gtest", "gmock" })
            if (segment == vendored)
                return FileKind::vendored;
        if (segment.starts_with("googletest"))
            return FileKind::vendored;
        start = slash + 1;
    }
    const std::string_view name(lower.data() + start, lower.size() - start);
    if (name.ends_with(".pb.h") || name.ends_with(".pb.cc") || name.find("_generated.") != std::string_view::npos || name.starts_with("moc_"))
        return FileKind::generated;
    if (markedGenerated(text.substr(0, generatedMarkBytes)))
        return FileKind::generated;
    if (markedCopied(text.substr(0, generatedMarkBytes), name))
        return FileKind::vendored;
    // An example program: on imgui, five example programs each holding one copy of the same Vulkan
    // setup took the first five places, and readers judged them deliberate (each is meant to stand
    // alone).
    constexpr std::string_view examples[] = { "examples", "example", "samples", "sample", "demo", "demos", "tutorial", "tutorials" };
    start = 0;
    for (std::size_t slash = lower.find('/'); slash != std::string::npos; slash = lower.find('/', start)) {
        const std::string_view segment(lower.data() + start, slash - start);
        if (std::ranges::find(examples, segment) != std::end(examples))
            return FileKind::example;
        start = slash + 1;
    }
    // Or by its file name: a word of the name's stem is one of those words, the stem split at
    // characters other than letters and digits, between letters and digits, after a lower-case
    // letter followed by a capital, and before the last capital of a run followed by a lower-case
    // letter (imgui's `imgui_demo.cpp`, `VkFFT`'s `sample_0_benchmark_VkFFT_single.cpp`,
    // `TinyAudioExample.cpp`; not `resample.c`). On 44 trees of a corpus it also takes production
    // files named for sampling: `haproxy`'s `src/sample.c` and `include/haproxy/sample.h`, abseil's
    // `sample_recorder.h`, ceres' `function_sample.cc`, `preCICE`'s `Sample.hpp`.
    const std::string_view file = shown.substr(shown.rfind('/') + 1);
    const std::string_view stem = file.substr(0, file.rfind('.'));
    auto kindOf = [](char c) {
        if (c >= 'a' && c <= 'z')
            return 1;
        if (c >= 'A' && c <= 'Z')
            return 2;
        return c >= '0' && c <= '9' ? 3 : 0;
    };
    for (std::size_t i = 0; i < stem.size();) {
        if (kindOf(stem[i]) == 0) {
            ++i;
            continue;
        }
        std::size_t end = i + 1;
        while (end < stem.size()) {
            const int was = kindOf(stem[end - 1]);
            const int is = kindOf(stem[end]);
            const bool letters = was != 3 && is != 3;
            if (is == 0 || (was == 3) != (is == 3) || (letters && was == 1 && is == 2) ||
                (letters && was == 2 && is == 2 && end + 1 < stem.size() && kindOf(stem[end + 1]) == 1))
                break;
            ++end;
        }
        if (std::ranges::find(examples, lowered(stem.substr(i, end - i))) != std::end(examples))
            return FileKind::example;
        i = end;
    }
    return isTestPath(shown, {}) ? FileKind::test : FileKind::own;
}

// What a function is to the intended pairs (intendedPair): a copy or move constructor, a copy or
// move assignment, or an explicit specialisation of a template (or a member of one).
enum class Special : std::uint8_t { none,
                                    constructor,
                                    assignment,
                                    specialisation };

// What a body was read as: a function (or lambda) of the parser's trees, or a unit read from a
// file's text as written (textUnits): a macro definition, a declaration with an initialiser at file
// scope, or an `#if` or `#elif` condition.
enum class Source : std::uint8_t { function,
                                   macro,
                                   declaration,
                                   condition };

// A unit of a body: positions in Body::shape, both included.
struct Unit {
    std::uint32_t first = 0;
    std::uint32_t last = 0;
    std::uint32_t size() const { return last - first + 1; }
};

// A statement of a body in its positions: statement 0 is the whole body. parent: the statement it
// stands in; previous, next: its siblings under that parent, none32 at either end. compound: a
// block in braces. label: a `case` or `default` label with the statement it labels.
struct Statement {
    std::uint32_t first = 0;
    std::uint32_t last = 0;
    std::uint32_t parent = 0;
    std::uint32_t previous = 0;
    std::uint32_t next = 0;
    bool compound = false;
    bool label = false;
    bool chained = false; // an `if` that is the `else` of the `if` it lies in
};

// One function body. path: below the repository's top; pathNumber: its number in Shared::paths.
// offset: where its first token is written, 0 for a fragment (readFragments). unit: the listing
// number of the unit it was read from. kind: its file's. Per token kept (active, standing in the
// function's own file, and one for each macro call there that expanded to nothing): shape, its
// symbol in the shape alphabet (a name's is its spelling's number in Shared::spellings); spelling,
// in the exact alphabet; origin, where it is written (path number and offset: a macro's tokens are
// written in its definition); line. local: per token, a name's number by first appearance in the
// body, none32 for any other token. names: how many distinct names. units: the function first.
// Empty shape for a body left out (kind vendored or generated).
struct Body {
    std::string path;
    std::uint32_t pathNumber = 0;
    std::uint32_t offset = 0;
    std::uint32_t unit = 0;
    FileKind kind = FileKind::own;
    Source source = Source::function; // a unit read from text has no statements and no declaration
    std::vector<std::uint64_t> shape;
    std::vector<std::uint64_t> spelling;
    std::vector<std::uint64_t> origin;
    std::vector<std::uint32_t> line;
    std::vector<std::uint32_t> local;
    std::uint32_t names = 0;
    std::vector<Unit> units;
    std::vector<Statement> statements; // in tree order, parents before their children
    std::uint32_t declaredLine = 0;    // the line its declaration starts on, 0 if not in its file
    std::string declaration;           // its declaration's spellings to the body, each ended by a NUL
    std::uint32_t consts = 0; // `const`s in its declaration, before the body
    bool program = false;     // the function is `main` (or `wmain`, `WinMain`): its file is a program
    std::uint32_t name = none32; // the declared name's spelling number, none32 for none found
    Special special = Special::none; // specialOf's reading of its declaration
    std::uint64_t specialKey = 0;    // a hash of the class or template it pairs on, 0 for none
    // Each run of tokens in an inactive `#if` branch of its own file, and each directive line, with
    // those before the same kept token as one: the position of the kept token after it, and a hash
    // of its spellings.
    std::vector<std::pair<std::uint32_t, std::uint64_t>> inactive;
};

// What the workers that read bodies share, under lock. spellings: every spelling met, numbered once
// for all sessions (a session numbers its own). paths: the number of each path, and kinds, each
// path's kind. claims: for each (path number, offset) of a function or a fragment, the lowest
// listing number of a unit that read it; the body read from that unit is the one kept, whichever
// worker read it first.
struct Shared {
    std::mutex lock;
    // Test only (FORGE_MATCH_HOLD_FIRST_UNIT set, two or more workers): the first listed unit's
    // readings wait until the second's first reading has ended, so that a test sees, in
    // milliseconds, a higher unit read a place before the lowest unit claims it, an order the
    // threads give only when the first unit outlasts the other workers' start (20,000 functions, 11
    // s a run).
    bool holdFirst = false;
    bool secondRead = false;
    std::condition_variable released;
    SourceNames spellings;
    std::uint32_t spellingCount = 0;
    std::unordered_map<std::string, std::uint32_t> paths;
    std::vector<FileKind> kinds;
    std::unordered_map<std::uint64_t, std::uint32_t> claims;
    std::optional<std::vector<std::string>> submodules; // read with the first path
    std::string root;                                   // the repository's top, ending in '/', read with it
    std::vector<std::string> listing;                   // its C and C++ files below the top, read with it
};

// A macro call in a file's own text that expanded to nothing: where it stands, its symbol in each
// alphabet, and its number among the unit's calls (`SourceUnit::invocations`).
struct EmptyCall {
    std::uint32_t file = 0;
    std::uint32_t begin = 0;
    std::uint64_t shape = 0;
    std::uint64_t spelling = 0;
    std::uint32_t call = 0;
};

// Which reading of which unit a parsed function is from, never 0: its number + 1, and its pass.
std::uint64_t readingOf(const ParsedFunction& parsed)
{
    return (std::uint64_t{ parsed.number } + 1) << 32 | parsed.pass;
}

// One worker's bodies, its session's spelling and file numbers translated to Shared's (each number
// + 1, 0 for not yet), and the empty calls of the reading it reads (callsOf: readingOf, 0 for none).
struct Worker {
    std::vector<Body> bodies;
    std::vector<std::uint32_t> spellingOf;
    std::vector<std::uint32_t> pathOf;
    std::uint64_t callsOf = 0;
    std::vector<EmptyCall> calls;
    // The explicitly specialised classes of the reading classesOf (readingOf): the token positions
    // of each body's braces, and the class's name.
    std::uint64_t classesOf = 0;
    struct SpecialisedClass {
        std::uint32_t open = 0;
        std::uint32_t close = 0;
        std::string name;
    };
    std::vector<SpecialisedClass> specialised;
};

// The shared number of a session's spelling, through the worker's cache.
std::uint32_t spellingNumber(Shared& shared, Worker& worker, SourceSession& session, std::uint32_t spelling)
{
    if (spelling >= worker.spellingOf.size())
        worker.spellingOf.resize(std::max<std::size_t>(spelling + 1, worker.spellingOf.size() * 2));
    if (worker.spellingOf[spelling] == 0) {
        const std::lock_guard held(shared.lock);
        const std::uint32_t id = shared.spellings.id(session.names().text(spelling));
        shared.spellingCount = std::max(shared.spellingCount, id + 1);
        worker.spellingOf[spelling] = id + 1;
    }
    return worker.spellingOf[spelling] - 1;
}

// A hash of a spelling's text, the same whatever number the spelling was given.
std::uint64_t textHash(std::string_view text)
{
    std::uint64_t hash = 0x9E3779B97F4A7C15ull;
    for (const char c : text)
        hash = mix(hash, static_cast<unsigned char>(c));
    return hash;
}

// A hash of a session's spelling by its text: what a hash formed while bodies are read mixes in,
// since spelling numbers are handed out in the order the workers meet them.
std::uint64_t spellingHash(SourceSession& session, std::uint32_t spelling)
{
    return textHash(session.names().text(spelling));
}

// The shared number of a session's file, through the worker's cache; a new path's kind is read.
std::uint32_t pathNumber(Shared& shared, Worker& worker, SourceSession& session, std::uint32_t file)
{
    if (file >= worker.pathOf.size())
        worker.pathOf.resize(std::max<std::size_t>(file + 1, worker.pathOf.size() * 2));
    if (worker.pathOf[file] == 0) {
        const SourceText text = session.text(file);
        const std::lock_guard held(shared.lock);
        const auto [at, fresh] = shared.paths.try_emplace(std::string(text.path), static_cast<std::uint32_t>(shared.paths.size()));
        const std::string_view shown = session.shown(text.path);
        if (!shared.submodules) {
            const bool below = shown.size() < text.path.size() && text.path.ends_with(shown);
            shared.submodules = below ? submodulesOf(text.path.substr(0, text.path.size() - shown.size())) : std::vector<std::string>();
            if (below)
                shared.root = text.path.substr(0, text.path.size() - shown.size());
            if (const auto sources = session.sources())
                for (const std::string& source : *sources)
                    if (const std::string_view relative = session.shown(source); relative.size() < source.size())
                        shared.listing.emplace_back(relative);
        }
        if (fresh)
            shared.kinds.push_back(fileKindOf(shown, text.text, *shared.submodules));
        worker.pathOf[file] = at->second + 1;
    }
    return worker.pathOf[file] - 1;
}

// The written tokens of file from offset begin up to end.
std::span<const SourceToken> writtenTokens(SourceSession& session, std::uint32_t file, std::uint32_t begin, std::uint32_t end)
{
    const std::span<const SourceToken> tokens = session.text(file).tokens;
    const auto from = std::ranges::lower_bound(tokens, begin, {}, &SourceToken::offset);
    const auto to = std::ranges::lower_bound(from, tokens.end(), end, {}, &SourceToken::offset);
    return { from, to };
}

// Fills worker.specialised for parsed's unit: each class body whose head is `template <>
// struct|class|union Name`, found from each `{` back to the class key, within the head (no `;`,
// `{` or `}` between).
void readSpecialisedClasses(const ParsedFunction& parsed, Worker& worker)
{
    worker.classesOf = readingOf(parsed);
    worker.specialised.clear();
    const SourceUnit& unit = *parsed.unit;
    SourceNames& names = parsed.session->names();
    auto isPunctuator = [&](std::uint32_t i, Punctuator p) { return unit.tokens[i].kind == TokenKind::punctuator && unit.tokens[i].punctuator == p; };
    std::vector<std::uint32_t> active;                         // the positions of the active tokens so far
    std::vector<std::pair<std::uint32_t, std::string>> opened; // each open brace and its class's name if specialised
    for (std::uint32_t i = 0; i < unit.tokens.size(); ++i) {
        if (unit.tokens[i].flags & tokenInactive)
            continue;
        if (isPunctuator(i, Punctuator::leftBrace)) {
            std::string name;
            for (std::size_t k = active.size(); k-- > 0;) {
                const std::uint32_t at = active[k];
                if (isPunctuator(at, Punctuator::semicolon) || isPunctuator(at, Punctuator::leftBrace) || isPunctuator(at, Punctuator::rightBrace))
                    break;
                const std::string_view text = names.text(unit.tokens[at].spelling);
                if (unit.tokens[at].kind != TokenKind::keyword || (text != "struct" && text != "class" && text != "union"))
                    continue;
                if (k >= 3 && k + 1 < active.size() && names.text(unit.tokens[active[k - 3]].spelling) == "template" &&
                    isPunctuator(active[k - 2], Punctuator::less) && isPunctuator(active[k - 1], Punctuator::greater))
                    name = names.text(unit.tokens[active[k + 1]].spelling);
                break;
            }
            opened.emplace_back(i, std::move(name));
        } else if (isPunctuator(i, Punctuator::rightBrace) && !opened.empty()) {
            if (!opened.back().second.empty())
                worker.specialised.push_back({ opened.back().first, i, std::move(opened.back().second) });
            opened.pop_back();
        }
        active.push_back(i);
    }
}

// What a function's declaration makes it for intendedPair, and a hash of the name it pairs on. t:
// the texts of its declaration's tokens, from its first specifier to its body; enclosing: the name
// of the explicitly specialised class it is defined in, or empty.
// - A copy or move constructor, `N(const N&)` or `N(N&&)`, or assignment, `operator=` taking one
//   `const N&` or `N&&` (and, defined outside its class, of class N): its class N.
// - An explicit specialisation: declared after `template <>`; a member defined inside a class
//   declared so; or a member defined outside its class under a scope with template arguments and
//   no template head (`int Limits<float>::clampAll(...)`, which only an explicit specialisation's
//   member can be): the template's name with the member's (Limits::clampAll), arguments left out.
std::pair<Special, std::uint64_t> specialOf(std::span<const std::string_view> t, std::string_view enclosing)
{
    auto hashOf = [](std::string_view kind, std::string_view name) {
        std::uint64_t hash = 0x9E3779B97F4A7C15ull;
        for (const char c : kind)
            hash = mix(hash, static_cast<unsigned char>(c));
        for (const char c : name)
            hash = mix(hash, static_cast<unsigned char>(c));
        return hash | 1;
    };
    auto isName = [](std::string_view s) { return !s.empty() && ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') || s[0] == '_'); };
    const std::size_t p = static_cast<std::size_t>(std::ranges::find(t, std::string_view("(")) - t.begin());
    if (p == t.size())
        return { Special::none, 0 };
    // The `(` to `)` of the parameters, `const` and `volatile` left out.
    std::vector<std::string_view> parameters;
    for (std::size_t k = p + 1, depth = 1; k < t.size(); ++k) {
        if (t[k] == "(")
            ++depth;
        else if (t[k] == ")" && --depth == 0)
            break;
        if (t[k] != "const" && t[k] != "volatile")
            parameters.push_back(t[k]);
    }
    // The parameter's type name, then its template arguments if any (`Box<T>`), then `&` or `&&`.
    std::size_t i = 1;
    if (parameters.size() >= 2 && isName(parameters[0]) && parameters[1] == "<")
        for (std::size_t depth = 0; i < parameters.size(); ++i) {
            if (parameters[i] == "<")
                ++depth;
            else if (parameters[i] == ">" || parameters[i] == ">>")
                depth -= std::min<std::size_t>(depth, parameters[i].size());
            if (depth == 0) {
                ++i;
                break;
            }
        }
    const bool reference = parameters.size() >= 2 && isName(parameters[0]) && i < parameters.size() && (parameters[i] == "&" || parameters[i] == "&&");
    if (reference && (i + 1 == parameters.size() || (i + 2 == parameters.size() && isName(parameters[i + 1])))) {
        // An assignment defined outside its class names the class: `Grid& Grid::operator=`; one
        // from another type (`Grid& Grid::operator=(const Mesh&)`) is no copy assignment.
        const bool ownClass = p < 4 || t[p - 3] != "::" || t[p - 4] == parameters[0];
        if (p >= 2 && t[p - 1] == "=" && t[p - 2] == "operator" && ownClass)
            return { Special::assignment, hashOf("class ", parameters[0]) };
        if (p >= 1 && t[p - 1] == parameters[0])
            return { Special::constructor, hashOf("class ", parameters[0]) };
    }
    // The declared name back from the `(`, template arguments left out: `Limits<float>::clampAll`.
    auto openOf = [&](std::size_t close) {
        std::size_t depth = 0;
        for (std::size_t j = close + 1; j-- > 0;) {
            if (t[j] == ">" || t[j] == ">>")
                depth += t[j].size();
            else if (t[j] == "<" && --depth == 0)
                return j;
        }
        return t.size();
    };
    std::vector<std::string_view> parts;
    bool scopeArguments = false;
    for (std::size_t k = p; k > 0;) {
        std::size_t at = k - 1;
        const bool arguments = t[at] == ">" || t[at] == ">>";
        if (arguments) {
            const std::size_t open = openOf(at);
            if (open == t.size() || open == 0)
                break;
            at = open - 1;
        }
        if (!isName(t[at]))
            break;
        scopeArguments = scopeArguments || (arguments && !parts.empty());
        parts.insert(parts.begin(), t[at]);
        if (at == 0 || t[at - 1] != "::")
            break;
        k = at - 1;
    }
    const bool headless = std::ranges::find(t, std::string_view("template")) == t.end();
    bool explicitHead = false;
    for (std::size_t k = 0; k + 2 < t.size(); ++k)
        explicitHead = explicitHead || (t[k] == "template" && t[k + 1] == "<" && t[k + 2] == ">");
    if (parts.empty() || !(explicitHead || !enclosing.empty() || (scopeArguments && headless)))
        return { Special::none, 0 };
    std::string key(enclosing);
    for (const std::string_view part : parts)
        key.append(key.empty() ? "" : "::").append(part);
    return { Special::specialisation, hashOf("template ", key) };
}

// The unit's macro calls in a file's own text that expanded to nothing, in text order, each as one
// symbol made of the macro's name and its arguments' tokens: in the shape alphabet with names and
// literals by class, in the exact alphabet as spelled. A copy made of debug-only assertions keeps
// its tokens this way.
void readEmptyCalls(const ParsedFunction& parsed, Worker& worker)
{
    worker.callsOf = readingOf(parsed);
    worker.calls.clear();
    const SourceUnit& unit = *parsed.unit;
    SourceSession& session = *parsed.session;
    for (std::size_t c = 1; c < unit.invocations.size(); ++c) {
        const SourceInvocation& call = unit.invocations[c];
        if (call.parent != 0 || call.copyOf != 0 || call.firstToken != call.endToken)
            continue;
        const std::span<const SourceToken> name = writtenTokens(session, call.file, call.begin, call.begin + 1);
        if (name.empty())
            continue;
        const std::uint64_t macro = spellingHash(session, name.front().spelling);
        std::uint64_t shape = mix(tagCall, macro);
        std::uint64_t spelling = shape;
        for (std::uint32_t a = 0; a < call.argumentCount && call.firstArgument + a < unit.arguments.size(); ++a) {
            const SourceArgument& argument = unit.arguments[call.firstArgument + a];
            shape = mix(shape, 0xA);
            spelling = mix(spelling, 0xA);
            if (argument.file != argument.endFile)
                continue;
            for (const SourceToken& token : writtenTokens(session, argument.file, argument.begin, argument.end)) {
                const std::uint64_t written = spellingHash(session, token.spelling);
                spelling = mix(spelling, written);
                shape = mix(shape, token.kind == TokenKind::name ? 0xB : token.kind == TokenKind::literal ? 0xC00 + static_cast<std::uint64_t>(token.literal)
                                                                                                          : written);
            }
        }
        const std::uint64_t value = 0xFFFFFFFFFFFFFFull;
        worker.calls.push_back({ call.file, call.begin, symbol(tagCall, shape & value), symbol(tagCall, spelling & value), static_cast<std::uint32_t>(c) });
    }
    // One call for each place: a unit that reads a header twice (`cpython`'s `sre.c` reads
    // `sre_lib.h` three times) holds a call of each reading at the same place, and the function
    // kept for that place is the first reading's (`Shared::claims`), whose call is the first read.
    // The calls at one place differ when the macro is defined anew between readings (`T(x, ...)`,
    // then `T(...)`: `T(a, b)` has two arguments, then one), so the call number, not the sort,
    // picks the one kept.
    std::ranges::sort(worker.calls, [](const EmptyCall& x, const EmptyCall& y) { return std::tie(x.file, x.begin, x.call) < std::tie(y.file, y.begin, y.call); });
    const auto repeated = std::ranges::unique(worker.calls, [](const EmptyCall& x, const EmptyCall& y) { return x.file == y.file && x.begin == y.begin; });
    worker.calls.erase(repeated.begin(), repeated.end());
}

// The hash of the window of windowTokens tokens at start, names numbered by first appearance in it
// and keywords by their text: keywordText[k] is textHash of the spelling ranked k. A keyword's rank
// among the tree's spellings moves when any file adds a spelling before it; hashed, it made which
// windows a body keeps depend on code elsewhere (a labelled `Ipopt` pair on one 12-token run was
// found with 0 or 15 unrelated names added and lost with 1 to 14:
// copiesFoundDoNotDependOnUnrelatedNames).
std::uint64_t windowHash(std::span<const std::uint64_t> shape, std::size_t start, std::span<const std::uint64_t> keywordText)
{
    std::uint64_t seen[windowTokens];
    std::size_t count = 0;
    std::uint64_t hash = 0;
    for (std::size_t i = start; i < start + windowTokens; ++i) {
        std::uint64_t token = shape[i];
        if (isName(token)) {
            std::size_t number = 0;
            while (number < count && seen[number] != token)
                ++number;
            if (number == count)
                seen[count++] = token;
            token = symbol(tagName, number);
        } else if (token >> 56 == tagKeyword) {
            token = symbol(tagKeyword, keywordText[token & ((std::uint64_t{ 1 } << 56) - 1)] >> 8);
        }
        hash = mix(hash, token);
    }
    return hash;
}

// Winnowing: the smallest hash of each run of winnowWindows consecutive windows (the rightmost of
// equal ones), each selected position once. Returns (hash, window start) pairs. keywordText: as
// windowHash's.
std::vector<std::pair<std::uint64_t, std::uint32_t>> fingerprints(std::span<const std::uint64_t> shape, std::span<const std::uint64_t> keywordText)
{
    std::vector<std::pair<std::uint64_t, std::uint32_t>> result;
    if (shape.size() < windowTokens)
        return result;
    std::vector<std::uint64_t> hashes(shape.size() - windowTokens + 1);
    for (std::size_t i = 0; i < hashes.size(); ++i)
        hashes[i] = windowHash(shape, i, keywordText);
    const std::size_t span = std::min(winnowWindows, hashes.size());
    std::size_t last = SIZE_MAX;
    for (std::size_t start = 0; start + span <= hashes.size(); ++start) {
        std::size_t best = start;
        for (std::size_t i = start; i < start + span; ++i)
            if (hashes[i] <= hashes[best])
                best = i;
        if (best != last) {
            result.emplace_back(hashes[best], static_cast<std::uint32_t>(best));
            last = best;
        }
    }
    return result;
}

// Reads into body (its path, offset, unit and kind set) the tokens of parsed that stand in file
// (the session's number, its text text) among the unit's tokens first to last, and the calls that
// expand to nothing and the directive lines in file's text from the offset begin to end: a
// function's from its `{` to its `}`, a fragment's (readFragments) the whole text.
// A statement or block of parsed is the body's only when it lies inside first to last: one around
// them (the `switch` whose cases a fragment holds) gives its children to its parent. Then adds body
// to the worker's.
void readTokens(const ParsedFunction& parsed, Shared& shared, Worker& worker, Body body, const SourceText& text, std::uint32_t file, std::uint32_t first, std::uint32_t last,
                std::uint32_t begin, std::uint32_t end)
{
    const SourceUnit& unit = *parsed.unit;
    SourceSession& session = *parsed.session;
    if (worker.callsOf != readingOf(parsed))
        readEmptyCalls(parsed, worker);
    auto call = std::ranges::lower_bound(worker.calls, std::pair{ file, begin }, {}, [](const EmptyCall& c) { return std::pair{ c.file, c.begin }; });
    std::vector<std::uint32_t> kept; // the unit's token index of each kept token (an empty call: the next token's)
    auto keepCallsBefore = [&](std::uint32_t offset, std::uint32_t index) {
        for (; call != worker.calls.end() && call->file == file && call->begin < offset && call->begin <= end; ++call) {
            body.shape.push_back(call->shape);
            body.spelling.push_back(call->spelling);
            body.origin.push_back(std::uint64_t{ body.pathNumber } << 32 | call->begin);
            body.line.push_back(text.lines->line(call->begin));
            kept.push_back(index);
        }
    };
    // The directive lines inside the body (`#if`, `#else`, `#define` and the rest): their offsets
    // and a hash of their text without spaces. Copies whose directives differ, or stand elsewhere,
    // compile differently: readers on `micropython` found an `#if` around different statements in
    // two copies labelled identical.
    std::vector<std::pair<std::uint32_t, std::uint64_t>> directives;
    {
        const std::string_view all = text.text;
        for (std::uint32_t at = begin; at < end && at < all.size();) {
            std::uint32_t next = at;
            while (next < all.size() && all[next] != '\n')
                ++next;
            std::uint32_t k = at;
            while (k < next && (all[k] == ' ' || all[k] == '\t'))
                ++k;
            if (k < next && all[k] == '#' && at > begin) {
                std::uint64_t hash = 0x9E3779B97F4A7C15ull;
                for (; k < next; ++k)
                    if (all[k] != ' ' && all[k] != '\t' && all[k] != '\r')
                        hash = mix(hash, static_cast<unsigned char>(all[k]));
                directives.emplace_back(at, hash);
            }
            at = next + 1;
        }
    }
    auto directive = directives.begin();
    auto addInactive = [&](std::uint64_t hash) {
        const auto position = static_cast<std::uint32_t>(body.shape.size());
        if (body.inactive.empty() || body.inactive.back().first != position)
            body.inactive.emplace_back(position, 0);
        body.inactive.back().second = mix(body.inactive.back().second, hash);
    };
    for (std::uint32_t i = first; i <= last && i < unit.tokens.size(); ++i) {
        const SourceToken& token = unit.tokens[i];
        if (unit.place(token).file == file)
            for (; directive != directives.end() && directive->first < unit.place(token).begin; ++directive)
                addInactive(directive->second);
        if (token.flags & tokenInactive) {
            if (unit.place(token).file != file)
                continue;
            addInactive(spellingHash(session, token.spelling));
            continue;
        }
        const SourcePlace place = unit.place(token);
        if (place.file != file)
            continue;
        keepCallsBefore(place.begin, i);
        std::uint64_t shape = 0;
        const std::uint32_t spelling = spellingNumber(shared, worker, session, token.spelling);
        switch (token.kind) {
        case TokenKind::name:
            shape = symbol(tagName, spelling);
            break;
        case TokenKind::keyword:
            shape = symbol(tagKeyword, spelling);
            break;
        case TokenKind::punctuator:
            shape = symbol(tagPunctuator, static_cast<std::uint64_t>(token.punctuator) << 8 | parsed.roles[i]);
            break;
        case TokenKind::literal:
            shape = symbol(tagLiteral, static_cast<std::uint64_t>(token.literal));
            break;
        default:
            shape = symbol(tagOther, static_cast<std::uint64_t>(token.kind));
            break;
        }
        body.shape.push_back(shape);
        body.spelling.push_back(spelling);
        body.origin.push_back(std::uint64_t{ pathNumber(shared, worker, session, token.file) } << 32 | token.offset);
        body.line.push_back(text.lines->line(place.begin));
        kept.push_back(i);
    }
    keepCallsBefore(end + 1, last + 1);
    if (body.shape.empty()) { // nothing of it stands in its own file: left out, not counted as a file's
        worker.bodies.push_back(std::move(body));
        return;
    }
    {
        std::unordered_map<std::uint64_t, std::uint32_t> numbers;
        body.local.resize(body.shape.size(), none32);
        for (std::size_t i = 0; i < body.shape.size(); ++i)
            if (isName(body.shape[i]))
                body.local[i] = numbers.try_emplace(body.shape[i], static_cast<std::uint32_t>(numbers.size())).first->second;
        body.names = static_cast<std::uint32_t>(numbers.size());
    }
    // Each block as positions of kept tokens; a block keeps its parent's numbering in
    // parsed.blocks.
    std::vector<Unit> blocks;
    for (const ParsedBlock& block : parsed.blocks) {
        const auto from = std::ranges::lower_bound(kept, block.first) - kept.begin();
        const auto to = std::ranges::upper_bound(kept, block.last) - kept.begin();
        const bool inside = block.first >= first && block.last <= last;
        blocks.push_back(to > from && inside ? Unit{ static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(to - 1) } : Unit{ 1, 0 });
    }
    // Each statement as positions of kept tokens; one with none kept, or not inside first to last,
    // gives its children to its parent.
    {
        std::vector<std::uint32_t> at(parsed.statements.size(), 0); // a parsed statement's index in body.statements
        std::vector<std::uint32_t> lastChild;
        body.statements.push_back({ 0, static_cast<std::uint32_t>(body.shape.size() - 1), 0, none32, none32, true });
        lastChild.push_back(none32);
        for (std::size_t k = 1; k < parsed.statements.size(); ++k) {
            const ParsedBlock& statement = parsed.statements[k];
            const auto from = std::ranges::lower_bound(kept, statement.first) - kept.begin();
            const auto to = std::ranges::upper_bound(kept, statement.last) - kept.begin();
            const std::uint32_t parent = at[statement.parent];
            if (to <= from || statement.first < first || statement.last > last) {
                at[k] = parent;
                continue;
            }
            const auto index = static_cast<std::uint32_t>(body.statements.size());
            at[k] = index;
            body.statements.push_back({ static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(to - 1), parent, lastChild[parent], none32, statement.compound, statement.label,
                                        statement.chained });
            if (lastChild[parent] != none32)
                body.statements[lastChild[parent]].next = index;
            lastChild[parent] = index;
            lastChild.push_back(none32);
        }
    }
    body.units.push_back({ 0, static_cast<std::uint32_t>(body.shape.size() - 1) });
    for (std::size_t b = 1; b < parsed.blocks.size(); ++b) {
        const Unit block = blocks[b];
        if (block.first > block.last)
            continue;
        const Unit parent = blocks[parsed.blocks[b].parent];
        const bool small = block.size() < blockTokensMinimum || (parent.first <= parent.last && block.size() > blockShareMaximum * parent.size());
        if (parsed.blocks[b].function || !small)
            body.units.push_back(block);
    }
    worker.bodies.push_back(std::move(body));
}

// Reads each repository file that parsed's body includes (an `#include` inside a function:
// `cpython`'s interpreter loop includes the cases of its `switch`) as a body of its own, a
// fragment, placed in that file: the tokens of the file's first reading in the body that stand in
// it (a file it includes in turn is a fragment of its own), from the first active one, and the
// calls that expand to nothing anywhere in its text; the including function's body keeps only its
// own file's. Its offset is 0, the start of its file, where everything written in the file stands.
// One fragment for each file (Shared::claims, at that offset), unless a unit listed no later than
// parsed's has claimed it: a file that two functions include, or one twice, is read once, from the
// lowest-listed unit's first reading with an active token of its own. A fragment of a file left out
// is kept as an empty body, counted.
void readFragments(const ParsedFunction& parsed, Shared& shared, Worker& worker)
{
    const SourceUnit& unit = *parsed.unit;
    SourceSession& session = *parsed.session;
    const ParsedBlock& whole = parsed.blocks[0];
    const std::uint32_t own = unit.place(unit.tokens[whole.first]).file;
    for (auto reading = std::ranges::upper_bound(unit.readings, whole.first, {}, &SourceReading::firstToken); reading != unit.readings.end() && reading->firstToken <= whole.last;
         ++reading) {
        const std::uint32_t file = reading->file;
        if (file == own)
            continue;
        const std::uint32_t last = std::min(reading->endToken, whole.last + 1) - 1;
        std::uint32_t from = reading->firstToken;
        while (from <= last && ((unit.tokens[from].flags & tokenInactive) || unit.place(unit.tokens[from]).file != file))
            ++from;
        if (from > last)
            continue;
        const SourceText text = session.text(file);
        if (session.shown(text.path).size() == text.path.size()) // outside the repository, as readBody's
            continue;
        const std::uint32_t path = pathNumber(shared, worker, session, file);
        FileKind kind = FileKind::own;
        {
            const std::lock_guard held(shared.lock);
            kind = shared.kinds[path];
            const auto [at, fresh] = shared.claims.try_emplace(std::uint64_t{ path } << 32, parsed.number);
            if (!fresh) {
                if (at->second <= parsed.number)
                    continue;
                at->second = parsed.number;
            }
        }
        Body body;
        body.pathNumber = path;
        body.unit = parsed.number;
        body.kind = kind;
        body.path = session.shown(text.path);
        if (kind == FileKind::vendored || kind == FileKind::generated) {
            worker.bodies.push_back(std::move(body));
            continue;
        }
        readTokens(parsed, shared, worker, std::move(body), text, file, from, last, 0, static_cast<std::uint32_t>(text.text.size()));
    }
}

// Reads one parsed function into a body of the worker, unless a unit listed no later than its own
// has claimed the same function, and the files its body includes (readFragments). A function of a
// file left out is kept as an empty body, counted.
void readBody(const ParsedFunction& parsed, Shared& shared, Worker& worker)
{
    const SourceUnit& unit = *parsed.unit;
    SourceSession& session = *parsed.session;
    // Shared::holdFirst. The wait is bounded so that a tree whose second unit has no function does
    // not hang (the test then fails: the order it needs did not happen).
    if (shared.holdFirst && parsed.number == 0) {
        std::unique_lock held(shared.lock);
        shared.released.wait_for(held, std::chrono::seconds(10), [&] { return shared.secondRead; });
    }
    struct Release {
        Shared& shared;
        bool second;
        ~Release()
        {
            if (!shared.holdFirst || !second)
                return;
            {
                const std::lock_guard held(shared.lock);
                shared.secondRead = true;
            }
            shared.released.notify_all();
        }
    } release{ shared, parsed.number == 1 };
    readFragments(parsed, shared, worker);
    const ParsedBlock& whole = parsed.blocks[0];
    const SourcePlace start = unit.place(unit.tokens[whole.first]);
    const SourcePlace end = unit.place(unit.tokens[whole.last]);
    // A function in a file outside the repository (a system header, a header of a project beside
    // it) is not the repository's code: no unit. Left out before its path is numbered, so the first
    // path pathNumber meets, which gives the repository's root, is always one of the repository's.
    const SourceText text = session.text(start.file);
    if (session.shown(text.path).size() == text.path.size())
        return;
    const std::uint32_t path = pathNumber(shared, worker, session, start.file);
    FileKind kind = FileKind::own;
    {
        const std::lock_guard held(shared.lock);
        kind = shared.kinds[path];
        const auto [at, fresh] = shared.claims.try_emplace(std::uint64_t{ path } << 32 | start.begin, parsed.number);
        if (!fresh) {
            if (at->second <= parsed.number)
                return;
            at->second = parsed.number;
        }
    }
    Body body;
    body.pathNumber = path;
    body.offset = start.begin;
    body.unit = parsed.number;
    body.kind = kind;
    body.path = session.shown(text.path);
    if (kind == FileKind::vendored || kind == FileKind::generated) {
        worker.bodies.push_back(std::move(body));
        return;
    }
    for (std::uint32_t i = parsed.declared; i < whole.first && i < unit.tokens.size(); ++i)
        body.consts += unit.tokens[i].kind == TokenKind::keyword && session.names().text(unit.tokens[i].spelling) == "const";
    // The declared name: the name before the declaration's first `(`, not after a `::`.
    for (std::uint32_t i = parsed.declared; i + 1 < whole.first && i + 1 < unit.tokens.size(); ++i)
        if (unit.tokens[i + 1].kind == TokenKind::punctuator && unit.tokens[i + 1].punctuator == Punctuator::leftParen) {
            const std::string_view name = unit.tokens[i].kind == TokenKind::name ? session.names().text(unit.tokens[i].spelling) : std::string_view{};
            const bool scoped = i > parsed.declared && unit.tokens[i - 1].kind == TokenKind::punctuator && unit.tokens[i - 1].punctuator == Punctuator::colonColon;
            body.program = !scoped && (name == "main" || name == "wmain" || name == "WinMain" || name == "wWinMain");
            if (!name.empty())
                body.name = spellingNumber(shared, worker, session, unit.tokens[i].spelling);
            break;
        }
    {
        if (worker.classesOf != readingOf(parsed))
            readSpecialisedClasses(parsed, worker);
        // The innermost explicitly specialised class around the declaration: the latest to open.
        std::string_view enclosing;
        std::uint32_t latest = 0;
        for (const Worker::SpecialisedClass& specialised : worker.specialised)
            if (specialised.open < parsed.declared && parsed.declared < specialised.close && specialised.open >= latest) {
                enclosing = specialised.name;
                latest = specialised.open;
            }
        std::vector<std::string_view> declaration;
        for (std::uint32_t i = parsed.declared; i < whole.first && i < unit.tokens.size(); ++i)
            if (!(unit.tokens[i].flags & tokenInactive))
                declaration.push_back(session.names().text(unit.tokens[i].spelling));
        std::tie(body.special, body.specialKey) = specialOf(declaration, enclosing);
    }
    if (parsed.declared < whole.first && unit.place(unit.tokens[parsed.declared]).file == start.file) {
        body.declaredLine = text.lines->line(unit.place(unit.tokens[parsed.declared]).begin);
        for (std::uint32_t i = parsed.declared; i < whole.first && i < unit.tokens.size(); ++i)
            body.declaration.append(session.names().text(unit.tokens[i].spelling)).push_back('\0');
    }
    readTokens(parsed, shared, worker, std::move(body), text, start.file, whole.first, whole.last, start.begin, end.end);
}

// The shape of a whole body with names numbered by first appearance in it: equal for bodies equal
// in the shape alphabet up to renaming.
std::vector<std::uint64_t> renamed(const Body& body)
{
    std::vector<std::uint64_t> result(body.shape);
    for (std::size_t i = 0; i < result.size(); ++i)
        if (body.local[i] != none32)
            result[i] = symbol(tagName, body.local[i]);
    return result;
}

// The fewest tokens of a unit read from text, of every kind: the search's window. A shorter unit
// shares no fingerprint with any other, so only equality of its whole shape could pair it, and
// every `#define NAME 1` would then be one class with every other. On sqlite, 4,314 of the 5,340
// macro definitions read, 1,406 of the 1,480 conditions and 189 of the 436 declarations are under
// 12 tokens; with no floor its largest group was 1,777 copies of two tokens.
constexpr std::size_t textTokensMinimum = windowTokens;

// A unit read from a file's text as written: what it is, and its tokens' indices among the file's.
struct TextUnit {
    Source source = Source::macro;
    std::vector<std::uint32_t> tokens;
};

// The units of a file's tokens as written (lexSource's: no directive obeyed, no macro expanded),
// each of at least textTokensMinimum tokens, in text order:
// - a macro definition: the tokens after `define` (its name, parameters and replacement);
// - an `#if` or `#elif` condition: the tokens after the directive's name;
// - a declaration with an initialiser at file scope (or in a namespace or `extern "C"` block): its
//   tokens from its first to its `;`, the lines of directives inside it left out. Its initialiser
//   is a `=` outside brackets (not `operator=`, `= default`, `= delete`) or a braced list after a
//   name; one led by `template`, `using`, `typedef`, `namespace`, `static_assert` or `friend` is
//   none. File scope is read by braces alone: a block after a `)` (a function's body, a
//   constructor's after its member initialisers) or after `struct`, `class`, `union` or `enum` (a
//   class's body) is passed over; a block after `namespace` or `extern "C"` is file scope.
// Both sides of every `#if` are read, as written: the reading of the braces goes back at `#elif`
// and `#else` to where it stood at the `#if`, so that a function opened once on each side (`int
// f(int x) {` and `int f(long x) {`, one body after the `#endif`) does not hide the rest of the
// file.
std::vector<TextUnit> textUnits(std::span<const SourceToken> tokens, const SourceNames& names)
{
    std::vector<TextUnit> units;
    const auto count = static_cast<std::uint32_t>(tokens.size());
    auto is = [&](std::uint32_t i, Punctuator p) { return tokens[i].kind == TokenKind::punctuator && tokens[i].punctuator == p; };
    auto word = [&](std::uint32_t i) { return tokens[i].kind == TokenKind::name || tokens[i].kind == TokenKind::keyword ? names.text(tokens[i].spelling) : std::string_view{}; };
    // The tokens on lines of directives.
    std::vector<bool> directive(count);
    for (std::uint32_t i = 0; i < count; ++i)
        if (is(i, Punctuator::hash) && (tokens[i].flags & tokenLineStart))
            for (std::uint32_t k = i; k < count && (k == i || !(tokens[k].flags & tokenLineStart)); ++k)
                directive[k] = true;
    struct Reading {
        std::uint32_t open = 0;          // namespace and `extern "C"` blocks open
        std::uint32_t skip = 0;          // braces open in a function's or a class's body passed over
        std::uint32_t start = none32;    // the first token of the declaration being read, none32 for none
        std::uint32_t depth = 0;         // brackets open in it
        bool assigned = false;           // it has an initialiser
        bool called = false;             // a `(` outside brackets before any initialiser: a function's
        bool classKey = false;           // `struct`, `class`, `union` or `enum` outside brackets
        bool scoping = false;            // `namespace` or `extern` with a string outside brackets
        bool excluded = false;           // led by a word that makes it no unit, or by `,` or `:`
        bool closedList = false;         // its last token closed a braced list outside brackets
    };
    Reading reading;
    std::vector<Reading> conditionals; // the reading at each open `#if`
    auto emit = [&](Source source, std::uint32_t from, std::uint32_t to, bool skipDirectives) {
        TextUnit unit{ source, {} };
        for (std::uint32_t k = from; k < to; ++k)
            if (!skipDirectives || !directive[k])
                unit.tokens.push_back(k);
        // A declaration longer than statementPairTokens is an initialiser table (a byte array, a
        // lookup table), as a statement that long is: Panda3DS's generated byte arrays (1.3 MB in
        // one) took its hits from 0.48 M to 63.8 M and its refinement from 0.07 s to 4.3 s.
        if (unit.tokens.size() >= textTokensMinimum && (source != Source::declaration || unit.tokens.size() <= statementPairTokens))
            units.push_back(std::move(unit));
    };
    for (std::uint32_t i = 0; i < count; ++i) {
        if (directive[i]) {
            std::uint32_t end = i + 1;
            while (end < count && !(tokens[end].flags & tokenLineStart))
                ++end;
            const std::string_view name = i + 1 < end ? word(i + 1) : std::string_view{};
            if (name == "define")
                emit(Source::macro, i + 2, end, false);
            else if (name == "if" || name == "elif")
                emit(Source::condition, i + 2, end, false);
            if (name == "if" || name == "ifdef" || name == "ifndef")
                conditionals.push_back(reading);
            else if (!conditionals.empty() && (name == "elif" || name == "else" || name == "elifdef" || name == "elifndef"))
                reading = conditionals.back();
            else if (!conditionals.empty() && name == "endif")
                conditionals.pop_back();
            i = end - 1;
            continue;
        }
        Reading& r = reading;
        if (r.skip > 0) {
            r.skip += is(i, Punctuator::leftBrace);
            r.skip -= is(i, Punctuator::rightBrace);
            continue;
        }
        if (r.start == none32) {
            if (is(i, Punctuator::rightBrace)) { // the end of a namespace or `extern "C"` block
                r.open -= r.open > 0;
                continue;
            }
            if (is(i, Punctuator::semicolon))
                continue;
            if (is(i, Punctuator::leftBrace)) { // a block at file scope
                r.skip = 1;
                continue;
            }
            r = Reading{ r.open, 0, i };
            const std::string_view first = word(i);
            r.excluded = first == "template" || first == "using" || first == "typedef" || first == "namespace" || first == "static_assert" || first == "friend" ||
                         is(i, Punctuator::comma) || is(i, Punctuator::colon);
        }
        const bool outside = r.depth == 0;
        const bool closedList = r.closedList;
        r.closedList = false;
        const std::string_view w = word(i);
        if (outside && tokens[i].kind == TokenKind::keyword && (w == "struct" || w == "class" || w == "union" || w == "enum"))
            r.classKey = true;
        if (outside && (w == "namespace" || (w == "extern" && i + 1 < count && tokens[i + 1].kind == TokenKind::literal)))
            r.scoping = true;
        if (is(i, Punctuator::leftParen) || is(i, Punctuator::leftBracket)) {
            r.called = r.called || (outside && !r.assigned && is(i, Punctuator::leftParen));
            ++r.depth;
        } else if (is(i, Punctuator::rightParen) || is(i, Punctuator::rightBracket)) {
            r.depth -= r.depth > 0;
        } else if (is(i, Punctuator::leftBrace)) {
            if (!outside || r.assigned) {
                ++r.depth;
            } else if (closedList || r.classKey || (r.called && !r.scoping)) {
                r.skip = 1; // a body: a function's (after its member initialisers) or a class's
                r.start = none32;
            } else if (r.scoping) {
                ++r.open;
                r.start = none32;
            } else {
                ++r.depth; // a braced list after a name
                r.assigned = true;
            }
        } else if (is(i, Punctuator::rightBrace)) {
            if (outside) { // the end of a namespace or `extern "C"` block, the declaration cut short
                r.open -= r.open > 0;
                r.start = none32;
            } else {
                r.closedList = --r.depth == 0;
            }
        } else if (is(i, Punctuator::equal) && outside) {
            const bool special = i + 1 < count && (word(i + 1) == "default" || word(i + 1) == "delete");
            r.assigned = r.assigned || (!special && !(i > 0 && word(i - 1) == "operator"));
        } else if (is(i, Punctuator::semicolon) && outside) {
            if (r.assigned && !r.excluded && !r.scoping)
                emit(Source::declaration, r.start, i + 1, true);
            r.start = none32;
        }
    }
    std::ranges::sort(units, {}, [](const TextUnit& unit) { return unit.tokens.front(); });
    return units;
}

// The bodies of the units read from the text of one listed file (textUnits), none for a file left
// out (vendored or generated). shown: its path below the repository's top.
std::vector<Body> textBodies(Shared& shared, const std::string& shown)
{
    std::vector<Body> bodies;
    const std::string path = shared.root + shown;
    const auto bytes = readFile(path);
    if (!bytes)
        return bodies;
    const auto decoded = decodeSource(*bytes);
    if (!decoded)
        return bodies;
    const std::string& text = decoded->text;
    std::optional<FileKind> known;
    {
        const std::lock_guard held(shared.lock);
        if (const auto at = shared.paths.find(path); at != shared.paths.end())
            known = shared.kinds[at->second];
    }
    const FileKind kind = known ? *known : fileKindOf(shown, text, *shared.submodules);
    if (kind == FileKind::vendored || kind == FileKind::generated)
        return bodies;
    SourceNames names;
    std::vector<SourceToken> tokens;
    lexSource(text, 0, newestMode(isCSource(shown)), names, tokens);
    const std::vector<TextUnit> units = textUnits(tokens, names);
    if (units.empty())
        return bodies;
    const SourceLines lines(text);
    const std::lock_guard held(shared.lock);
    const auto [at, fresh] = shared.paths.try_emplace(path, static_cast<std::uint32_t>(shared.paths.size()));
    if (fresh)
        shared.kinds.push_back(kind);
    std::unordered_map<std::uint32_t, std::uint32_t> spellings; // the file's spelling: Shared's
    for (const TextUnit& unit : units) {
        Body& body = bodies.emplace_back();
        body.path = shown;
        body.pathNumber = at->second;
        body.offset = tokens[unit.tokens.front()].offset;
        body.kind = kind;
        body.source = unit.source;
        std::unordered_map<std::uint64_t, std::uint32_t> local;
        for (const std::uint32_t k : unit.tokens) {
            const SourceToken& token = tokens[k];
            auto [number, unseen] = spellings.try_emplace(token.spelling, 0);
            if (unseen) {
                number->second = shared.spellings.id(names.text(token.spelling));
                shared.spellingCount = std::max(shared.spellingCount, number->second + 1);
            }
            const std::uint32_t spelling = number->second;
            std::uint64_t shape = 0;
            switch (token.kind) {
            case TokenKind::name:
                shape = symbol(tagName, spelling);
                break;
            case TokenKind::keyword:
                shape = symbol(tagKeyword, spelling);
                break;
            case TokenKind::punctuator:
                shape = symbol(tagPunctuator, static_cast<std::uint64_t>(token.punctuator) << 8);
                break;
            case TokenKind::literal:
                shape = symbol(tagLiteral, static_cast<std::uint64_t>(token.literal));
                break;
            default:
                shape = symbol(tagOther, static_cast<std::uint64_t>(token.kind));
                break;
            }
            body.shape.push_back(shape);
            body.spelling.push_back(spelling);
            body.origin.push_back(std::uint64_t{ at->second } << 32 | token.offset);
            body.line.push_back(lines.line(token.offset));
            body.local.push_back(isName(shape) ? local.try_emplace(shape, static_cast<std::uint32_t>(local.size())).first->second : none32);
        }
        body.names = static_cast<std::uint32_t>(local.size());
        body.units.push_back({ 0, static_cast<std::uint32_t>(body.shape.size() - 1) });
    }
    return bodies;
}

// A run of positions equal in shape: a in one body, b in the other, length tokens.
struct Anchor {
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    std::uint32_t length = 0;
};

// A copy grown over whole statements: its positions on each side and its pairs of positions, in
// order on both sides. exact: the pairs of its core and of the statements it grew over that pair
// whole (every token of both paired), what the bar counts.
struct Grown {
    std::uint32_t firstA = 0, lastA = 0, firstB = 0, lastB = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pairs;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> exact;
};

// A shared fingerprint of a class: the class (other) the place it shares it with is in, that
// place's position (atB) and the class's own position (atA).
struct Hit {
    std::uint32_t other, atB, atA;
};

// What refining needs per thread, kept between pairs so that no pair allocates: the name maps of
// one run and the positions used, as arrays indexed by a body's local name numbers and positions,
// valid where their stamp is the current one.
struct Scratch {
    // A class's hits and their sort's buffer; a pair's hits, its anchors taken, and the cluster of
    // them being gathered.
    std::vector<Hit> hits, hitsBuffer;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pairHits;
    std::vector<Anchor> taken, cluster;
    // A cluster's pieces cut at cases (cutAtCases), in a body paired with itself.
    std::vector<Anchor> cutRuns;
    std::vector<std::size_t> cutEnds;
    std::vector<std::uint32_t> forward, forwardStamp, backward, backwardStamp;
    std::vector<std::uint32_t> usedA, usedB;
    std::uint32_t stamp = 0;
    std::uint32_t usedStamp = 0;
    std::vector<Anchor> runs;
    // refineClass's per-pair buffers, kept from pair to pair: the copies (Grown, with their pair
    // vectors), wholeStatements' stretches, a cluster's pairs, and the merge's order.
    std::vector<Grown> grown;
    std::vector<Anchor> stretchRuns;
    std::vector<std::size_t> stretchEnds;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> clusterPairs;
    std::vector<std::uint32_t> order, merged;

    void startRun()
    {
        if (++stamp == 0) {
            std::ranges::fill(forwardStamp, 0);
            std::ranges::fill(backwardStamp, 0);
            stamp = 1;
        }
    }

    void startPair(const Body& a, const Body& b)
    {
        auto grow = [](std::vector<std::uint32_t>& v, std::size_t n) {
            if (v.size() < n)
                v.resize(n, 0);
        };
        grow(forward, a.names);
        grow(forwardStamp, a.names);
        grow(backward, b.names);
        grow(backwardStamp, b.names);
        grow(usedA, a.shape.size());
        grow(usedB, b.shape.size());
        if (++usedStamp == 0) {
            std::ranges::fill(usedA, 0);
            std::ranges::fill(usedB, 0);
            usedStamp = 1;
        }
        runs.clear();
    }

    // Whether position i of a and j of b may stand at one place of the current run, and if so
    // records their names' pairing.
    bool pairs(const Body& a, std::uint32_t i, const Body& b, std::uint32_t j)
    {
        const std::uint64_t x = a.shape[i];
        const std::uint64_t y = b.shape[j];
        if (!isName(x) || !isName(y))
            return x == y;
        const std::uint32_t la = a.local[i];
        const std::uint32_t lb = b.local[j];
        const bool hasA = forwardStamp[la] == stamp;
        const bool hasB = backwardStamp[lb] == stamp;
        if (hasA || hasB)
            return hasA && hasB && forward[la] == lb && backward[lb] == la;
        forward[la] = lb;
        forwardStamp[la] = stamp;
        backward[lb] = la;
        backwardStamp[lb] = stamp;
        return true;
    }
};

// The anchors of a pair: maximal runs equal in shape under one renaming (a one-to-one map of the
// names of one side to those of the other, as inside a window) of at least windowTokens tokens,
// grown from each shared fingerprint, taken longest first, each position used once on each side;
// for a body paired with itself the two sides of a run never overlap. hits: (position in a, position in b) of
// each shared fingerprint, sorted by diagonal (b - a), then by position in a; a hit inside a run
// already grown on its diagonal adds nothing and is skipped. The anchors are scratch.taken's, in order
// of position in a, valid until the next call.
std::span<const Anchor> anchors(const Body& a, const Body& b, bool self, std::span<const std::pair<std::uint32_t, std::uint32_t>> hits, Scratch& scratch)
{
    scratch.startPair(a, b);
    std::vector<Anchor>& runs = scratch.runs;
    std::int64_t diagonal = INT64_MIN;
    std::uint32_t coveredTo = 0; // on that diagonal, positions in a below this are in a run
    for (const auto& [atA, atB] : hits) {
        const std::int64_t here = std::int64_t{ atB } - atA;
        if (here == diagonal && atA + windowTokens <= coveredTo)
            continue;
        scratch.startRun();
        std::uint32_t end = 0;
        while (end < windowTokens && scratch.pairs(a, atA + end, b, atB + end))
            ++end;
        if (end < windowTokens)
            continue; // a hash collision: the windows differ
        while (atA + end < a.shape.size() && atB + end < b.shape.size() && scratch.pairs(a, atA + end, b, atB + end))
            ++end;
        std::uint32_t before = 0;
        while (before < atA && before < atB && scratch.pairs(a, atA - before - 1, b, atB - before - 1))
            ++before;
        runs.push_back({ atA - before, atB - before, before + end });
        diagonal = here;
        coveredTo = atA + end;
    }
    std::ranges::sort(runs, [](const Anchor& x, const Anchor& y) { return std::tie(y.length, x.a, x.b) < std::tie(x.length, y.a, y.b); });
    runs.erase(std::unique(runs.begin(), runs.end(), [](const Anchor& x, const Anchor& y) { return x.a == y.a && x.b == y.b && x.length == y.length; }),
               runs.end());
    // A body with itself: a run that overlaps itself (blocks repeated one after another, A B C
    // against B C D) is cut into pieces as long as its diagonal, A against B, B against C, and so
    // on; each position is used once on each side, so a middle block is a copy of the one before it
    // and the original of the one after it.
    if (self) {
        const std::size_t count = runs.size();
        for (std::size_t r = 0; r < count; ++r) {
            const Anchor run = runs[r];
            const std::uint32_t step = run.b > run.a ? run.b - run.a : run.a - run.b;
            if (step == 0 || step >= run.length)
                continue;
            runs[r].length = step;
            for (std::uint32_t k = step; k < run.length; k += step)
                runs.push_back({ run.a + k, run.b + k, std::min(step, run.length - k) });
        }
        std::ranges::sort(runs, [](const Anchor& x, const Anchor& y) { return std::tie(y.length, x.a, x.b) < std::tie(x.length, y.a, y.b); });
    }
    std::vector<std::uint32_t>& usedA = scratch.usedA;
    std::vector<std::uint32_t>& sideB = scratch.usedB;
    const std::uint32_t mark = scratch.usedStamp;
    std::vector<Anchor>& taken = scratch.taken;
    taken.clear();
    for (const Anchor& run : runs) {
        if (run.length < windowTokens || (self && run.a == run.b))
            continue;
        bool free = true;
        for (std::uint32_t k = 0; k < run.length && free; ++k)
            free = usedA[run.a + k] != mark && sideB[run.b + k] != mark;
        if (!free)
            continue;
        for (std::uint32_t k = 0; k < run.length; ++k)
            usedA[run.a + k] = sideB[run.b + k] = mark;
        taken.push_back(run);
    }
    std::ranges::sort(taken, [](const Anchor& x, const Anchor& y) { return x.a < y.a; });
    return std::span<const Anchor>(taken);
}

// The index in body.units of the smallest unit holding positions first..last.
std::uint32_t enclosing(const Body& body, std::uint32_t first, std::uint32_t last)
{
    std::uint32_t best = 0;
    for (std::uint32_t u = 0; u < body.units.size(); ++u)
        if (body.units[u].first <= first && last <= body.units[u].last && body.units[u].size() < body.units[best].size())
            best = u;
    return best;
}

// How a copy relates to the one it is compared with: identical (equal in the exact alphabet),
// renamed (equal in shape, names mapped one to one, nothing else differs), edited (the rest).
enum class Kind : std::uint8_t { identical,
                                 renamed,
                                 edited };
constexpr std::string_view kindNames[] = { "identical", "renamed", "edited" };

// A copy compared with its group's reference along the anchors between them. anchored: tokens in
// anchors; exact: of them, equal in the exact alphabet; literals, calls: anchored literals and
// called names whose spellings differ; renames: distinct name pairs that differ; written: distinct
// written tokens of x among the anchored that stand inside its function, the copy's size as its
// author wrote it (a macro's expansions count their arguments, not its definition: on sqlite,
// `sha1.c`'s 64 lines expand to 17,078 tokens, and on micropython one line calling `FORCE_EVAL`
// counted some 70 of its definition's).
struct Comparison {
    Kind kind = Kind::edited;
    std::uint32_t anchored = 0;
    std::uint32_t written = 0;
    std::uint32_t exact = 0;
    std::uint32_t literals = 0;
    std::uint32_t calls = 0;
    std::uint32_t renames = 0;
};

// Compares copy x (positions xFirst..xLast) with reference r (rFirst..rLast) along runs, each
// (position in x, position in r, length). origins: set to x's anchored written tokens, sorted and
// distinct.
Comparison compare(const Body& x, std::uint32_t xFirst, std::uint32_t xLast, const Body& r, std::uint32_t rFirst, std::uint32_t rLast,
                   std::span<const Anchor> runs, std::vector<std::uint64_t>& origins)
{
    Comparison result;
    std::unordered_map<std::uint64_t, std::uint64_t> forward, backward;
    origins.clear();
    bool oneToOne = true;
    for (const Anchor& run : runs)
        for (std::uint32_t k = 0; k < run.length; ++k) {
            const std::uint32_t i = run.a + k;
            const std::uint32_t j = run.b + k;
            ++result.anchored;
            origins.push_back(x.origin[i]);
            if (x.spelling[i] == r.spelling[j]) {
                ++result.exact;
                continue;
            }
            const std::uint64_t shape = x.shape[i];
            if (shape >> 56 == tagLiteral)
                ++result.literals;
            if (isName(shape)) {
                const bool called = i + 1 < x.shape.size() && x.shape[i + 1] >> 56 == tagPunctuator &&
                                    static_cast<Punctuator>((x.shape[i + 1] >> 8) & 0xFF) == Punctuator::leftParen;
                result.calls += called;
                const auto [atX, freshX] = forward.try_emplace(x.spelling[i], r.spelling[j]);
                const auto [atR, freshR] = backward.try_emplace(r.spelling[j], x.spelling[i]);
                oneToOne = oneToOne && atX->second == r.spelling[j] && atR->second == x.spelling[i];
                result.renames += freshX;
            } else {
                oneToOne = false; // a literal or a macro call's arguments differ
            }
        }
    std::ranges::sort(origins);
    origins.erase(std::unique(origins.begin(), origins.end()), origins.end());
    // Written inside the function itself: from its first token's place to its last's (the closing
    // brace), which leaves out a macro definition's tokens, written elsewhere, however many calls
    // expand it. A function whose last token is written elsewhere (made by a macro) counts all.
    const std::uint64_t own = std::uint64_t{ x.pathNumber } << 32;
    const bool ownEnd = !x.origin.empty() && (x.origin.back() & ~std::uint64_t{ 0xFFFFFFFF }) == own;
    const std::uint64_t from = own | x.offset, to = ownEnd ? x.origin.back() : ~std::uint64_t{ 0 };
    result.written = ownEnd ? static_cast<std::uint32_t>(std::ranges::count_if(origins, [&](std::uint64_t o) { return o >= from && o <= to; }))
                            : static_cast<std::uint32_t>(origins.size());
    // The inactive branches and directives inside each copy, where they stand in it: copies whose
    // branches or directives differ, or stand elsewhere, are edited.
    auto branches = [](const Body& body, std::uint32_t first, std::uint32_t last) {
        std::vector<std::pair<std::uint32_t, std::uint64_t>> placed;
        for (const auto& [position, hash] : body.inactive)
            if (position > first && position <= last)
                placed.emplace_back(position - first, hash);
        return placed;
    };
    const bool covered = result.anchored == xLast - xFirst + 1 && result.anchored == rLast - rFirst + 1 && branches(x, xFirst, xLast) == branches(r, rFirst, rLast);
    result.kind = covered && result.exact == result.anchored ? Kind::identical : covered && oneToOne ? Kind::renamed
                                                                                                     : Kind::edited;
    return result;
}

// The punctuator a shape symbol stands for, none for any other token.
Punctuator punctuatorOf(std::uint64_t shape)
{
    return shape >> 56 == tagPunctuator ? static_cast<Punctuator>((shape >> 8) & 0xFF) : Punctuator::none;
}

// How a token changes the depth of brackets of every kind.
int depthStep(std::uint64_t shape)
{
    switch (punctuatorOf(shape)) {
    case Punctuator::leftBrace:
    case Punctuator::leftParen:
    case Punctuator::leftBracket:
        return 1;
    case Punctuator::rightBrace:
    case Punctuator::rightParen:
    case Punctuator::rightBracket:
        return -1;
    default:
        return 0;
    }
}

// Whether position p of a body begins a statement: the body's first token, or one after a `;`, `{`
// or `}`.
bool beginsStatement(const Body& body, std::uint32_t p)
{
    if (p == 0)
        return true;
    const Punctuator before = punctuatorOf(body.shape[p - 1]);
    return before == Punctuator::semicolon || before == Punctuator::leftBrace || before == Punctuator::rightBrace;
}

// Whether position p of a body ends a statement: a `;` or a `}`.
bool endsStatement(const Body& body, std::uint32_t p)
{
    const Punctuator here = punctuatorOf(body.shape[p]);
    return here == Punctuator::semicolon || here == Punctuator::rightBrace;
}

// The parents of the statements of body that begin (or, with end set, end) at position p, innermost
// first: none32 stands for the body's own parent. A body the parser gave no statements (a unit read
// from text) has statements judged by tokens alone (beginsStatement, endsStatement, and its last
// token, which ends a condition or a macro's replacement), each with the parent anyParent. next is
// the caller's place in the statements, for positions asked in an order that never goes back:
// none32 before the first, then one past the last statement in tree order that begins at or before
// the last position asked, so that each position is found by stepping forward from the last.
constexpr std::uint32_t anyParent = none32 - 1;

void parentsAt(const Body& body, std::uint32_t p, bool end, std::uint32_t& next, std::vector<std::uint32_t>& out)
{
    out.clear();
    if (body.statements.empty()) {
        if (end ? endsStatement(body, p) || p + 1 == body.shape.size() : beginsStatement(body, p))
            out.push_back(anyParent);
        return;
    }
    // The last statement in tree order that begins at or before p, then out to one that holds p.
    const std::vector<Statement>& statements = body.statements;
    if (next == none32)
        next = static_cast<std::uint32_t>(std::ranges::upper_bound(statements, p, {}, &Statement::first) - statements.begin());
    else
        while (next < statements.size() && statements[next].first <= p)
            ++next;
    if (next == 0)
        return;
    std::uint32_t k = next - 1;
    while (body.statements[k].last < p) {
        if (k == 0)
            return;
        k = body.statements[k].parent;
    }
    for (;;) {
        const Statement& statement = body.statements[k];
        if ((end ? statement.last : statement.first) != p)
            return;
        out.push_back(k == 0 ? none32 : statement.parent);
        if (k == 0)
            return;
        k = statement.parent;
    }
}

// The stretches of a cluster of anchors (in order on both sides) that are whole statements on both
// sides: each starts where both begin a statement and ends where both end one of the same parent
// (siblings in the parser's tree, so never an `if` and part of its `else` chain), and on each side
// the depth of brackets, gaps between anchors included, never falls below its depth at the start
// and is back to it at the end. Of each stretch the longest such is kept; each is returned as its
// anchors: runs holds them one stretch after another, and ends[i] is one past stretch i's last. The
// working buffers are the thread's, reused: built afresh, they were a share of the allocation in
// `rocksdb`'s refinement.
// An anchor grown over shape-equal tokens takes in the end of the statement before a copy (its `;`
// or `}`) and the head of a block whose body then differs: read on six repositories, such edges
// made most of the regions two outside readers marked as starting or ending mid-statement.
void wholeStatements(const Body& a, const Body& b, std::span<const Anchor> cluster, std::vector<Anchor>& runs, std::vector<std::size_t>& ends)
{
    runs.clear();
    ends.clear();
    if (cluster.empty())
        return;
    // The cluster's pairs of positions, in order.
    thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> pairs;
    pairs.clear();
    for (const Anchor& run : cluster)
        for (std::uint32_t k = 0; k < run.length; ++k)
            pairs.emplace_back(run.a + k, run.b + k);
    // Depth before each position on each side, from the cluster's first position.
    auto depths = [](const Body& body, std::uint32_t first, std::uint32_t last, std::vector<int>& depth) {
        depth.assign(last - first + 2, 0);
        for (std::uint32_t p = first; p <= last; ++p)
            depth[p - first + 1] = depth[p - first] + depthStep(body.shape[p]);
    };
    const std::uint32_t firstA = pairs.front().first, firstB = pairs.front().second;
    thread_local std::vector<int> depthA, depthB;
    depths(a, firstA, pairs.back().first, depthA);
    depths(b, firstB, pairs.back().second, depthB);
    auto before = [&](const std::vector<int>& depth, std::uint32_t first, std::uint32_t p) { return depth[p - first]; };
    // The earliest start still open at each pair of depths (a later start at the same depths ends
    // where it does, so it is never longer), and the last end found for it.
    struct Open {
        int baseA, baseB;
        std::uint32_t parentA, parentB;
        std::size_t start, end;
    };
    auto sameParent = [](std::uint32_t x, std::uint32_t y) { return x == y || x == anyParent || y == anyParent; };
    thread_local std::vector<std::uint32_t> parentsA, parentsB;
    thread_local std::vector<Open> open;
    thread_local std::vector<std::pair<std::size_t, std::size_t>> stretches;
    open.clear();
    stretches.clear();
    std::uint32_t nextA = none32, nextB = none32; // parentsAt's places: the pairs' positions only grow
    auto retire = [&](const Open& o) {
        if (o.end != pairs.size())
            stretches.emplace_back(o.start, o.end);
    };
    for (std::size_t k = 0; k < pairs.size(); ++k) {
        const auto [i, j] = pairs[k];
        if (k > 0) {
            // The lowest depth since the previous pair, on each side (the gap's tokens included).
            int lowA = before(depthA, firstA, i), lowB = before(depthB, firstB, j);
            for (std::uint32_t p = pairs[k - 1].first + 1; p < i; ++p)
                lowA = std::min(lowA, before(depthA, firstA, p));
            for (std::uint32_t p = pairs[k - 1].second + 1; p < j; ++p)
                lowB = std::min(lowB, before(depthB, firstB, p));
            std::erase_if(open, [&](const Open& o) {
                const bool fallen = lowA < o.baseA || lowB < o.baseB;
                if (fallen)
                    retire(o);
                return fallen;
            });
        }
        const int atA = before(depthA, firstA, i), atB = before(depthB, firstB, j);
        parentsAt(a, i, false, nextA, parentsA);
        parentsAt(b, j, false, nextB, parentsB);
        for (const std::uint32_t pa : parentsA)
            for (const std::uint32_t pb : parentsB)
                if (std::ranges::none_of(open, [&](const Open& o) { return o.baseA == atA && o.baseB == atB && o.parentA == pa && o.parentB == pb; }))
                    open.push_back({ atA, atB, pa, pb, k, pairs.size() });
        parentsAt(a, i, true, nextA, parentsA);
        parentsAt(b, j, true, nextB, parentsB);
        if (!parentsA.empty() && !parentsB.empty()) {
            const int afterA = before(depthA, firstA, i + 1), afterB = before(depthB, firstB, j + 1);
            for (Open& o : open)
                if (o.baseA == afterA && o.baseB == afterB && std::ranges::any_of(parentsA, [&](std::uint32_t x) { return sameParent(x, o.parentA); }) &&
                    std::ranges::any_of(parentsB, [&](std::uint32_t x) { return sameParent(x, o.parentB); }))
                    o.end = k;
        }
    }
    for (const Open& o : open)
        retire(o);
    // Stretches are nested or apart; the outermost are kept, in order.
    std::ranges::sort(stretches, [](const auto& x, const auto& y) { return std::tie(x.first, y.second) < std::tie(y.first, x.second); });
    std::size_t reach = 0;
    bool any = false;
    for (const auto& [from, to] : stretches) {
        if (any && to <= reach)
            continue;
        any = true;
        reach = to;
        const std::size_t start = runs.size();
        for (std::size_t k = from; k <= to; ++k)
            if (runs.size() > start && runs.back().a + runs.back().length == pairs[k].first && runs.back().b + runs.back().length == pairs[k].second)
                ++runs.back().length;
            else
                runs.push_back({ pairs[k].first, pairs[k].second, 1 });
        ends.push_back(runs.size());
    }
}


using Pairs = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

// Tokens of a and b alike under a copy's renaming: equal in shape, or names that renamed maps one
// onto the other (a name the copy does not rename pairs only with itself), as commonPairs compares
// them. renamed holds, for each of a's local names, b's name it is renamed to, none32 if none.
// Pointers, not references, so that a pairing kept for its memory can be pointed at another pair of
// bodies (Pairings).
struct Alike {
    const Body* a;
    const Body* b;
    std::span<const std::uint32_t> renamed;
};

// Adds to out the longest common subsequence of alike tokens of positions x and y. Each side's
// shapes, and its names (a's as renamed onto b's), are gathered once into the thread's buffers, so
// that the table's n * m cells compare two arrays read in order, not two bodies read through the
// positions at every cell.
void commonPairs(const Alike& alike, std::span<const std::uint32_t> x, std::span<const std::uint32_t> y, Pairs& out)
{
    const std::size_t n = x.size(), m = y.size();
    thread_local std::vector<std::uint64_t> shapeX, shapeY;
    thread_local std::vector<std::uint32_t> nameX, nameY;
    shapeX.resize(n);
    nameX.resize(n);
    shapeY.resize(m);
    nameY.resize(m);
    for (std::size_t i = 0; i < n; ++i) {
        shapeX[i] = alike.a->shape[x[i]];
        const std::uint32_t local = alike.a->local[x[i]];
        nameX[i] = local == none32 ? none32 : alike.renamed[local];
    }
    for (std::size_t j = 0; j < m; ++j) {
        shapeY[j] = alike.b->shape[y[j]];
        nameY[j] = alike.b->local[y[j]];
    }
    auto same = [&](std::size_t i, std::size_t j) { return shapeX[i] == shapeY[j] || (nameX[i] != none32 && nameX[i] == nameY[j]); };
    // Alike tokens at the head of both sides are paired as the table would pair them: an alike cell
    // is the one after it plus one, and the walk below takes it. The table is then filled from head
    // on only. On `rocksdb`, sides of 32 to 63 tokens held 82% of the cells, and their first 22 of
    // 34 tokens (the shorter side's) were such a head on average.
    std::size_t head = 0;
    for (; head < n && head < m && same(head, head); ++head)
        out.emplace_back(x[head], y[head]);
    const std::size_t width = m - head + 1;
    thread_local std::vector<std::uint16_t> table;
    if (table.size() < (n - head + 1) * width)
        table.resize((n - head + 1) * width);
    auto cell = [&](std::size_t i, std::size_t j) -> std::uint16_t& { return table[(i - head) * width + (j - head)]; };
    // Every cell is written before it is read but row n and column m, so only they start at zero.
    for (std::size_t j = head; j <= m; ++j)
        cell(n, j) = 0;
    for (std::size_t i = head; i <= n; ++i)
        cell(i, m) = 0;
    for (std::size_t i = n; i-- > head;) {
        std::uint16_t* row = &cell(i, head); // row[k] is cell(i, head + k)
        const std::uint16_t* below = row + width;
        const std::uint64_t* shapes = shapeY.data() + head;
        const std::uint32_t* names = nameY.data() + head;
        const std::uint64_t shape = shapeX[i];
        const std::uint32_t name = nameX[i];
        for (std::size_t k = m - head; k-- > 0;)
            row[k] = shapes[k] == shape || (name != none32 && name == names[k]) ? static_cast<std::uint16_t>(below[k + 1] + 1) : std::max(below[k], row[k + 1]);
    }
    for (std::size_t i = head, j = head; i < n && j < m;)
        if (same(i, j) && cell(i, j) == cell(i + 1, j + 1) + 1) {
            out.emplace_back(x[i], y[j]);
            ++i;
            ++j;
        } else if (cell(i + 1, j) >= cell(i, j + 1)) {
            ++i;
        } else {
            ++j;
        }
}

// What oneStatement asks before it reads any pairs, so that it can be asked first: the two begin
// with tokens of one kind (a keyword's, or an expression led by a name: any two names will do
// there), and the shorter is containmentBar of the longer (pairs never outnumber the shorter side).
bool mayBeOneStatement(const Body& a, std::span<const std::uint32_t> x, const Body& b, std::span<const std::uint32_t> y)
{
    return !x.empty() && !y.empty() && (a.shape[x[0]] == b.shape[y[0]] || (isName(a.shape[x[0]]) && isName(b.shape[y[0]]))) &&
           static_cast<double>(std::min(x.size(), y.size())) >= containmentBar * static_cast<double>(std::max(x.size(), y.size()));
}

// Whether pairs make positions x of a and y of b one statement written twice: mayBeOneStatement,
// and the pairs cover containmentBar of the longer and of the longer's words (names, keywords,
// literals): brackets and separators alone, as in two calls of two arguments to different functions
// with different arguments, do not make one statement.
bool oneStatement(const Body& a, std::span<const std::uint32_t> x, const Body& b, std::span<const std::uint32_t> y, const Pairs& pairs)
{
    if (!mayBeOneStatement(a, x, b, y))
        return false;
    if (static_cast<double>(pairs.size()) < containmentBar * static_cast<double>(std::max(x.size(), y.size())))
        return false;
    auto isWord = [](std::uint64_t shape) { return (shape >> 56) != tagPunctuator && (shape >> 56) != tagOther; };
    const auto wordsX = std::ranges::count_if(x, [&](std::uint32_t i) { return isWord(a.shape[i]); });
    const auto wordsY = std::ranges::count_if(y, [&](std::uint32_t j) { return isWord(b.shape[j]); });
    const auto words = std::ranges::count_if(pairs, [&](const auto& pair) { return isWord(a.shape[pair.first]); });
    return static_cast<double>(words) >= containmentBar * static_cast<double>(std::max(wordsX, wordsY));
}

// The positions of statement k: all of them, or with own set only those not in a child statement
// (its head and the brackets around its children).
void statementPositions(const Body& body, std::uint32_t k, bool own, std::vector<std::uint32_t>& out)
{
    out.clear();
    const Statement& statement = body.statements[k];
    std::uint32_t child = k + 1 < body.statements.size() && body.statements[k + 1].parent == k ? k + 1 : none32; // tree order
    for (std::uint32_t p = statement.first; p <= statement.last; ++p) {
        if (own && child != none32 && p == body.statements[child].first) {
            p = body.statements[child].last;
            child = body.statements[child].next;
            continue;
        }
        out.push_back(p);
    }
}

// Sorts pairs and keeps those strictly after the last kept on both sides: one alignment. Pairs come
// as runs already in order, one after another (a statement's own pairs and each child's, a copy and
// the statements grown onto it, two merged copies), so the runs are merged, pass by pass, through
// the thread's buffer: the same order as a sort, as equal pairs are one value. On `rocksdb`, of 3.4
// billion pairs put in order, half came as one run and nearly all the rest as 2 to 8.
void putInOrder(Pairs& pairs)
{
    thread_local std::vector<std::size_t> starts;
    thread_local Pairs merged;
    starts.clear();
    for (std::size_t i = 0; i < pairs.size(); ++i)
        if (i == 0 || pairs[i] < pairs[i - 1])
            starts.push_back(i);
    while (starts.size() > 1) {
        merged.resize(pairs.size());
        std::size_t joined = 0; // runs after this pass, kept at the front of starts
        for (std::size_t r = 0; r < starts.size(); r += 2) {
            const std::size_t from = starts[r], middle = r + 1 < starts.size() ? starts[r + 1] : pairs.size();
            const std::size_t to = r + 2 < starts.size() ? starts[r + 2] : pairs.size();
            std::merge(pairs.begin() + static_cast<std::ptrdiff_t>(from), pairs.begin() + static_cast<std::ptrdiff_t>(middle), pairs.begin() + static_cast<std::ptrdiff_t>(middle),
                       pairs.begin() + static_cast<std::ptrdiff_t>(to), merged.begin() + static_cast<std::ptrdiff_t>(from));
            starts[joined++] = from;
        }
        starts.resize(joined);
        std::ranges::copy(merged, pairs.begin());
    }
    std::size_t kept = 0;
    for (const auto& pair : pairs)
        if (kept == 0 || (pair.first > pairs[kept - 1].first && pair.second > pairs[kept - 1].second))
            pairs[kept++] = pair;
    pairs.resize(kept);
}

// Statements of a and b paired as trees, and the pairs of each pair of statements found to be one
// statement written twice (none for a pair found not to be), so that each pair is weighed once.
// The memo of treePairs: known maps a pair of statements (ka << 32 | kb) to its entry in results,
// an entry being its pairs' place in arena, or an offset of none for statements that do not pair.
// One table and one arena for all entries: a node and a vector for each, they were most of the
// allocation left in `rocksdb`'s refinement after its frames were reused.
struct TreePairing {
    struct Result {
        std::size_t offset;
        std::size_t length;
    };
    static constexpr std::size_t unpaired = ~std::size_t{ 0 };
    Alike alike;
    KeyTable known;
    std::vector<Result> results;
    Pairs arena;
};

using PairsView = std::optional<std::span<const std::pair<std::uint32_t, std::uint32_t>>>;

// Whether statement ka of a and kb of b are one statement written twice, as trees: their own tokens
// (head, brackets, `else`) paired as a common subsequence, their child statements aligned in order
// where each child pair is itself one statement written twice (the alignment covering the most
// tokens), the children's pairs covering containmentBar of the larger side's children, and all the
// pairs together passing oneStatement. Read on two option chains sharing one branch: paired as flat
// tokens, the rest of each chain (`else if (equal(arg, ...))` written over and over) passed as one
// statement edited though no branch of it was alike. If so, the pairs are added to matched, and to
// exact when every token of both paired.
bool pairTrees(TreePairing& pairing, std::uint32_t ka, std::uint32_t kb, Pairs& matched, Pairs& exact);

// The buffers of one level of treePairs' recursion, kept by the thread and reused: built afresh at
// each call, their growth was a tenth of `rocksdb`'s samples (`forge cpu --sample-child`, --jobs
// 8).
struct TreeFrame {
    std::vector<std::uint32_t> x, y, part, ownX, ownY, ca, cb;
    std::vector<std::size_t> best;
    Pairs pairs;
};

// Statements ka and kb's pairs, none if they are not one statement written twice. The view is into
// pairing's arena: read it before treePairs is called again.
PairsView treePairs(TreePairing& pairing, std::uint32_t ka, std::uint32_t kb)
{
    const std::uint64_t key = std::uint64_t{ ka } << 32 | kb;
    auto view = [&](std::uint32_t entry) -> PairsView {
        const TreePairing::Result& r = pairing.results[entry];
        if (r.offset == TreePairing::unpaired)
            return std::nullopt;
        return std::span(pairing.arena.data() + r.offset, r.length);
    };
    if (const std::uint32_t found = pairing.known.find(key); found != KeyTable::none)
        return view(found);
    const Body &a = *pairing.alike.a, &b = *pairing.alike.b;
    // One frame for each level of the recursion; a frame's address stays put as deeper ones are
    // added.
    thread_local std::vector<std::unique_ptr<TreeFrame>> frames;
    thread_local std::size_t depth = 0;
    if (depth == frames.size())
        frames.push_back(std::make_unique<TreeFrame>());
    TreeFrame& frame = *frames[depth];
    ++depth;
    struct Leave {
        std::size_t& depth;
        ~Leave() { --depth; }
    } leave{ depth };
    auto& [x, y, part, ownX, ownY, ca, cb, best, pairs] = frame;
    statementPositions(a, ka, false, x);
    statementPositions(b, kb, false, y);
    bool paired = false;
    // mayBeOneStatement before any subsequence: it changes no result, only the time. Without it,
    // pairing every pair of children cost AMReX's refining 3.95 s against 1.79 s.
    if (std::max(x.size(), y.size()) <= statementPairTokens && mayBeOneStatement(a, x, b, y)) {
        pairs.clear();
        auto firstChild = [](const Body& body, std::uint32_t k) {
            return k + 1 < body.statements.size() && body.statements[k + 1].parent == k ? k + 1 : none32; // tree order
        };
        // A chain is one node: labels written one after another (`case 'S': case 'E':`), which nest
        // in the tree each holding the next, and an `if` with its `else if`s, which nest the same
        // way. The node's own tokens are those of every link (`case 'S':` and `case 'E':`; each `if
        // (...)` and `else`), and its children the links' other children (the labelled statement;
        // each branch), so that one label pairs with two and branches pair as one list. A node
        // whose links hold one child, a braced block (an `if` with no `else`, a loop, a case), is
        // not two levels: the block's braces are the node's own tokens and its statements the
        // node's children, so that the head counts with what the block holds. As two levels, a
        // block one copy extends by a run of statements had its braces alone for own tokens and
        // failed the bars (`readPci` against `readUsb` in Forge's `hardware.cpp`, six statements
        // more), and the function split into fragments around it.
        auto chain = [&](const Body& body, std::uint32_t k, std::vector<std::uint32_t>& own, std::vector<std::uint32_t>& children, std::size_t& tokens) {
            own.clear();
            children.clear();
            tokens = 0;
            while (k != none32) {
                statementPositions(body, k, true, part);
                own.insert(own.end(), part.begin(), part.end());
                const Statement& link = body.statements[k];
                const std::uint32_t first = firstChild(body, k);
                std::uint32_t next = none32;
                for (std::uint32_t c = first; c != none32; c = body.statements[c].next) {
                    const Statement& child = body.statements[c];
                    if (child.chained || (link.label && child.label && c == first)) {
                        next = c;
                        continue;
                    }
                    children.push_back(c);
                    tokens += child.last - child.first + 1;
                }
                k = next;
            }
            if (children.size() == 1 && body.statements[children[0]].compound) {
                const std::uint32_t block = children[0];
                statementPositions(body, block, true, part);
                own.insert(own.end(), part.begin(), part.end());
                children.clear();
                tokens = 0;
                for (std::uint32_t c = firstChild(body, block); c != none32; c = body.statements[c].next) {
                    children.push_back(c);
                    tokens += body.statements[c].last - body.statements[c].first + 1;
                }
            }
        };
        std::size_t childTokensA = 0, childTokensB = 0;
        chain(a, ka, ownX, ca, childTokensA);
        chain(b, kb, ownY, cb, childTokensB);
        commonPairs(pairing.alike, ownX, ownY, pairs);
        const std::size_t ownPairs = pairs.size();
        if (!ca.empty() && !cb.empty()) {
            // The alignment of the children covering the most paired tokens.
            const std::size_t n = ca.size(), m = cb.size();
            best.assign((n + 1) * (m + 1), 0);
            auto cell = [&](std::size_t i, std::size_t j) -> std::size_t& { return best[i * (m + 1) + j]; };
            auto weight = [&](std::size_t i, std::size_t j) -> std::size_t {
                const PairsView child = treePairs(pairing, ca[i], cb[j]);
                return child ? child->size() : 0;
            };
            for (std::size_t i = n; i-- > 0;)
                for (std::size_t j = m; j-- > 0;) {
                    const std::size_t w = weight(i, j);
                    cell(i, j) = std::max({ cell(i + 1, j), cell(i, j + 1), w > 0 ? cell(i + 1, j + 1) + w : 0 });
                }
            for (std::size_t i = 0, j = 0; i < n && j < m;) {
                const std::size_t w = weight(i, j);
                if (w > 0 && cell(i, j) == cell(i + 1, j + 1) + w) {
                    const PairsView child = treePairs(pairing, ca[i], cb[j]);
                    pairs.insert(pairs.end(), child->begin(), child->end());
                    ++i;
                    ++j;
                } else if (cell(i + 1, j) >= cell(i, j + 1)) {
                    ++i;
                } else {
                    ++j;
                }
            }
        }
        // The children have to pair as well as the whole: read on two option chains, each `else if`
        // level's own tokens (`if (equal(arg, "...")) else`) paired and carried the chain past the
        // bar though no branch below the first was alike. The bar is half of the smaller side's
        // children, as oneStatement already holds the whole to half of the larger: against the
        // larger side's, a block one copy extends by a run of statements did not pair, though every
        // statement of the other side's paired (`readPci`'s `CM_Locate_DevNodeW` block).
        const bool childrenPair = static_cast<double>(pairs.size() - ownPairs) >= containmentBar * static_cast<double>(std::min(childTokensA, childTokensB));
        putInOrder(pairs);
        paired = childrenPair && oneStatement(a, x, b, y, pairs);
    }
    const std::uint32_t entry = static_cast<std::uint32_t>(pairing.results.size());
    if (paired) {
        pairing.results.push_back({ pairing.arena.size(), pairs.size() });
        pairing.arena.insert(pairing.arena.end(), pairs.begin(), pairs.end());
    } else {
        pairing.results.push_back({ TreePairing::unpaired, 0 });
    }
    pairing.known.put(key, entry);
    return view(entry);
}

// The tree pairings of one pair of bodies, one for each renaming its copies bring: treePairs reads
// only the two bodies and the renaming, so copies of one pair that rename alike share what is
// known. Against a memo for each copy, refining took AMReX 1.56 s against 1.74 and libgit2 10.49
// against 10.89 (minimum of three, --jobs 8), with the same output; `rocksdb` did not change (its
// 11.8 million grown copies missed the memo 63 million times either way).
// One Pairings serves a thread's pairs one after another (clear between them): the entries of the
// current pair are the first `used`, and every entry keeps its vectors, memo and arena from pair to
// pair, so a pair's pairings are not allocated afresh. Built and freed for each pair (entries,
// their memos and arenas growing, then freed), they were 2,190 of the 55,742 samples of `rocksdb`'s
// refining (`forge cpu --sample-child`, --jobs 8, on the build before this change).
struct Pairings {
    struct Entry {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> key; // the renaming, by a's name
        std::vector<std::uint32_t> renamed;                       // the same, as Alike reads it
        TreePairing pairing{ Alike{ nullptr, nullptr, {} }, {}, {}, {} };
        std::uint32_t next = KeyTable::none; // the entry made before it whose key hashed alike
    };
    std::vector<std::unique_ptr<Entry>> entries;
    std::size_t used = 0;
    KeyTable byHash; // a key's hash to the last entry made with it
    // Which of a's names the renaming being built has met: a name is met when its stamp is the
    // current one.
    std::vector<std::uint32_t> seen;
    std::uint32_t stamp = 0;

    // Starts on another pair of bodies.
    void clear()
    {
        used = 0;
        byHash.clearToFit();
    }

    // The pairing of a and b under the renaming that pairs (positions of a and of b) bring: each
    // name of a's that a pair maps to a different name of b's, the first such pair deciding.
    TreePairing& of(const Body& a, const Body& b, std::span<const std::pair<std::uint32_t, std::uint32_t>> pairs)
    {
        thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> renaming;
        renaming.clear();
        if (seen.size() < a.names)
            seen.resize(a.names, 0);
        if (++stamp == 0) {
            std::ranges::fill(seen, 0);
            stamp = 1;
        }
        for (const auto& [i, j] : pairs)
            if (a.local[i] != none32 && b.local[j] != none32 && a.shape[i] != b.shape[j] && seen[a.local[i]] != stamp) {
                seen[a.local[i]] = stamp;
                renaming.emplace_back(a.local[i], b.local[j]);
            }
        // By a's name: one pair for each, so sorting the pairs sorts by name.
        std::ranges::sort(renaming);
        // FNV-1a's 64-bit offset and prime over the pairs; a collision costs a comparison, never a
        // wrong entry. All ones is KeyTable's empty slot.
        std::uint64_t hash = 0xcbf29ce484222325ull;
        for (const auto& [x, y] : renaming)
            hash = (hash ^ (std::uint64_t{ x } << 32 | y)) * 0x100000001b3ull;
        if (hash == ~std::uint64_t{ 0 })
            hash = 0;
        for (std::uint32_t e = byHash.find(hash); e != KeyTable::none; e = entries[e]->next)
            if (std::ranges::equal(entries[e]->key, renaming))
                return entries[e]->pairing;
        if (used == entries.size())
            entries.push_back(std::make_unique<Entry>());
        Entry& entry = *entries[used];
        entry.key.assign(renaming.begin(), renaming.end());
        entry.renamed.assign(a.names, none32);
        for (const auto& [x, y] : entry.key)
            entry.renamed[x] = y;
        entry.pairing.alike = Alike{ &a, &b, entry.renamed };
        entry.pairing.known.clearToFit();
        entry.pairing.results.clear();
        entry.pairing.arena.clear();
        entry.next = byHash.put(hash, static_cast<std::uint32_t>(used));
        ++used;
        return entry.pairing;
    }
};

bool pairTrees(TreePairing& pairing, std::uint32_t ka, std::uint32_t kb, Pairs& matched, Pairs& exact)
{
    const PairsView pairs = treePairs(pairing, ka, kb);
    if (!pairs)
        return false;
    matched.insert(matched.end(), pairs->begin(), pairs->end());
    const Statement &x = pairing.alike.a->statements[ka], &y = pairing.alike.b->statements[kb];
    if (pairs->size() == x.last - x.first + 1 && pairs->size() == y.last - y.first + 1)
        exact.insert(exact.end(), pairs->begin(), pairs->end());
    return true;
}


// The outermost statement of body that starts at p and ends at or before last, none32 if none.
std::uint32_t statementStarting(const Body& body, std::uint32_t p, std::uint32_t last)
{
    auto at = std::ranges::lower_bound(body.statements, p, {}, &Statement::first);
    for (; at != body.statements.end() && at->first == p; ++at)
        if (at->last <= last)
            return static_cast<std::uint32_t>(at - body.statements.begin());
    return none32;
}

// The innermost statement of body whose span holds positions first to last, none32 if none does.
std::uint32_t statementAround(const Body& body, std::uint32_t first, std::uint32_t last)
{
    std::uint32_t found = none32;
    for (std::uint32_t k = 0; k < body.statements.size(); ++k) // tree order: an inner one comes later
        if (body.statements[k].first <= first && last <= body.statements[k].last)
            found = k;
    return found;
}

// Whether two copies in one function, positions firstA to lastA and firstB to lastB of body, are
// one list cut in two: the sibling statements (rows) from the earlier copy's start to the later's
// end are each one statement written twice with the next (oneStatement, names alike by order of
// first appearance in each statement: the third name of one with the third of the other), and each
// copy holds two rows or more. A list's rows differ in their names, a table, not code to merge: on
// round 1's trees, a list of ten calls on different fields cut 5 and 5, a builder chain of eleven
// rows cut 5 and 6, and seven callbacks cut 3 and 3, each read false by both readers. Not one list:
// a block of different statements written twice in a row (its statements differ from their
// neighbours), or one statement written twice (each copy one row: two calls passing the same long
// lambda).
bool oneList(const Body& body, std::uint32_t firstA, std::uint32_t lastA, std::uint32_t firstB, std::uint32_t lastB)
{
    const std::uint32_t first = std::min(firstA, firstB), last = std::max(lastA, lastB);
    const std::uint32_t around = statementAround(body, first, last); // statement 0, the body, holds all
    if (around == none32)
        return false;
    std::vector<std::uint32_t> run; // the children of around that meet first to last, in order
    for (std::uint32_t k = around + 1; k < body.statements.size() && body.statements[k].first <= body.statements[around].last; ++k)
        if (body.statements[k].parent == around && body.statements[k].last >= first && body.statements[k].first <= last)
            run.push_back(k);
    // A copy of several rows is whole rows (copies are whole sibling statements), so counting the
    // rows inside each copy is enough.
    auto rows = [&](std::uint32_t from, std::uint32_t to) {
        return std::ranges::count_if(run, [&](std::uint32_t k) { return from <= body.statements[k].first && body.statements[k].last <= to; });
    };
    if (rows(firstA, lastA) < 2 || rows(firstB, lastB) < 2)
        return false;
    // Rows are expressions led by a name (calls, assignments, stream chains), whose only statements
    // inside are those of a lambda passed (callbacks), or hold no statements: loops or branches
    // written again with other names are a block of code repeated, to merge (two loops over two
    // arrays, six alike loops in a row).
    for (const std::uint32_t k : run)
        if (k + 1 < body.statements.size() && body.statements[k + 1].parent == k && !isName(body.shape[body.statements[k].first]))
            return false;
    thread_local std::vector<std::uint32_t> x, y, namesX, namesY, renamed;
    auto names = [&](std::span<const std::uint32_t> positions, std::vector<std::uint32_t>& order) {
        order.clear();
        for (const std::uint32_t i : positions)
            if (body.local[i] != none32 && std::ranges::find(order, body.local[i]) == order.end())
                order.push_back(body.local[i]);
    };
    renamed.assign(body.names, none32);
    for (std::size_t r = 0; r + 1 < run.size(); ++r) {
        statementPositions(body, run[r], false, x);
        statementPositions(body, run[r + 1], false, y);
        if (std::max(x.size(), y.size()) > statementPairTokens) // as treePairs: commonPairs is quadratic
            return false;
        names(x, namesX);
        names(y, namesY);
        for (std::size_t n = 0; n < std::min(namesX.size(), namesY.size()); ++n)
            renamed[namesX[n]] = namesY[n];
        thread_local Pairs pairs;
        pairs.clear();
        commonPairs(Alike{ &body, &body, renamed }, x, y, pairs);
        for (const std::uint32_t name : namesX)
            renamed[name] = none32;
        if (!oneStatement(body, x, body, y, pairs))
            return false;
    }
    return true;
}

// The core of a cluster the snap to whole statements left with under half of its anchored tokens:
// the innermost statements around it on both sides, when they pair as one statement written twice
// (renamed as the cluster's anchors rename). Its exact pairs are the cluster's own. False if they
// do not pair (or, in a body paired with itself, overlap).
bool enclosingCore(const Body& a, const Body& b, bool self, std::span<const std::pair<std::uint32_t, std::uint32_t>> cluster, Pairings& pairings, Grown& core)
{
    const std::uint32_t sa = statementAround(a, cluster.front().first, cluster.back().first);
    const std::uint32_t sb = statementAround(b, cluster.front().second, cluster.back().second);
    if (sa == none32 || sb == none32)
        return false;
    const Statement &x = a.statements[sa], &y = b.statements[sb];
    if (self && !(x.last < y.first || y.last < x.first))
        return false;
    // The cluster's own tokens have to cover half of either statement. This bar is for time:
    // without it, refining took sqlite 3.96 s against 2.24, AMReX 12.01 against 8.84, Forge's tree
    // 3.83 against 1.43, and it found one label more (172 against 171) and four checks in Forge's
    // traps as one copy.
    if (static_cast<double>(cluster.size()) < containmentBar * static_cast<double>(std::max(x.last - x.first + 1, y.last - y.first + 1)))
        return false;
    thread_local Pairs unused;
    unused.clear();
    if (!pairTrees(pairings.of(a, b, cluster), sa, sb, core.pairs, unused))
        return false;
    core.firstA = x.first;
    core.lastA = x.last;
    core.firstB = y.first;
    core.lastB = y.last;
    core.exact.assign(cluster.begin(), cluster.end());
    return true;
}

// Whether statement k of body is a case of a switch that also holds positions first to last: in a
// body paired with itself, cases of one switch are each a unit of their own. Read on nektar++, a
// switch of six alike cases paired with itself grew into two alignments of two cases each, one
// shifted by a case against the other, neither a unit anyone would extract.
bool caseOfSwitchAround(const Body& body, std::uint32_t k, std::uint32_t first, std::uint32_t last)
{
    if (k == none32 || !body.statements[k].label)
        return false;
    const Statement& around = body.statements[body.statements[k].parent];
    return around.first <= first && last <= around.last;
}

// Cuts the cluster of a body paired with itself where either side meets a case of a switch that
// holds the other side (caseOfSwitchAround), so no piece spans two cases. The pieces are returned
// as wholeStatements returns its stretches: runs holds them one after another, ends[i] is one past
// piece i's last; both are the caller's buffers, reused.
void cutAtCases(const Body& body, std::span<const Anchor> cluster, std::vector<Anchor>& runs, std::vector<std::size_t>& ends)
{
    runs.clear();
    ends.clear();
    const std::uint32_t firstA = cluster.front().a, lastA = cluster.back().a + cluster.back().length - 1;
    const std::uint32_t firstB = cluster.front().b, lastB = cluster.back().b + cluster.back().length - 1;
    // Whether a case holding the other side starts in positions (from, to].
    auto caseIn = [&](std::uint32_t from, std::uint32_t to, std::uint32_t otherFirst, std::uint32_t otherLast) {
        auto at = std::ranges::upper_bound(body.statements, from, {}, &Statement::first);
        for (; at != body.statements.end() && at->first <= to; ++at)
            if (caseOfSwitchAround(body, static_cast<std::uint32_t>(at - body.statements.begin()), otherFirst, otherLast))
                return true;
        return false;
    };
    std::uint32_t lastI = 0, lastJ = 0;
    std::size_t pieceStart = 0; // the current piece's first run
    for (const Anchor& run : cluster)
        for (std::uint32_t k = 0; k < run.length; ++k) {
            const std::uint32_t i = run.a + k, j = run.b + k;
            if (runs.size() != pieceStart && (caseIn(lastI, i, firstB, lastB) || caseIn(lastJ, j, firstA, lastA))) {
                ends.push_back(runs.size());
                pieceStart = runs.size();
            }
            if (runs.size() != pieceStart && runs.back().a + runs.back().length == i && runs.back().b + runs.back().length == j)
                ++runs.back().length;
            else
                runs.push_back({ i, j, 1 });
            lastI = i;
            lastJ = j;
        }
    ends.push_back(runs.size());
}

// Grows a copy of whole statements into the edited whole: while the statements before it (or after
// it) on both sides pair as one statement written twice (pairTrees), it takes them in; when it
// holds all the statements of its parent on both sides, it takes in the parents when their own
// tokens (head, brackets) pair. A copy of a body paired with itself never comes to overlap its
// other side. Read on six repositories, copies stopped at the first statement that differed, and
// two outside readers marked them fragments of the edited whole; the snap to whole statements lost
// 11 labels to it.
void growStatements(const Body& a, const Body& b, bool self, Pairings& pairings, Grown& grown)
{
    if (a.statements.empty() || b.statements.empty())
        return;
    std::uint32_t fa = statementStarting(a, grown.firstA, grown.lastA), fb = statementStarting(b, grown.firstB, grown.lastB);
    if (fa == none32 || fb == none32)
        return;
    auto lastSibling = [](const Body& body, std::uint32_t k, std::uint32_t last) {
        for (; k != none32 && body.statements[k].last < last; k = body.statements[k].next) {
        }
        return k != none32 && body.statements[k].last == last ? k : none32;
    };
    std::uint32_t la = lastSibling(a, fa, grown.lastA), lb = lastSibling(b, fb, grown.lastB);
    if (la == none32 || lb == none32)
        return;
    // The parents' own positions and their pairs, kept by the thread: built afresh for each copy
    // and step, they grew in commonPairs at every parent taken in.
    thread_local std::vector<std::uint32_t> x, y;
    thread_local Pairs own;
    // Under the renaming of the copy's anchors.
    TreePairing& pairing = pairings.of(a, b, grown.pairs);
    auto apart = [&](std::uint32_t firstA, std::uint32_t lastA, std::uint32_t firstB, std::uint32_t lastB) {
        return !self || lastA < firstB || lastB < firstA;
    };
    // In a body paired with itself, a case of a switch holding both sides is a unit: growing
    // neither goes back past one's start nor takes the next one in.
    auto caseStop = [&](std::uint32_t ka, std::uint32_t kb) {
        return self && (caseOfSwitchAround(a, ka, grown.firstB, grown.lastB) || caseOfSwitchAround(b, kb, grown.firstA, grown.lastA));
    };
    for (;;) {
        const Statement &sfa = a.statements[fa], &sfb = b.statements[fb], &sla = a.statements[la], &slb = b.statements[lb];
        if (sfa.previous != none32 && sfb.previous != none32 && !caseStop(fa, fb)) {
            const Statement &pa = a.statements[sfa.previous], &pb = b.statements[sfb.previous];
            if (apart(pa.first, grown.lastA, pb.first, grown.lastB) && pairTrees(pairing, sfa.previous, sfb.previous, grown.pairs, grown.exact)) {
                fa = sfa.previous;
                fb = sfb.previous;
                grown.firstA = pa.first;
                grown.firstB = pb.first;
                continue;
            }
        }
        if (sla.next != none32 && slb.next != none32 && !caseStop(sla.next, slb.next)) {
            const Statement &na = a.statements[sla.next], &nb = b.statements[slb.next];
            if (apart(grown.firstA, na.last, grown.firstB, nb.last) && pairTrees(pairing, sla.next, slb.next, grown.pairs, grown.exact)) {
                la = sla.next;
                lb = slb.next;
                grown.lastA = na.last;
                grown.lastB = nb.last;
                continue;
            }
        }
        if (fa == 0 || fb == 0 || sfa.previous != none32 || sfb.previous != none32 || sla.next != none32 || slb.next != none32)
            break;
        // The copy holds all of its parents' statements: it takes the parents in when their own
        // tokens (head, brackets) pair. A copy never takes in a statement that does not pair: two
        // outside readers marked such regions cut wrong.
        const std::uint32_t pa = sfa.parent, pb = sfb.parent;
        statementPositions(a, pa, true, x);
        statementPositions(b, pb, true, y);
        own.clear();
        if (std::max(x.size(), y.size()) <= statementPairTokens)
            commonPairs(pairing.alike, x, y, own);
        if (!apart(a.statements[pa].first, a.statements[pa].last, b.statements[pb].first, b.statements[pb].last) || !oneStatement(a, x, b, y, own))
            break;
        grown.pairs.insert(grown.pairs.end(), own.begin(), own.end());
        if (own.size() == x.size() && x.size() == y.size()) // the parents' own tokens all paired
            grown.exact.insert(grown.exact.end(), own.begin(), own.end());
        fa = la = pa;
        fb = lb = pb;
        grown.firstA = a.statements[pa].first;
        grown.lastA = a.statements[pa].last;
        grown.firstB = b.statements[pb].first;
        grown.lastB = b.statements[pb].last;
    }
    // Pairs strictly in order on both sides (the copy's own anchors and the subsequences agree).
    putInOrder(grown.pairs);
    putInOrder(grown.exact);
}

// Whether x and r are an intended C++ pair, one job C++ asks to be written more than once: a const
// and a non-const accessor (bodies equal in shape up to renaming whose declarations differ in their
// `const`s); the copy or move constructor and the copy or move assignment of one class; or two
// explicit specialisations of one template (specialOf). Never by name: functions named as twins
// (`_cpu` and `_gpu`, 1D and 2D, `Inline` and `NN`) are copies to merge.
bool intendedPair(const Body& x, const Body& r)
{
    if (x.consts != r.consts && x.shape.size() == r.shape.size() && renamed(x) == renamed(r))
        return true;
    if (x.specialKey == 0 || x.specialKey != r.specialKey)
        return false;
    return (x.special == Special::specialisation && r.special == Special::specialisation) ||
           (x.special == Special::constructor && r.special == Special::assignment) || (x.special == Special::assignment && r.special == Special::constructor);
}

void place(JsonWriter& json, const Body& body, std::uint32_t first, std::uint32_t last)
{
    json.beginObject().key("file").string(body.path).key("first").integer(body.line[first]).key("last").integer(body.line[last]).endObject();
}

} // namespace

int sourceMatch(const SourceMatchRequest& request, Sink out, Sink err)
{
    const unsigned jobs = request.jobs;
    const auto started = std::chrono::steady_clock::now();
    Shared shared;
    shared.holdFirst = jobs >= 2 && !environmentValue("FORGE_MATCH_HOLD_FIRST_UNIT").empty();
    std::vector<Worker> workers(jobs);
    auto parsed = parseRepository(jobs, [&](const ParsedFunction& function) { readBody(function, shared, workers[function.worker]); });
    if (!parsed) {
        say(err, "forge similar: " + parsed.error() + "\n");
        return 2;
    }
    // Keep the body each claim names: the reading from the lowest-listed unit, the first of that
    // unit's readings of the place. Then set aside, counted, those of files left out.
    std::vector<Body> bodies;
    std::size_t leftOut[6] = {};                                 // functions left out, by file kind
    std::size_t textUnitCount[4] = {};                           // units read from text, by Source
    std::vector<std::pair<std::string, FileKind>> leftOutFiles; // the files they stand in, sorted
    // The repository's top and listing come with the first function read; a tree with no function
    // reads them from a session of its own, for the units read from text.
    if (shared.root.empty()) {
        SourceSession session;
        if (session.start())
            if (const auto sources = session.sources())
                for (const std::string& source : *sources)
                    if (const std::string_view relative = session.shown(source); relative.size() < source.size()) {
                        shared.root = source.substr(0, source.size() - relative.size());
                        shared.listing.emplace_back(relative);
                    }
        shared.submodules = shared.root.empty() ? std::vector<std::string>() : submodulesOf(shared.root);
    }
    // The units read from each listed file's text (textBodies), in listing order.
    std::vector<std::vector<Body>> textOf(shared.listing.size());
    if (!shared.root.empty())
        forEachIndex(shared.listing.size(), jobs, [&](std::size_t f) { textOf[f] = textBodies(shared, shared.listing[f]); });
    // The repository's files whose heads credit them to another project, by path: their own code
    // becomes FileKind::credited.
    std::vector<std::pair<std::string, std::string_view>> credited;
    if (!shared.root.empty())
        credited = creditedFiles(shared.root, shared.listing);
    {
        for (Worker& worker : workers)
            for (Body& body : worker.bodies)
                bodies.push_back(std::move(body));
        workers.clear();
        std::ranges::sort(bodies, [](const Body& x, const Body& y) { return std::tie(x.path, x.offset, x.unit) < std::tie(y.path, y.offset, y.unit); });
        std::erase_if(bodies, [&](const Body& body) { return body.unit != shared.claims.at(std::uint64_t{ body.pathNumber } << 32 | body.offset); });
        bodies.erase(std::unique(bodies.begin(), bodies.end(), [](const Body& x, const Body& y) { return x.path == y.path && x.offset == y.offset; }), bodies.end());
        std::erase_if(bodies, [&](const Body& body) {
            const bool out = body.kind == FileKind::vendored || body.kind == FileKind::generated;
            leftOut[static_cast<int>(body.kind)] += out;
            if (out && (leftOutFiles.empty() || leftOutFiles.back().first != body.path))
                leftOutFiles.emplace_back(body.path, body.kind);
            return out || body.shape.empty();
        });
        // After the functions, so that what is read from text does not renumber their classes.
        for (std::vector<Body>& file : textOf)
            for (Body& body : file) {
                ++textUnitCount[static_cast<int>(body.source)];
                bodies.push_back(std::move(body));
            }
        textOf.clear();
        for (Body& body : bodies)
            if (body.kind == FileKind::own && std::ranges::binary_search(credited, body.path, {}, &std::pair<std::string, std::string_view>::first))
                body.kind = FileKind::credited;
    }
    // Spelling and path numbers were handed out in the order the workers met them: number both by
    // their text instead, so that nothing after this (fingerprints, winnowing's least hash, ties in
    // every sort) depends on the threads. Read on sqlite: groups and pair counts changed from run
    // to run at --jobs 2 and over, while --jobs 1 repeated exactly. A spelling is numbered among
    // those the kept bodies use, not all met: a reading a lower-listed unit's claim then replaced
    // meets spellings or not as the threads fall, and numbered among all met, every later
    // spelling's number (and so every fingerprint) moved with them (sqlite: every body's shape
    // differed between --jobs 1 and 3). Paths are only compared, never hashed, so their order alone
    // matters. A keyword's rank is compared, and hashed only through keywordText (windowHash).
    std::vector<std::uint64_t> keywordText;
    {
        constexpr std::uint64_t value = (std::uint64_t{ 1 } << 56) - 1;
        std::vector<bool> used(shared.spellingCount);
        for (const Body& body : bodies) {
            if (body.name != none32)
                used[body.name] = true;
            for (std::size_t i = 0; i < body.shape.size(); ++i) {
                const std::uint64_t tag = body.shape[i] >> 56;
                if (tag == tagName || tag == tagKeyword)
                    used[body.shape[i] & value] = true;
                if (tag != tagCall)
                    used[body.spelling[i]] = true;
            }
        }
        std::vector<std::uint32_t> byText;
        for (std::uint32_t k = 0; k < used.size(); ++k)
            if (used[k])
                byText.push_back(k);
        std::ranges::sort(byText, [&](std::uint32_t x, std::uint32_t y) { return shared.spellings.text(x) < shared.spellings.text(y); });
        std::vector<std::uint32_t> spellingRank(used.size(), none32);
        keywordText.resize(byText.size());
        for (std::uint32_t r = 0; r < byText.size(); ++r) {
            spellingRank[byText[r]] = r;
            keywordText[r] = textHash(shared.spellings.text(byText[r]));
        }
        std::vector<std::pair<std::string_view, std::uint32_t>> paths;
        for (const auto& [path, number] : shared.paths)
            paths.emplace_back(path, number);
        std::ranges::sort(paths);
        std::vector<std::uint32_t> pathRank(paths.size());
        std::vector<FileKind> kinds(paths.size());
        for (std::uint32_t r = 0; r < paths.size(); ++r) {
            pathRank[paths[r].second] = r;
            kinds[r] = shared.kinds[paths[r].second];
        }
        shared.kinds = std::move(kinds);
        for (Body& body : bodies) {
            if (body.name != none32)
                body.name = spellingRank[body.name];
            body.pathNumber = pathRank[body.pathNumber];
            for (std::size_t i = 0; i < body.shape.size(); ++i) {
                const std::uint64_t tag = body.shape[i] >> 56;
                if (tag == tagName || tag == tagKeyword)
                    body.shape[i] = symbol(tag, spellingRank[body.shape[i] & value]);
                if (tag != tagCall)
                    body.spelling[i] = spellingRank[body.spelling[i]];
                body.origin[i] = std::uint64_t{ pathRank[body.origin[i] >> 32] } << 32 | (body.origin[i] & 0xFFFFFFFF);
            }
        }
    }
    const auto parsedAt = std::chrono::steady_clock::now();

    // Collapse bodies equal in shape up to renaming; the first of each class stands for it.
    std::vector<std::vector<std::uint32_t>> members;
    {
        std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> byHash;
        std::vector<std::vector<std::uint64_t>> wholes(bodies.size());
        for (std::uint32_t i = 0; i < bodies.size(); ++i) {
            wholes[i] = renamed(bodies[i]);
            std::uint64_t hash = wholes[i].size();
            for (std::uint64_t token : wholes[i])
                hash = mix(hash, token);
            auto& candidates = byHash[hash];
            std::uint32_t found = none32;
            for (std::uint32_t c : candidates)
                if (wholes[members[c][0]] == wholes[i])
                    found = c;
            if (found == none32) {
                found = static_cast<std::uint32_t>(members.size());
                members.emplace_back();
                candidates.push_back(found);
            }
            members[found].push_back(i);
        }
    }

    // Signal A over the representatives: postings as one array sorted by hash.
    struct Posting {
        std::uint64_t hash;
        std::uint32_t at;
        std::uint32_t unit; // the class
    };
    std::vector<std::vector<std::pair<std::uint64_t, std::uint32_t>>> prints(members.size());
    forEachIndex(members.size(), jobs, [&](std::size_t c) { prints[c] = fingerprints(bodies[members[c][0]].shape, keywordText); });
    std::vector<Posting> postings;
    for (std::uint32_t c = 0; c < members.size(); ++c)
        for (const auto& [hash, at] : prints[c])
            postings.push_back({ hash, at, c });
    std::ranges::sort(postings, [](const Posting& x, const Posting& y) { return std::tie(x.hash, x.unit, x.at) < std::tie(y.hash, y.unit, y.at); });
    std::size_t longestPosting = 0;
    for (std::size_t i = 0; i < postings.size();) {
        std::size_t j = i;
        while (j < postings.size() && postings[j].hash == postings[i].hash)
            ++j;
        longestPosting = std::max(longestPosting, j - i);
        i = j;
    }
    const auto searchedAt = std::chrono::steady_clock::now();

    // Refine, per class: its hits with each class listed after it (and with itself), grouped by
    // that class, then anchored. Classes are refined in parallel; their results are kept per class
    // and read in class order, so the output does not depend on the threads.
    // A copy between two class representatives: one cluster of anchors, in order on both sides, the
    // text between two of them (an edit) no longer than the copied text on either side of it. A
    // pair's anchors that do not cluster are separate copies: a block repeated in a function, a
    // block moved. Each copy passes the bar on its own. Its anchors are anchorCount runs from
    // anchorsAt in the arena of the worker that found it.
    struct Edge {
        std::uint32_t ca, cb, firstA, lastA, firstB, lastB, tokens;
        std::uint32_t worker = 0, anchorCount = 0;
        std::size_t anchorsAt = 0;
        std::uint32_t na = 0, nb = 0; // its nodes
    };
    // What each worker found, in the order it found it: the copies (edges), their anchors, and the
    // classes each class shares a fingerprint with, after it (partners). One arena for each, so no
    // copy or class allocates a vector of its own: a vector of anchors for each copy was 7.8
    // million allocations, and as many frees, in `rocksdb`'s refining. Each class is refined by one
    // worker, so its edges and partners are one range of that worker's (Found::Range), read in
    // class order.
    struct Found {
        struct Range {
            std::uint32_t worker = 0;
            std::size_t firstEdge = 0, lastEdge = 0, firstPartner = 0, lastPartner = 0;
        };
        std::vector<Edge> edges;
        std::vector<Anchor> anchors;
        std::vector<std::uint32_t> partners;
    };
    std::vector<Found> refined(jobs);
    std::vector<Found::Range> foundOf(members.size());
    auto partnersOf = [&](std::uint32_t c) {
        const Found::Range& range = foundOf[c];
        return std::span<const std::uint32_t>(refined[range.worker].partners).subspan(range.firstPartner, range.lastPartner - range.firstPartner);
    };
    std::vector<std::size_t> hitsOf(members.size());
    std::vector<std::size_t> skippedOf(members.size()); // pairs not formed for postingReach
    auto refineClass = [&](std::size_t c, Scratch& scratch, Pairings& pairings, std::uint32_t worker) {
        Found& out = refined[worker];
        foundOf[c] = { worker, out.edges.size(), 0, out.partners.size(), 0 };
        std::vector<Hit>& hits = scratch.hits;
        hits.clear();
        for (const auto& [hash, at] : prints[c]) {
            // The places after this one: later in this class, then in the classes after it.
            const auto key = [](const Posting& posting) { return std::tuple(posting.hash, posting.unit, posting.at); };
            const auto from = std::ranges::upper_bound(postings, std::tuple(hash, static_cast<std::uint32_t>(c), at), {}, key);
            const auto end = std::ranges::upper_bound(from, postings.end(), hash, {}, &Posting::hash);
            const auto reached = from + static_cast<std::ptrdiff_t>(std::min<std::size_t>(end - from, postingReach));
            skippedOf[c] += static_cast<std::size_t>(end - reached);
            for (auto at2 = from; at2 != reached; ++at2)
                hits.push_back({ at2->unit, at2->at, at });
        }
        hitsOf[c] = hits.size();
        // By class, then diagonal (atB - atA, offset by 2^31: positions in a body are under 2^31,
        // as 2^31 tokens' symbols alone would take 32 GiB), then position in a.
        radixSort<12>(hits, scratch.hitsBuffer, [](const Hit& hit, int d) {
            const std::uint32_t word = d < 4   ? hit.atA
                                       : d < 8 ? static_cast<std::uint32_t>(std::int64_t{ hit.atB } - hit.atA + (std::int64_t{ 1 } << 31))
                                               : hit.other;
            return (word >> (8 * (d % 4))) & 0xFF;
        });
        std::vector<std::pair<std::uint32_t, std::uint32_t>>& pairHits = scratch.pairHits;
        for (std::size_t i = 0; i < hits.size();) {
            const std::uint32_t other = hits[i].other;
            pairHits.clear();
            for (; i < hits.size() && hits[i].other == other; ++i)
                pairHits.emplace_back(hits[i].atA, hits[i].atB);
            out.partners.push_back(other);
            const Body& a = bodies[members[c][0]];
            const Body& b = bodies[members[other][0]];
            const bool self = other == c;
            const std::span<const Anchor> taken = anchors(a, b, self, pairHits, scratch);
            // The cluster being gathered: its anchors in scratch.cluster, its span and tokens in
            // edge.
            Edge edge{ static_cast<std::uint32_t>(c), other, 0, 0, 0, 0, 0 };
            std::vector<Anchor>& cluster = scratch.cluster;
            cluster.clear();
            // Whether a copy passes the bar: its exact pairs, or their containment in its enclosing
            // units (a statement paired only as edited widens a copy but does not lift it over).
            auto passes = [&](const Grown& copy) {
                const auto tokens = static_cast<double>(copy.exact.size());
                const double containA = tokens / a.units[enclosing(a, copy.firstA, copy.lastA)].size();
                const double containB = tokens / b.units[enclosing(b, copy.firstB, copy.lastB)].size();
                return copy.exact.size() >= anchoredTokensBar || std::max(containA, containB) >= containmentBar;
            };
            auto check = [&](const Grown& copy) {
                Edge kept{ edge.ca, edge.cb, copy.firstA, copy.lastA, copy.firstB, copy.lastB, static_cast<std::uint32_t>(copy.pairs.size()), worker, 0, out.anchors.size() };
                for (const auto& [i, j] : copy.pairs)
                    if (kept.anchorCount != 0 && out.anchors.back().a + out.anchors.back().length == i && out.anchors.back().b + out.anchors.back().length == j) {
                        ++out.anchors.back().length;
                    } else {
                        out.anchors.push_back({ i, j, 1 });
                        ++kept.anchorCount;
                    }
                out.edges.push_back(kept);
            };
            // The pair's copies of whole statements, before growing: the first `count` of the
            // thread's pool, whose vectors are kept from pair to pair.
            std::vector<Grown>& copies = scratch.grown;
            std::size_t count = 0;
            auto fresh = [&]() -> Grown& {
                if (count == copies.size())
                    copies.emplace_back();
                Grown& copy = copies[count++];
                copy.firstA = copy.lastA = copy.firstB = copy.lastB = 0;
                copy.pairs.clear();
                copy.exact.clear();
                return copy;
            };
            pairings.clear();
            // The copies of whole statements in one cluster, or its enclosing core.
            auto take = [&](std::span<const Anchor> cluster) {
                std::size_t whole = 0, tokens = 0;
                for (const Anchor& run : cluster)
                    tokens += run.length;
                wholeStatements(a, b, cluster, scratch.stretchRuns, scratch.stretchEnds);
                for (std::size_t s = 0, from = 0; s < scratch.stretchEnds.size(); from = scratch.stretchEnds[s++]) {
                    const std::span<const Anchor> runs(scratch.stretchRuns.data() + from, scratch.stretchEnds[s] - from);
                    Grown& copy = fresh();
                    copy.firstA = runs.front().a;
                    copy.firstB = runs.front().b;
                    copy.lastA = runs.back().a + runs.back().length - 1;
                    copy.lastB = runs.back().b + runs.back().length - 1;
                    for (const Anchor& run : runs)
                        for (std::uint32_t k = 0; k < run.length; ++k)
                            copy.pairs.emplace_back(run.a + k, run.b + k);
                    copy.exact = copy.pairs;
                    whole += copy.pairs.size();
                }
                if (growCopies && static_cast<double>(whole) < containmentBar * static_cast<double>(tokens)) {
                    Pairs& pairs = scratch.clusterPairs;
                    pairs.clear();
                    for (const Anchor& run : cluster)
                        for (std::uint32_t k = 0; k < run.length; ++k)
                            pairs.emplace_back(run.a + k, run.b + k);
                    if (!enclosingCore(a, b, self, pairs, pairings, fresh()))
                        --count;
                }
            };
            auto emit = [&] {
                if (cluster.empty())
                    return;
                if (self) {
                    cutAtCases(a, cluster, scratch.cutRuns, scratch.cutEnds);
                    for (std::size_t s = 0, from = 0; s < scratch.cutEnds.size(); from = scratch.cutEnds[s++])
                        take(std::span<const Anchor>(scratch.cutRuns.data() + from, scratch.cutEnds[s] - from));
                } else {
                    take(cluster);
                }
                cluster.clear();
                edge.tokens = 0;
            };
            for (const Anchor& run : taken) {
                if (!cluster.empty()) {
                    const std::uint32_t limit = std::min(edge.tokens, run.length);
                    const bool joins = run.b > edge.lastB && run.a - edge.lastA - 1 <= limit && run.b - edge.lastB - 1 <= limit &&
                                       (!self || run.a + run.length - 1 < edge.firstB);
                    if (!joins)
                        emit();
                }
                if (cluster.empty()) {
                    edge.firstA = run.a;
                    edge.firstB = run.b;
                }
                cluster.push_back(run);
                edge.tokens += run.length;
                edge.lastA = run.a + run.length - 1;
                edge.lastB = run.b + run.length - 1;
            }
            emit();
            // Each copy grown into the edited whole; copies that come to overlap on both sides are
            // one copy (growing took in the statements between them), unless in a body paired with
            // itself the one copy's sides would overlap (two alignments of repeated code: each
            // stays a copy of its own).
            for (std::size_t k = 0; k < count; ++k)
                if (growCopies)
                    growStatements(a, b, self, pairings, copies[k]);
            // Merged in place, in order of first positions: `merged` lists the copies kept.
            std::vector<std::uint32_t>& order = scratch.order;
            std::vector<std::uint32_t>& merged = scratch.merged;
            order.resize(count);
            std::iota(order.begin(), order.end(), 0u);
            std::ranges::sort(order, {}, [&](std::uint32_t k) { return std::tuple(copies[k].firstA, copies[k].firstB, k); });
            merged.clear();
            for (const std::uint32_t k : order) {
                Grown& copy = copies[k];
                if (!merged.empty()) {
                    Grown& last = copies[merged.back()];
                    const std::uint32_t lastA = std::max(last.lastA, copy.lastA), lastB = std::max(last.lastB, copy.lastB);
                    const bool apart = !self || lastA < last.firstB || lastB < last.firstA;
                    if (copy.firstA <= last.lastA && copy.firstB <= last.lastB && copy.firstB >= last.firstB && apart) {
                        last.lastA = lastA;
                        last.lastB = lastB;
                        // The union of both copies' pairs, whichever came first in the sort.
                        last.pairs.insert(last.pairs.end(), copy.pairs.begin(), copy.pairs.end());
                        last.exact.insert(last.exact.end(), copy.exact.begin(), copy.exact.end());
                        putInOrder(last.pairs);
                        putInOrder(last.exact);
                        continue;
                    }
                }
                merged.push_back(k);
            }
            for (const std::uint32_t k : merged)
                if (passes(copies[k]))
                    check(copies[k]);
        }
        foundOf[c].lastEdge = out.edges.size();
        foundOf[c].lastPartner = out.partners.size();
    };
    std::atomic<std::size_t> nextClass{ 0 };
    forEachIndex(jobs, jobs, [&](std::size_t worker) {
        Scratch scratch;
        Pairings pairings;
        for (std::size_t c = nextClass++; c < members.size(); c = nextClass++)
            refineClass(c, scratch, pairings, static_cast<std::uint32_t>(worker));
    });
    std::size_t hitCount = 0, skippedCount = 0;
    for (std::size_t h : hitsOf)
        hitCount += h;
    for (std::size_t h : skippedOf)
        skippedCount += h;
    // The edges in class order; their anchors stay in the workers' arenas.
    std::vector<Edge> edges;
    {
        std::size_t total = 0;
        for (const Found& f : refined)
            total += f.edges.size();
        edges.reserve(total);
        for (const Found::Range& range : foundOf) {
            const std::vector<Edge>& from = refined[range.worker].edges;
            edges.insert(edges.end(), from.begin() + static_cast<std::ptrdiff_t>(range.firstEdge), from.begin() + static_cast<std::ptrdiff_t>(range.lastEdge));
        }
        for (Found& f : refined)
            f.edges = {};
    }
    auto anchorsOf = [&](const Edge& edge) { return std::span<const Anchor>(refined[edge.worker].anchors).subspan(edge.anchorsAt, edge.anchorCount); };
    const auto refinedAt = std::chrono::steady_clock::now();

    // Nodes: the copied regions of each class's representative, standing for the same positions in
    // every member of the class. The sides of edges in one class are taken in order of their first
    // position; one joins the region before it when it overlaps that region's first side by half of
    // the larger of the two, so that a copy of A and B together does not join A to B.
    // A class of several members has its whole body as a region too.
    struct Node {
        std::uint32_t c, first, last;
        std::vector<std::pair<std::uint32_t, bool>> edges; // (edge, the node is its side b)
    };
    std::vector<Node> nodes;
    {
        struct Side {
            std::uint32_t c, first, last, edge; // edge none32: a class's whole body
            bool b;
        };
        std::vector<Side> sides;
        for (std::uint32_t c = 0; c < members.size(); ++c)
            if (members[c].size() > 1)
                sides.push_back({ c, 0, static_cast<std::uint32_t>(bodies[members[c][0]].shape.size() - 1), none32, false });
        for (std::uint32_t e = 0; e < edges.size(); ++e) {
            sides.push_back({ edges[e].ca, edges[e].firstA, edges[e].lastA, e, false });
            sides.push_back({ edges[e].cb, edges[e].firstB, edges[e].lastB, e, true });
        }
        std::ranges::sort(sides, [](const Side& x, const Side& y) { return std::tie(x.c, x.first, x.last, x.edge, x.b) < std::tie(y.c, y.first, y.last, y.edge, y.b); });
        Unit seed; // the first side of the current node: a side joins when it overlaps that one
        for (const Side& side : sides) {
            bool joins = false;
            if (!nodes.empty() && nodes.back().c == side.c) {
                const std::uint32_t overlap = side.first <= seed.last ? std::min(side.last, seed.last) - side.first + 1 : 0;
                joins = 2 * overlap >= std::max(side.last - side.first + 1, seed.size());
            }
            if (!joins) {
                nodes.push_back({ side.c, side.first, side.last, {} });
                seed = { side.first, side.last };
            }
            Node& node = nodes.back();
            node.last = std::max(node.last, side.last);
            if (side.edge != none32)
                (side.b ? edges[side.edge].nb : edges[side.edge].na) = static_cast<std::uint32_t>(nodes.size() - 1);
        }
        for (std::uint32_t e = 0; e < edges.size(); ++e)
            if (edges[e].na != edges[e].nb) { // overlapping repeats are one region
                nodes[edges[e].na].edges.emplace_back(e, false);
                nodes[edges[e].nb].edges.emplace_back(e, true);
            }
    }
    // Nodes are taken in order of how many bodies they reach (their class's other members and their
    // neighbours' members), then anchored tokens, then place. Each one with an edge no group covers
    // yet becomes a medoid and takes the neighbours across such edges, each by its largest edge to
    // it; the group then covers every edge between two of its nodes. So nine copies of one block
    // are one group, not 36 pairs, and every copy that passed refinement is in some group (a node
    // may be in a second group for a copy the first did not state). No chaining: a node joins
    // through an edge to the medoid only. A class of several members with no such edge is a group
    // of its own.
    auto edgeOther = [&](std::pair<std::uint32_t, bool> incident) { return incident.second ? edges[incident.first].na : edges[incident.first].nb; };
    std::vector<std::size_t> reach(nodes.size()), weight(nodes.size());
    for (std::uint32_t n = 0; n < nodes.size(); ++n) {
        reach[n] = members[nodes[n].c].size() - 1;
        for (const auto& incident : nodes[n].edges) {
            reach[n] += members[nodes[edgeOther(incident)].c].size();
            weight[n] += edges[incident.first].tokens;
        }
    }
    auto bodyOfNode = [&](std::uint32_t n) -> const Body& { return bodies[members[nodes[n].c][0]]; };
    std::vector<std::uint32_t> order(nodes.size());
    for (std::uint32_t n = 0; n < nodes.size(); ++n)
        order[n] = n;
    std::ranges::sort(order, [&](std::uint32_t x, std::uint32_t y) {
        const Body& bx = bodyOfNode(x);
        const Body& by = bodyOfNode(y);
        return std::tie(reach[y], weight[y], bx.path, bx.offset, nodes[x].first) < std::tie(reach[x], weight[x], by.path, by.offset, nodes[y].first);
    });

    // A member of a group: a body, the positions of the copy in it, the positions of the group's
    // reference it copies (from, to), how it compares with them, and its kind as shown against the
    // reference's copy (`finish`).
    struct Member {
        std::uint32_t body, first, last, from, to;
        Comparison comparison;
        Kind kind = Kind::identical;
        bool reference = false;
        bool keep = false;
    };
    struct Group {
        std::vector<Member> members;
        Kind kind = Kind::identical;
        double share = 1.0;
        std::size_t tokens = 0;
        std::size_t saving = 0;
        std::size_t statements = 0; // the parser's statements in the reference's copy, blocks not counted
        int lane = 0; // 0 production, 1 tests, examples, programs and other projects only, 2 and 3 the same under the bar
        bool acknowledged = false;  // a comment near a copy admits the copy (admitsCopy)
        // Two copies shown from their declarations (whole bodies) whose declarations are spelled
        // apart: the share, which counts the bodies' tokens alone, says so.
        bool declarationsDiffer = false;
        std::vector<Group> related; // groups of the same files (or functions), ranked below this one
    };
    std::vector<Group> groups;
    // Whether a copy is shown from its declaration: a copy of the whole body, its declaration in
    // its file. The line a copy is shown from.
    auto fromDeclaration = [](const Body& body, const Member& member) { return member.first == 0 && member.last + 1 == body.shape.size() && body.declaredLine != 0; };
    auto shownFirst = [&](const Body& body, const Member& member) { return fromDeclaration(body, member) ? body.declaredLine : body.line[member.first]; };
    std::vector<bool> programs(shared.kinds.size()); // by path number: the file defines `main`
    for (const Body& body : bodies)
        if (body.program)
            programs[body.pathNumber] = true;
    // A group's kind, share, tokens, saving, copy to keep, statements and lane, from its copies
    // (the first the reference).
    auto finish = [&](Group& group) {
        const Body& reference = bodies[group.members[0].body];
        group.kind = Kind::identical;
        group.share = 1.0;
        group.tokens = 0;
        group.saving = 0;
        group.statements = 0;
        group.declarationsDiffer = false;
        for (Member& member : group.members)
            member.keep = false;
        // The reference's copy shown: the part of it every copy copies when they all copy one (a
        // fold can take away the copies of other parts), else the region it was formed with. A copy
        // of another part is not a copy of what is shown: it is shown as edited, never identical or
        // renamed. Before, the reference was shown over the parts all its copies copied, an
        // "identical" group of 42 lines against 30 on `cpython`, 328 tokens against 316 on folly.
        Member& shown = group.members[0];
        const std::span<Member> copies = std::span(group.members).subspan(1);
        if (!copies.empty() && std::ranges::all_of(copies, [&](const Member& member) { return member.from == copies[0].from && member.to == copies[0].to; })) {
            shown.first = copies[0].from;
            shown.last = copies[0].to;
        }
        for (Member& member : copies)
            member.kind = member.from == shown.first && member.to == shown.last ? member.comparison.kind : Kind::edited;
        bool allTest = true;
        // Every copy in a different program (a file that defines `main`): programs built on their
        // own share no code to call, short of a library made for them (readers on sqlite marked
        // twelve of a top 20 arguable for that).
        bool allPrograms = true;
        bool allPairs = true; // every copy an intended pair with the reference
        for (std::size_t k = 0; k < group.members.size(); ++k) {
            const Member& member = group.members[k];
            allTest = allTest && aside(bodies[member.body].kind);
            allPrograms = allPrograms && programs[bodies[member.body].pathNumber] &&
                          std::ranges::none_of(group.members.begin(), group.members.begin() + k, [&](const Member& other) { return bodies[other.body].pathNumber == bodies[member.body].pathNumber; });
            if (k == 0)
                continue;
            allPairs = allPairs && intendedPair(bodies[member.body], reference);
            const Comparison& comparison = member.comparison;
            group.kind = std::max(group.kind, member.kind);
            group.share = std::min(group.share, comparison.anchored == 0 ? 0.0 : static_cast<double>(comparison.exact) / comparison.anchored);
            group.tokens = std::max<std::size_t>(group.tokens, comparison.written);
            const std::size_t cost = callTokens + comparison.renames + comparison.literals;
            group.saving += comparison.written > cost ? comparison.written - cost : 0;
        }
        // The copies shown from their declarations: the share says so when those are not all one.
        const std::string* shownDeclaration = nullptr;
        for (const Member& member : group.members)
            if (fromDeclaration(bodies[member.body], member)) {
                const std::string& declaration = bodies[member.body].declaration;
                group.declarationsDiffer = group.declarationsDiffer || (shownDeclaration != nullptr && *shownDeclaration != declaration);
                shownDeclaration = &declaration;
            }
        // The copy to keep: the reference unless it is test code and production code holds a copy.
        std::size_t keep = 0;
        if (aside(bodies[group.members[0].body].kind))
            for (std::size_t k = 1; k < group.members.size() && keep == 0; ++k)
                if (!aside(bodies[group.members[k].body].kind))
                    keep = k;
        group.members[keep].keep = true;
        // The statements inside the reference's copy, counted by where they end: the parser's
        // statements but blocks (a `}` or the nested lists of one initialiser are not statements),
        // or in a unit read from text, which has none, its `;`s. Statements that end on one token
        // are one (a `for` or an `if` and the one statement it holds), and a `;` whose innermost
        // open bracket is a `(` ends none (a `for`'s header; a lambda's body is braced). Before,
        // each statement of the parser counted, and a declaration and two one-line `for` loops were
        // seven statements (`json.cpp` on Forge), ranked with production code.
        {
            const auto [copyFirst, copyLast] = std::pair(group.members[0].first, group.members[0].last);
            std::vector<bool> ends(copyLast - copyFirst + 1);
            if (reference.source == Source::function) {
                for (const Statement& statement : reference.statements)
                    if (!statement.compound && statement.first >= copyFirst && statement.last <= copyLast)
                        ends[statement.last - copyFirst] = true;
            } else {
                for (std::uint32_t p = copyFirst; p <= copyLast; ++p)
                    ends[p - copyFirst] = punctuatorOf(reference.shape[p]) == Punctuator::semicolon;
            }
            std::vector<Punctuator> open; // the brackets open before each position, from the body's start
            for (std::uint32_t p = 0; p <= copyLast; ++p) {
                const Punctuator here = punctuatorOf(reference.shape[p]);
                if (p >= copyFirst && ends[p - copyFirst])
                    group.statements += open.empty() || open.back() != Punctuator::leftParen;
                if (here == Punctuator::leftParen || here == Punctuator::leftBracket || here == Punctuator::leftBrace)
                    open.push_back(here);
                else if ((here == Punctuator::rightParen || here == Punctuator::rightBracket || here == Punctuator::rightBrace) && !open.empty())
                    open.pop_back();
            }
        }
        group.lane = (group.saving < anchoredTokensBar || group.statements < statementsBar || allPairs ? 2 : 0) + (allTest || allPrograms ? 1 : 0);
    };
    std::size_t sameText = 0;  // copies set aside as one written text read twice
    std::size_t sameLines = 0; // copies set aside as standing on another copy's lines
    std::size_t splitLists = 0; // copies set aside as the rest of a list another copy is part of (oneList)
    std::vector<bool> grouped(nodes.size());
    std::vector<bool> covered(edges.size());
    std::vector<std::uint32_t> inGroup(nodes.size(), none32); // the last group a node joined
    std::uint32_t formed = 0; // groups formed, including those later dropped
    // Each group formed: its reference node, the reference's copy, and the neighbours taken (node,
    // edge). Which nodes and edges a group takes is decided here in order; its copies are compared
    // after, in parallel, as nothing compared changes what a later group takes. On `rocksdb`
    // forming the groups took 22.2 s on one thread, `compare` 8.7 s of it.
    struct Formed {
        std::uint32_t n, first, last;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> taken;
    };
    std::vector<Formed> formedGroups;
    // A group is one clone class: every copy is a copy of one region of the reference, its side of
    // the node's largest uncovered edge. An edge whose reference side does not overlap that region
    // by half of both spans stays uncovered, and the node forms a further group from it. Before
    // this, a group joined every neighbour of a node whatever part of it they copied, and two
    // readers found groups that were unions of unrelated pairs on all six repositories read. A copy
    // of a part other than the region is shown as edited (see `finish`). Taking only the edges
    // whose side is the region was tried: it made 14 to 60 percent more groups on the 20 trees, and
    // through their overlaps one place stood in two entries of a top 20 59 times against 13.
    for (std::size_t at = 0; at < order.size(); ++at) {
        const std::uint32_t n = order[at];
        std::vector<std::pair<std::uint32_t, std::uint32_t>> taken; // (node, edge)
        for (const auto& incident : nodes[n].edges) {
            const std::uint32_t m = edgeOther(incident);
            if (covered[incident.first])
                continue;
            auto found = std::ranges::find(taken, m, &std::pair<std::uint32_t, std::uint32_t>::first);
            if (found == taken.end())
                taken.emplace_back(m, incident.first);
            else if (edges[incident.first].tokens > edges[found->second].tokens)
                found->second = incident.first;
        }
        if (taken.empty() && (grouped[n] || members[nodes[n].c].size() < 2))
            continue;
        auto sideOf = [&](std::uint32_t e) {
            const bool sideB = edges[e].nb == n;
            return std::pair(sideB ? edges[e].firstB : edges[e].firstA, sideB ? edges[e].lastB : edges[e].lastA);
        };
        bool more = false; // edges left for a further group of this node
        // The reference's copy: the region, or the node's region when the group is only its class's
        // members.
        std::pair<std::uint32_t, std::uint32_t> region(nodes[n].first, nodes[n].last);
        if (!taken.empty()) {
            const auto largest = std::ranges::max_element(taken, [&](const auto& x, const auto& y) {
                return std::tuple(edges[x.second].tokens, y.second) < std::tuple(edges[y.second].tokens, x.second);
            });
            region = sideOf(largest->second);
            const auto [regionFirst, regionLast] = region;
            const auto before = taken.size();
            std::erase_if(taken, [&](const auto& entry) {
                const auto [f, l] = sideOf(entry.second);
                const std::uint32_t from = std::max(f, regionFirst), to = std::min(l, regionLast);
                const std::uint32_t common = from <= to ? to - from + 1 : 0;
                return 2 * common < l - f + 1 || 2 * common < regionLast - regionFirst + 1;
            });
            more = taken.size() < before;
        }
        if (more)
            --at; // visit this node again for the edges left

        const std::uint32_t groupNumber = formed++;
        grouped[n] = true;
        inGroup[n] = groupNumber;
        for (const auto& [m, e] : taken) {
            grouped[m] = true;
            inGroup[m] = groupNumber;
        }
        auto cover = [&](std::uint32_t k) {
            for (const auto& incident : nodes[k].edges)
                if (inGroup[edgeOther(incident)] == groupNumber)
                    covered[incident.first] = true;
        };
        cover(n);
        for (const auto& [m, e] : taken)
            cover(m);
        formedGroups.push_back({ n, region.first, region.second, std::move(taken) });
    }
    std::vector<Group> formedGroup(formedGroups.size());
    std::vector<std::array<std::size_t, 3>> setAside(formedGroups.size()); // sameText, sameLines, splitLists
    forEachIndex(formedGroups.size(), jobs, [&](std::size_t g) {
        const auto& [n, first, last, taken] = formedGroups[g];
        auto& [sameTextHere, sameLinesHere, splitListsHere] = setAside[g];
        const std::uint32_t c = nodes[n].c;
        const Body& reference = bodies[members[c][0]];
        Group& group = formedGroup[g];
        // Each copy's written tokens, sorted and distinct. A copy whose written tokens are, for
        // more than half of the smaller copy, those of a copy already in the group is that copy's
        // text read again (two expansions of one macro definition, one call site read twice): left
        // out and counted. Copies written apart share no written token.
        std::vector<std::vector<std::uint64_t>> written(1);
        for (std::uint32_t i = first; i <= last; ++i)
            written[0].push_back(reference.origin[i]);
        std::ranges::sort(written[0]);
        written[0].erase(std::unique(written[0].begin(), written[0].end()), written[0].end());
        std::vector<std::uint64_t> origins, common;
        auto add = [&](std::uint32_t body, std::uint32_t xFirst, std::uint32_t xLast, std::uint32_t rFirst, std::uint32_t rLast, std::span<const Anchor> runs) {
            Comparison comparison = compare(bodies[body], xFirst, xLast, reference, rFirst, rLast, runs, origins);
            // A whole function copied under another name is renamed, not identical: the name is
            // part of the copy (readers on sqlite and `micropython`).
            const bool whole = xFirst == 0 && xLast + 1 == bodies[body].shape.size() && rFirst == 0 && rLast + 1 == reference.shape.size();
            if (comparison.kind == Kind::identical && whole && bodies[body].name != reference.name)
                comparison.kind = Kind::renamed;
            for (const std::vector<std::uint64_t>& other : written) {
                common.clear();
                std::ranges::set_intersection(origins, other, std::back_inserter(common));
                if (common.size() * 2 > std::min(origins.size(), other.size())) {
                    ++sameTextHere;
                    return;
                }
            }
            // A copy on lines another copy in its function already stands on is a row of a table
            // repeated within a line, not code to merge: left out and counted.
            const Body& at = bodies[body];
            for (const Member& member : group.members)
                if (member.body == body && at.line[xFirst] <= at.line[member.last] && at.line[member.first] <= at.line[xLast]) {
                    ++sameLinesHere;
                    return;
                }
            // A copy that with another copy in its function spans one list (oneList) is the list
            // cut in two: left out and counted.
            for (const Member& member : group.members)
                if (member.body == body && oneList(at, xFirst, xLast, member.first, member.last)) {
                    ++splitListsHere;
                    return;
                }
            written.push_back(origins);
            group.members.push_back({ body, xFirst, xLast, rFirst, rLast, comparison });
        };
        group.members.push_back({ members[c][0], first, last, first, last, {}, Kind::identical, true });
        group.members[0].comparison.kind = Kind::identical;
        // The reference class's other members: the same positions, aligned whole.
        for (std::size_t k = 1; k < members[c].size(); ++k) {
            const Anchor whole{ first, first, last - first + 1 };
            add(members[c][k], first, last, first, last, std::span(&whole, 1));
        }
        // The neighbours: every member of each neighbour's class, along its edge's anchors (a
        // neighbour of the reference's own class is a repeat inside each of its members).
        for (const auto& [m, e] : taken) {
            const Edge& edge = edges[e];
            const bool mIsB = edge.nb == m;
            std::vector<Anchor> runs;
            for (const Anchor& run : anchorsOf(edge))
                runs.push_back(mIsB ? Anchor{ run.b, run.a, run.length } : run);
            const std::uint32_t xFirst = mIsB ? edge.firstB : edge.firstA, xLast = mIsB ? edge.lastB : edge.lastA;
            const std::uint32_t rFirst = mIsB ? edge.firstA : edge.firstB, rLast = mIsB ? edge.lastA : edge.lastB;
            for (std::uint32_t body : members[nodes[m].c])
                add(body, xFirst, xLast, rFirst, rLast, runs);
        }
        if (group.members.size() >= 2)
            finish(group);
    });
    for (std::size_t g = 0; g < formedGroup.size(); ++g) {
        sameText += setAside[g][0];
        sameLines += setAside[g][1];
        splitLists += setAside[g][2];
        if (formedGroup[g].members.size() >= 2)
            groups.push_back(std::move(formedGroup[g]));
    }
    // A group whose copies lie each inside a different copy of one larger group says nothing that
    // group does not: it is left out and counted. Copies of it that share one copy of the larger
    // group are a repeat inside that copy, and stand. Larger: more written tokens, then more
    // copies, then formed first, a total order.
    std::size_t nested = 0;
    {
        std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> groupsOf; // body: groups with a copy in it
        for (std::uint32_t g = 0; g < groups.size(); ++g)
            for (const Member& member : groups[g].members)
                if (auto& list = groupsOf[member.body]; list.empty() || list.back() != g)
                    list.push_back(g);
        auto larger = [&](std::uint32_t h, std::uint32_t g) {
            return std::tuple(groups[h].tokens, groups[h].members.size(), g) > std::tuple(groups[g].tokens, groups[g].members.size(), h);
        };
        std::vector<bool> inside(groups.size());
        std::vector<bool> used;
        for (std::uint32_t g = 0; g < groups.size(); ++g)
            for (std::uint32_t h : groupsOf[groups[g].members[0].body]) {
                if (h == g || !larger(h, g))
                    continue;
                used.assign(groups[h].members.size(), false);
                bool all = true;
                for (const Member& member : groups[g].members) {
                    bool placed = false;
                    for (std::size_t k = 0; k < groups[h].members.size() && !placed; ++k) {
                        const Member& outer = groups[h].members[k];
                        placed = !used[k] && outer.body == member.body && outer.first <= member.first && member.last <= outer.last;
                        if (placed)
                            used[k] = true;
                    }
                    all = all && placed;
                    if (!all)
                        break;
                }
                if (all) {
                    inside[g] = true;
                    break;
                }
            }
        std::vector<Group> kept;
        for (std::uint32_t g = 0; g < groups.size(); ++g)
            if (inside[g])
                ++nested;
            else
                kept.push_back(std::move(groups[g]));
        groups = std::move(kept);
    }
    // The same block found again with one copy more is one finding. Groups are taken largest first
    // (as above); one is left out and counted (`folded`) when two or more, and at least half, of
    // its copies each overlap a different copy of a larger group of its lane already kept by half
    // of their length. Two of its copies in one copy of the larger group are a repeat inside that
    // copy: the group then stands. Adding the left-out group's other copies to the larger group was
    // tried and dropped: its copies compare with their own reference, not the larger group's, and
    // readers on five repositories marked the result unions of different clone pairs (AMReX: 17
    // different stencils under one label); so was folding the groups of one set of files or one
    // tuple of functions, for the same reason.
    std::size_t folded = 0;
    std::size_t trimmed = 0; // groups that stood with fewer copies after the fold
    {
        std::vector<std::uint32_t> order(groups.size());
        std::iota(order.begin(), order.end(), 0u);
        std::ranges::sort(order, [&](std::uint32_t x, std::uint32_t y) {
            return std::tuple(groups[x].tokens, groups[x].members.size(), y) > std::tuple(groups[y].tokens, groups[y].members.size(), x);
        });
        auto overlaps = [&](const Member& x, const Member& y) {
            if (x.body != y.body)
                return false;
            const std::uint32_t from = std::max(x.first, y.first), to = std::min(x.last, y.last);
            return from <= to && 2 * (to - from + 1) >= x.last - x.first + 1;
        };
        std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> keptOfBody; // kept groups with a copy in a body
        std::vector<bool> into(groups.size());
        // A group's own copies, before any were folded into it: only they are met, so folding does
        // not chain (measured: without this, one group of Forge's took 462 copies).
        std::vector<std::size_t> own(groups.size());
        for (std::uint32_t g = 0; g < groups.size(); ++g)
            own[g] = groups[g].members.size();
        for (std::uint32_t g : order) {
            // How g's copies meet group h's: how many overlap one of h's, and whether two of them
            // overlap the same one (a repeat inside that copy, which stands as its own finding).
            std::vector<std::uint32_t> hit;
            auto meet = [&](std::uint32_t h, std::size_t& shared) {
                hit.clear();
                shared = 0;
                for (const Member& x : groups[g].members)
                    for (std::uint32_t k = 0; k < own[h]; ++k)
                        if (overlaps(x, groups[h].members[k])) {
                            ++shared;
                            hit.push_back(k);
                            break;
                        }
                std::ranges::sort(hit);
                return std::adjacent_find(hit.begin(), hit.end()) == hit.end();
            };
            std::uint32_t host = none32;
            std::size_t shared = 0;
            for (const Member& member : groups[g].members) {
                if (host != none32)
                    break;
                for (std::uint32_t h : keptOfBody[member.body])
                    if (groups[h].lane == groups[g].lane && meet(h, shared) && shared >= 2 && 2 * shared >= groups[g].members.size()) {
                        host = h;
                        break;
                    }
            }
            if (host == none32) {
                for (const Member& member : groups[g].members)
                    if (auto& list = keptOfBody[member.body]; list.empty() || list.back() != g)
                        list.push_back(g);
                continue;
            }
            // The copies the larger group already holds are taken out; the rest stand as a group of
            // their own when two or more remain, the reference among them (read on nektar++: two
            // alike cases of one switch went with a group whose other copies a larger group held).
            Group& group = groups[g];
            std::vector<Member> rest;
            for (const Member& member : group.members)
                if (std::ranges::none_of(std::span(groups[host].members).first(own[host]), [&](const Member& held) { return overlaps(member, held); }))
                    rest.push_back(member);
            if (trimFolded && rest.size() >= 2 && rest[0].body == group.members[0].body && rest[0].first == group.members[0].first) {
                group.members = std::move(rest);
                own[g] = group.members.size();
                finish(group);
                ++trimmed;
                for (const Member& member : group.members)
                    if (auto& list = keptOfBody[member.body]; list.empty() || list.back() != g)
                        list.push_back(g);
                continue;
            }
            into[g] = true;
            ++folded;
        }
        std::vector<Group> kept;
        for (std::uint32_t g = 0; g < groups.size(); ++g)
            if (!into[g])
                kept.push_back(std::move(groups[g]));
        groups = std::move(kept);
    }
    std::ranges::sort(groups, [&](const Group& x, const Group& y) {
        const Body& rx = bodies[x.members[0].body];
        const Body& ry = bodies[y.members[0].body];
        return std::tie(x.lane, x.kind, y.share, y.tokens, y.saving, rx.path, rx.offset, x.members[0].first) <
               std::tie(y.lane, y.kind, x.share, x.tokens, x.saving, ry.path, ry.offset, y.members[0].first);
    });
    // One relationship, one entry: a group between the same set of files as a higher-ranked group
    // of its lane (in one file: the same set of functions) is listed under it, each group still one
    // clone class. Readers on all six repositories read found one pair of files or functions
    // filling several places of a top 20 (folly: SpookyHash V1 and V2 in four); merging their
    // copies into one group was tried and dropped (see folding). So is a group with a copy on a
    // place of the group a higher-ranked entry was formed from, the two copies overlapping by half
    // of each, so one place is one entry more often. On the 20 trees it took the pairs of entries
    // that list one place from 283,489 to 72,216; in their top 20s such pairs were 10 with it and 9
    // without, the entries it moved under others letting in others that overlap. Tried with groups
    // taken on exact regions (see forming): joining the entries a group meets made one entry of
    // 5,058 of Forge's 6,607 groups (23,909 of 30,723 on `cpython`) through chains of overlapping
    // copies; meeting the places of every group listed under an entry, one of 4,274 on `cpython`
    // and 62 such places in the top 20s; and with these groups, meeting also those of a later group
    // larger than the entry's first, 12.
    std::size_t relatedCount = 0;
    {
        std::map<std::vector<std::uint64_t>, std::size_t> entryOf;
        std::vector<Group> entries;
        std::vector<std::uint64_t> key;
        // For each body, the copies of the group each entry was formed from: first, last and entry.
        std::unordered_map<std::uint32_t, std::vector<std::array<std::uint32_t, 3>>> placesOf;
        for (Group& group : groups) {
            key.clear();
            for (const Member& member : group.members)
                key.push_back(bodies[member.body].pathNumber);
            std::ranges::sort(key);
            key.erase(std::unique(key.begin(), key.end()), key.end());
            if (key.size() == 1) {
                key.clear();
                for (const Member& member : group.members)
                    key.push_back(std::uint64_t{ 1 } << 63 | member.body);
                std::ranges::sort(key);
                key.erase(std::unique(key.begin(), key.end()), key.end());
            }
            key.push_back(static_cast<std::uint64_t>(group.lane));
            std::uint32_t entry = none32;
            if (const auto at = entryOf.find(key); at != entryOf.end())
                entry = static_cast<std::uint32_t>(at->second);
            for (const Member& member : group.members)
                if (const auto places = placesOf.find(member.body); places != placesOf.end())
                    for (const auto& [first, last, formed] : places->second) {
                        const std::uint32_t from = std::max(first, member.first), to = std::min(last, member.last);
                        if (from <= to && 2 * (to - from + 1) >= last - first + 1 && 2 * (to - from + 1) >= member.last - member.first + 1)
                            entry = std::min(entry, formed);
                    }
            if (entry == none32) {
                entry = static_cast<std::uint32_t>(entries.size());
                entryOf.emplace(key, entry);
                for (const Member& member : group.members)
                    placesOf[member.body].push_back({ member.first, member.last, entry });
                entries.push_back(std::move(group));
            } else {
                ++relatedCount;
                entries[entry].related.push_back(std::move(group));
            }
        }
        // An entry keeps the place its best-ranked group earned; its first group is its largest,
        // and the rest follow largest first (readers on Forge found a two-line idiom heading an
        // entry whose 366-token copy stood under it).
        for (Group& entry : entries) {
            std::vector<Group> related = std::move(entry.related);
            entry.related.clear();
            const auto largest = std::ranges::max_element(related, {}, &Group::tokens);
            if (largest != related.end() && largest->tokens > entry.tokens)
                std::swap(entry, *largest);
            std::ranges::stable_sort(related, std::greater{}, &Group::tokens);
            entry.related = std::move(related);
        }
        groups = std::move(entries);
    }
    // A group is acknowledged when a comment admits a copy (admitsCopy): a comment inside a copy's
    // lines, or the comment block that ends on the line just above the line it is shown from. The
    // mark leaves the group where it ranks: a copy someone knew of is still one job written twice.
    {
        std::vector<std::optional<std::vector<std::pair<std::uint32_t, std::string>>>> commentsOf(shared.kinds.size());
        auto acknowledge = [&](auto& self, Group& group) -> void {
            for (const Member& member : group.members) {
                const Body& body = bodies[member.body];
                auto& comments = commentsOf[body.pathNumber];
                if (!comments) {
                    const auto text = readFile(shared.root + body.path);
                    comments = text ? commentLines(*text) : std::vector<std::pair<std::uint32_t, std::string>>();
                }
                const std::uint32_t first = shownFirst(body, member), last = body.line[member.last];
                auto at = std::ranges::lower_bound(*comments, first, {}, [](const auto& line) { return line.first; });
                std::string near;
                for (auto above = at; above != comments->begin() && std::prev(above)->first + 1 == (above == at ? first : above->first);)
                    near = (--above)->second + " " + near;
                for (; at != comments->end() && at->first <= last; ++at)
                    near += " " + at->second;
                group.acknowledged = group.acknowledged || admitsCopy(near);
            }
            for (Group& other : group.related)
                self(self, other);
        };
        for (Group& group : groups)
            acknowledge(acknowledge, group);
    }
    const auto done = std::chrono::steady_clock::now();
    // What is listed: with --no-tests, no entry whose copies are all in test files (a group under
    // it is between the same files); with selected lines, only an entry that has a copy on them, or
    // a group under it that has. An entry is listed whole.
    const std::size_t found = groups.size();
    if (request.noTests)
        std::erase_if(groups, [&](const Group& entry) { return std::ranges::all_of(entry.members, [&](const Member& member) { return bodies[member.body].kind == FileKind::test; }); });
    if (request.selected) {
        std::vector<const std::vector<LineRange>*> linesOf(shared.kinds.size()); // by path number
        for (const Body& body : bodies)
            if (const auto at = request.selected->find(normalizedPath(body.path)); at != request.selected->end())
                linesOf[body.pathNumber] = &at->second;
        auto onLines = [&](const Member& member) {
            const Body& body = bodies[member.body];
            const int first = static_cast<int>(shownFirst(body, member)), last = static_cast<int>(body.line[member.last]);
            return linesOf[body.pathNumber] != nullptr && std::ranges::any_of(*linesOf[body.pathNumber], [&](const LineRange& range) { return range.first <= last && first <= range.last; });
        };
        std::erase_if(groups, [&](const Group& entry) {
            return std::ranges::none_of(entry.members, onLines) && std::ranges::none_of(entry.related, [&](const Group& other) { return std::ranges::any_of(other.members, onLines); });
        });
    }
    const std::size_t returned = request.top == 0 ? groups.size() : std::min<std::size_t>(groups.size(), request.top);

    auto seconds = [](auto from, auto to) { return std::chrono::duration<double>(to - from).count(); };
    const std::size_t textUnitsRead = textUnitCount[1] + textUnitCount[2] + textUnitCount[3];
    std::size_t units = 0;
    for (const Body& body : bodies)
        units += body.units.size();
    std::size_t candidateCount = 0;
    for (const auto& group : members)
        candidateCount += group.size() * (group.size() - 1) / 2;
    for (std::uint32_t ca = 0; ca < members.size(); ++ca)
        for (std::uint32_t cb : partnersOf(ca))
            candidateCount += ca == cb ? members[ca].size() : members[ca].size() * members[cb].size();
    constexpr std::string_view laneNames[] = { "production", "tests, examples, programs and other projects", "small", "small tests, examples, programs and other projects" };
    if (!request.text) {
        JsonWriter writer;
        writer.beginObject();
        if (request.candidates) {
            writer.key("candidates").beginArray();
            auto candidate = [&](std::uint32_t x, std::uint32_t y) {
                writer.beginObject().key("a");
                place(writer, bodies[x], 0, static_cast<std::uint32_t>(bodies[x].shape.size() - 1));
                writer.key("b");
                place(writer, bodies[y], 0, static_cast<std::uint32_t>(bodies[y].shape.size() - 1));
                writer.endObject();
            };
            for (const auto& group : members)
                for (std::size_t i = 0; i < group.size(); ++i)
                    for (std::size_t j = i + 1; j < group.size(); ++j)
                        candidate(group[i], group[j]);
            for (std::uint32_t ca = 0; ca < members.size(); ++ca)
                for (std::uint32_t cb : partnersOf(ca))
                    for (std::uint32_t x : members[ca])
                        for (std::uint32_t y : members[cb])
                            if (ca != cb || x == y) // a class with itself: each body's repeats within itself
                                candidate(x, y);
            writer.endArray();
        }
        writer.key("groups").beginArray();
        auto writeGroup = [&](auto& self, const Group& group) -> void {
            writer.beginObject().key("lane").string(laneNames[group.lane]).key("kind").string(kindNames[static_cast<int>(group.kind)]);
            writer.key("share").number(group.share, 3).key("tokens").integer(group.tokens).key("saving").integer(group.saving);
            writer.key("acknowledged").boolean(group.acknowledged).key("declarationsDiffer").boolean(group.declarationsDiffer);
            writer.key("members").beginArray();
            for (const Member& member : group.members) {
                const Body& body = bodies[member.body];
                writer.beginObject().key("file").string(body.path).key("first").integer(shownFirst(body, member)).key("last").integer(body.line[member.last]);
                writer.key("keep").boolean(member.keep).key("test").boolean(body.kind == FileKind::test);
                if (!member.reference) {
                    const Comparison& comparison = member.comparison;
                    writer.key("kind").string(kindNames[static_cast<int>(member.kind)]).key("anchored").integer(comparison.anchored).key("written").integer(comparison.written);
                    writer.key("exact").integer(comparison.exact).key("literals").integer(comparison.literals).key("calls").integer(comparison.calls);
                }
                writer.endObject();
            }
            writer.endArray();
            if (!group.related.empty()) {
                writer.key("related").beginArray();
                for (const Group& other : group.related)
                    self(self, other);
                writer.endArray();
            }
            writer.endObject();
        };
        for (std::size_t g = 0; g < returned; ++g)
            writeGroup(writeGroup, groups[g]);
        writer.endArray().key("summary").beginObject();
        writer.key("seconds").number(seconds(started, done), 3).key("parseSeconds").number(seconds(started, parsedAt), 3);
        writer.key("searchSeconds").number(seconds(parsedAt, searchedAt), 3).key("refineSeconds").number(seconds(searchedAt, refinedAt), 3);
        writer.key("groupSeconds").number(seconds(refinedAt, done), 3);
        writer.key("units").integer(parsed->units).key("unreadable").integer(parsed->unreadable).key("unresolvedUnits").integer(parsed->unresolvedUnits);
        writer.key("truncatedUnits").integer(parsed->truncatedUnits).key("functions").integer(bodies.size() - textUnitsRead);
        writer.key("macroUnits").integer(textUnitCount[static_cast<int>(Source::macro)]).key("declarationUnits").integer(textUnitCount[static_cast<int>(Source::declaration)]);
        writer.key("conditionUnits").integer(textUnitCount[static_cast<int>(Source::condition)]);
        writer.key("vendored").integer(leftOut[static_cast<int>(FileKind::vendored)]).key("generated").integer(leftOut[static_cast<int>(FileKind::generated)]);
        writer.key("leftOut").beginArray();
        for (const auto& [path, kind] : leftOutFiles)
            writer.beginObject().key("file").string(path).key("kind").string(kind == FileKind::vendored ? "vendored" : "generated").endObject();
        writer.endArray();
        writer.key("credited").beginArray();
        for (const auto& [path, mark] : credited)
            writer.beginObject().key("file").string(path).key("mark").string(mark).endObject();
        writer.endArray();
        writer.key("matchUnits").integer(units).key("classes").integer(members.size()).key("postings").integer(postings.size());
        writer.key("longestPosting").integer(longestPosting).key("hits").integer(hitCount).key("hitsNotFormed").integer(skippedCount).key("candidates").integer(candidateCount);
        writer.key("pairs").integer(edges.size()).key("sameText").integer(sameText).key("sameLines").integer(sameLines).key("splitLists").integer(splitLists).key("nested").integer(nested).key("folded").integer(folded).key("trimmed").integer(trimmed).key("related").integer(relatedCount).key("groups").integer(found);
        writer.key("total").integer(groups.size()).key("returned").integer(returned);
        writer.endObject().endObject();
        say(out, writer.text() + "\n");
    } else {
        std::string text;
        // A group's header and copies; a related group is indented under its entry, marked `+`.
        auto describe = [&](const Group& group, std::string_view indent) {
            text += kindNames[static_cast<int>(group.kind)];
            text += ", ";
            appendCount(text, group.members.size());
            text += " copies, ";
            appendCount(text, group.tokens);
            text += " tokens, ";
            appendCount(text, static_cast<std::size_t>(group.share * 100 + 0.5));
            text += group.declarationsDiffer ? "% spelled alike in the bodies; the declarations differ" : "% spelled alike";
            if (group.acknowledged)
                text += ", acknowledged in a comment";
            if (group.lane != 0) {
                text += " (";
                text += laneNames[group.lane];
                text += ")";
            }
            text += "\n";
            for (const Member& member : group.members) {
                const Body& body = bodies[member.body];
                text += indent;
                text += body.path;
                text += ":";
                appendCount(text, shownFirst(body, member));
                text += "-";
                appendCount(text, body.line[member.last]);
                if (member.keep)
                    text += "  keep";
                if (!member.reference && member.kind != group.kind) {
                    text += "  ";
                    text += kindNames[static_cast<int>(member.kind)];
                }
                text += "\n";
            }
        };
        for (std::size_t g = 0; g < returned; ++g) {
            appendCount(text, g + 1);
            text += ". ";
            describe(groups[g], "   ");
            for (const Group& other : groups[g].related) {
                text += "   + ";
                describe(other, "     ");
            }
        }
        say(out, text);
    }
    std::string status = "forge similar: ";
    const std::pair<std::size_t, std::string_view> counts[] = { { parsed->units, " units (" },
                                                                { parsed->unresolvedUnits, " with a header not found, " },
                                                                { parsed->truncatedUnits, " cut short, " },
                                                                { parsed->unreadable, " unreadable), " },
                                                                { bodies.size() - textUnitsRead, " functions (" },
                                                                { leftOut[static_cast<int>(FileKind::vendored)], " vendored and " },
                                                                { leftOut[static_cast<int>(FileKind::generated)], " generated left out), " },
                                                                { textUnitsRead, " units read from text, " },
                                                                { members.size(), " classes, " },
                                                                { hitCount, " hits, " },
                                                                { edges.size(), " pairs, " },
                                                                { found, " groups, " },
                                                                { groups.size(), " listed in " } };
    for (const auto& [value, label] : counts) {
        appendCount(status, value);
        status += label;
    }
    char secondsText[32];
    const auto [end, error] = std::to_chars(secondsText, secondsText + sizeof(secondsText), seconds(started, done), std::chars_format::fixed, 1);
    status.append(secondsText, end);
    status += " s\n";
    if (skippedCount != 0) {
        status += "forge similar: ";
        appendCount(status, skippedCount);
        status += " pairs of places of one fingerprint not formed: each place pairs with at most the ";
        appendCount(status, postingReach);
        status += " after it\n";
    }
    if (!parsed->walk.empty())
        status += "forge similar: " + parsed->walk + "\n";
    for (const std::string& note : parsed->missingHeaders)
        status += "forge similar: " + note + "\n";
    say(err, status);
    // When the process ends with the command, the containers that take longest to free go back with
    // its memory instead of one allocation at a time: freeing them took 0.31 s of `rocksdb`'s 69 s
    // (--jobs 8; all of sourceMatch's freeing 0.33 s, and 1.06 s before each copy's anchors moved
    // into the workers' arenas). Tests run the command in-process and free them.
    leaveUnfreed(std::move(bodies), std::move(prints), std::move(refined), std::move(edges), std::move(nodes), std::move(groups), std::move(formedGroups), std::move(formedGroup));
    return 0;
}
