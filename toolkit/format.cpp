// forge's per-file text decoding: byte-order mark, UTF-8 validation and line endings, applied before
// `forge format`'s clang-format and comment passes and undone when the result is written back; the
// Myers line diff that finds which lines changed since HEAD; and the fixpoint loop that drives
// clang-format and the comment reflow over a file (design "Per file", "Changed-lines mode").
#include "forge.h"

#include <algorithm>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
// A UTF-8 byte-order mark.
constexpr std::string_view bomBytes = "\xEF\xBB\xBF";

// Whether byte is a UTF-8 continuation byte (10xxxxxx).
bool isContinuation(unsigned char byte)
{
    return (byte & 0xC0) == 0x80;
}

} // namespace

std::optional<std::size_t> firstInvalidUtf8Offset(std::string_view bytes)
{
    std::size_t n = bytes.size();
    std::size_t i = 0;
    while (i < n)
    {
        unsigned char lead = static_cast<unsigned char>(bytes[i]);
        std::size_t len;
        if (lead <= 0x7F)
            len = 1;
        else if (lead <= 0xBF || lead == 0xC0 || lead == 0xC1 || lead >= 0xF5)
            return i;
        else if (lead <= 0xDF)
            len = 2;
        else if (lead <= 0xEF)
            len = 3;
        else
            len = 4;

        for (std::size_t k = 1; k < len; ++k)
        {
            if (i + k >= n || !isContinuation(static_cast<unsigned char>(bytes[i + k])))
                return i;
        }
        if (len >= 2)
        {
            unsigned char second = static_cast<unsigned char>(bytes[i + 1]);
            if ((lead == 0xE0 && second < 0xA0) || (lead == 0xF0 && second < 0x90))
                return i; // overlong
            if (lead == 0xED && second >= 0xA0)
                return i; // surrogate
            if (lead == 0xF4 && second >= 0x90)
                return i; // above U+10FFFF
        }
        i += len;
    }
    return std::nullopt;
}

// validateUtf8 is declared in forge.h, not kept file-local here, so inspect.cpp's PE name reading
// checks names by the same rules (inspect design, "Plus").
std::expected<void, std::string> validateUtf8(std::string_view bytes)
{
    auto bad = firstInvalidUtf8Offset(bytes);
    if (!bad)
        return {};
    std::string_view before = bytes.substr(0, *bad);
    std::size_t lineStart = before.rfind('\n');
    lineStart = lineStart == std::string_view::npos ? 0 : lineStart + 1;
    auto line = 1 + std::count(before.begin(), before.end(), '\n');
    return std::unexpected("not valid UTF-8 at line " + std::to_string(line) + ", byte " +
                           std::to_string(*bad - lineStart + 1));
}

void LineEndingCounts::add(std::string_view bytes)
{
    for (char c : bytes) {
        if (pendingCr) {
            pendingCr = false;
            if (c == '\n') {
                ++crlf;
                continue;
            }
            ++cr;
        }
        if (c == '\n')
            ++lf;
        else if (c == '\r')
            pendingCr = true;
    }
}

void LineEndingCounts::finish()
{
    if (pendingCr)
        ++cr;
    pendingCr = false;
}

namespace
{
// Converts every CRLF pair in bytes to LF and records which line endings bytes used: CRLF, LF with
// no CR before it, or both (mixed). A CR not followed by LF is ordinary text here and is copied
// through. bytes: valid UTF-8 with any byte-order mark already removed.
DecodedSource normalizeLineEndings(std::string_view bytes)
{
    LineEndingCounts counts;
    counts.add(bytes);
    counts.finish();
    DecodedSource decoded{std::string(), LineEndings::lf, false};
    decoded.lineEndings = counts.crlf > 0 && counts.lf > 0 ? LineEndings::mixed
                          : counts.crlf > 0                ? LineEndings::crlf
                                                           : LineEndings::lf;
    decoded.text.reserve(bytes.size());
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        if (bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n')
            continue; // the LF after it is copied on the next iteration
        decoded.text += bytes[i];
    }
    return decoded;
}
} // namespace

std::expected<DecodedSource, std::string> decodeSource(std::string_view bytes)
{
    bool bom = bytes.starts_with(bomBytes);
    std::string_view rest = bom ? bytes.substr(bomBytes.size()) : bytes;

    auto valid = validateUtf8(rest);
    if (!valid)
        return std::unexpected(valid.error());

    DecodedSource decoded = normalizeLineEndings(rest);
    decoded.byteOrderMark = bom;
    return decoded;
}

std::string encodeSource(std::string_view text, LineEndings lineEndings, bool byteOrderMark)
{
    std::string result;
    if (byteOrderMark)
        result += bomBytes;
    if (lineEndings == LineEndings::crlf)
    {
        for (char c : text)
        {
            if (c == '\n')
                result += '\r';
            result += c;
        }
    }
    else
    {
        result += text;
    }
    return result;
}

namespace
{
// Assigns each distinct line of text (across base and current together) a small integer id, so the
// diff below compares integers rather than strings: base and current typically repeat many lines
// (blank lines, closing braces), and every comparison then costs the same regardless of a line's
// length. Returns base's and current's lines as ids, in order.
std::pair<std::vector<int>, std::vector<int>> internLines(std::span<const std::string_view> base,
                                                           std::span<const std::string_view> current)
{
    std::unordered_map<std::string_view, int> ids;
    auto idFor = [&](std::string_view line)
    {
        auto [it, inserted] = ids.try_emplace(line, static_cast<int>(ids.size()));
        return it->second;
    };
    std::pair<std::vector<int>, std::vector<int>> result;
    result.first.reserve(base.size());
    for (std::string_view line : base)
        result.first.push_back(idFor(line));
    result.second.reserve(current.size());
    for (std::string_view line : current)
        result.second.push_back(idFor(line));
    return result;
}

// The forward and backward diagonal vectors Myers' middle-snake search needs, reused unchanged
// across every recursive call (design "Linear-space diff"): each call only reads and writes the
// indices for its own (smaller or equal) subproblem, so one allocation sized for the top-level
// problem is all the whole diff ever needs, in place of a fresh array per call.
struct DiffScratch
{
    std::vector<int> forward;
    std::vector<int> backward;
};

// A point (mx, my) that lies on some longest common subsequence's alignment of a[aLo,aHi) and
// b[bLo,bHi) (both non-empty), found where Myers' forward search from (aLo,bLo) and backward
// search from (aHi,bHi) first meet (E. Myers, "An O(ND) Difference Algorithm and Its Variations",
// 1986, section 4b, "the middle snake"). Diagonal k = x - y; a search's Vf/Vb entry for diagonal k
// is stored at index k + offset, offset being this call's own (aHi-aLo)+(bHi-bLo), so after round d
// it holds a valid value for every |k| <= d regardless of parity (each k is written every second
// round, at rounds |k|, |k|+2, ...). Both searches run every round (rather than only the parity
// that finds the minimal D first) so the overlap check below needs no odd/even case split: it is
// still exact, since a backward value from an earlier round is simply left untouched by definition.
std::pair<std::size_t, std::size_t> findMiddleSnake(const std::vector<int>& a, std::size_t aLo, std::size_t aHi,
                                                    const std::vector<int>& b, std::size_t bLo, std::size_t bHi,
                                                    DiffScratch& scratch)
{
    long n = static_cast<long>(aHi - aLo);
    long m = static_cast<long>(bHi - bLo);
    long delta = n - m;
    long offset = n + m;
    auto fwd = [&](long k) -> int& { return scratch.forward[static_cast<std::size_t>(k + offset)]; };
    auto bwd = [&](long k) -> int& { return scratch.backward[static_cast<std::size_t>(k + offset)]; };
    fwd(1) = 0;
    bwd(1) = 0;
    long maxD = (n + m + 1) / 2;
    for (long d = 0; d <= maxD; ++d)
    {
        for (long k = -d; k <= d; k += 2)
        {
            long x = (k == -d || (k != d && fwd(k - 1) < fwd(k + 1))) ? fwd(k + 1) : fwd(k - 1) + 1;
            long y = x - k;
            while (x < n && y < m && a[aLo + static_cast<std::size_t>(x)] == b[bLo + static_cast<std::size_t>(y)])
            {
                ++x;
                ++y;
            }
            fwd(k) = static_cast<int>(x);
        }
        for (long k = -d; k <= d; k += 2)
        {
            long x = (k == -d || (k != d && bwd(k - 1) < bwd(k + 1))) ? bwd(k + 1) : bwd(k - 1) + 1;
            long y = x - k;
            while (x < n && y < m &&
                  a[aLo + static_cast<std::size_t>(n - 1 - x)] == b[bLo + static_cast<std::size_t>(m - 1 - y)])
            {
                ++x;
                ++y;
            }
            bwd(k) = static_cast<int>(x);
        }
        for (long k = -d; k <= d; ++k)
        {
            long kPrime = delta - k;
            if (kPrime < -d || kPrime > d)
                continue;
            long bx = n - bwd(kPrime); // the backward search's frontier, in a's absolute coordinates
            if (fwd(k) >= bx)
            {
                long by = m - (bwd(kPrime) - kPrime);
                return {aLo + static_cast<std::size_t>(bx), bLo + static_cast<std::size_t>(by)};
            }
        }
    }
    std::unreachable(); // a middle snake always exists within maxD rounds when n>=1 and m>=1
}

// Marks, in unmatched, every 0-based index of b[bLo,bHi) that no longest common subsequence of
// a[aLo,aHi) and b[bLo,bHi) matches to a[aLo,aHi) (Myers 1986 section 4b: find the middle snake,
// recurse on both halves). Trimming a matching prefix and suffix first both speeds up the common
// case and resolves it without a middle-snake search when the two ranges are equal.
void diffRecurse(const std::vector<int>& a, std::size_t aLo, std::size_t aHi, const std::vector<int>& b,
                 std::size_t bLo, std::size_t bHi, DiffScratch& scratch, std::vector<bool>& unmatched)
{
    while (aLo < aHi && bLo < bHi && a[aLo] == b[bLo])
    {
        ++aLo;
        ++bLo;
    }
    while (aLo < aHi && bLo < bHi && a[aHi - 1] == b[bHi - 1])
    {
        --aHi;
        --bHi;
    }
    if (aLo == aHi)
    {
        for (std::size_t i = bLo; i < bHi; ++i)
            unmatched[i] = true;
        return;
    }
    if (bLo == bHi)
        return;

    auto [mx, my] = findMiddleSnake(a, aLo, aHi, b, bLo, bHi, scratch);
    diffRecurse(a, aLo, mx, b, bLo, my, scratch, unmatched);
    diffRecurse(a, mx, aHi, b, my, bHi, scratch, unmatched);
}
} // namespace

std::vector<LineRange> changedLines(std::string_view base, std::string_view current)
{
    std::vector<std::string_view> baseLines = splitLines(base);
    std::vector<std::string_view> currentLines = splitLines(current);
    auto [baseIds, currentIds] = internLines(baseLines, currentLines);

    std::vector<bool> unmatched(currentIds.size(), false);
    if (baseIds.empty() || currentIds.empty())
    {
        // A line only in base gives no range; a line only in current (including every line, when
        // base is empty: design "Changed-lines mode", whole files) is unmatched.
        std::fill(unmatched.begin(), unmatched.end(), true);
    }
    else
    {
        DiffScratch scratch;
        std::size_t bufferSize = 2 * (baseIds.size() + currentIds.size()) + 1;
        scratch.forward.assign(bufferSize, 0);
        scratch.backward.assign(bufferSize, 0);
        diffRecurse(baseIds, 0, baseIds.size(), currentIds, 0, currentIds.size(), scratch, unmatched);
    }

    std::vector<LineRange> ranges;
    for (std::size_t i = 0; i < unmatched.size();)
    {
        if (!unmatched[i])
        {
            ++i;
            continue;
        }
        std::size_t start = i;
        while (i < unmatched.size() && unmatched[i])
            ++i;
        ranges.push_back(LineRange{static_cast<int>(start + 1), static_cast<int>(i)});
    }
    return ranges;
}

namespace
{
// One pass: the lines that differ from base get clang-format, then the comment reflow runs on the
// lines that then differ from base in its output (design "Changed-lines mode"). clangFormat: its
// path. style: the --style= value. fileName: for --assume-filename, and to prefix a failure to run
// clang-format. base: the HEAD version, or empty for a whole file. Returns the pass's output, or a
// named error.
std::expected<std::string, std::string> runPass(std::string_view clangFormat, std::string_view style,
                                                 std::string_view fileName, std::string_view text, std::string_view base)
{
    std::vector<LineRange> ranges = changedLines(base, text);
    if (ranges.empty())
        return std::string(text); // no line differs from base: without --lines clang-format would format everything

    std::vector<std::string> arguments = {"--style=" + std::string(style), "--assume-filename=" + std::string(fileName)};
    for (const LineRange& range : ranges)
        arguments.push_back("--lines=" + std::to_string(range.first) + ":" + std::to_string(range.last));
    auto result = runProcess(clangFormat, arguments, text);
    if (!result)
        return std::unexpected(std::string(fileName) + ": " + result.error());
    if (result->exitCode != 0)
    {
        return std::unexpected("clang-format failed on " + std::string(fileName) + ": exit " +
                               std::to_string(result->exitCode) + ": " + std::string(trim(result->err)));
    }
    auto reflowed = reflowComments(result->out, changedLines(base, result->out));
    if (!reflowed)
        return std::unexpected(std::string(fileName) + ": " + reflowed.error());
    return std::move(*reflowed);
}
} // namespace

std::expected<std::string, std::string> formatText(std::string_view clangFormat, std::string_view style,
                                                    std::string_view fileName, std::string_view text,
                                                    std::string_view base)
{
    std::string current(text);
    for (int pass = 1; pass <= 3; ++pass)
    {
        auto passResult = runPass(clangFormat, style, fileName, current, base);
        if (!passResult)
            return std::unexpected(passResult.error());
        if (*passResult == current)
            return current;
        current = std::move(*passResult);
        if (pass == 3)
            return std::unexpected("did not converge after 3 passes: " + std::string(fileName));
    }
    std::unreachable(); // every iteration above returns: equal, error, or continue with pass < 3
}

std::expected<bool, std::string> formatFile(std::string_view clangFormat, const FormatTarget& target, bool check)
{
    auto bytes = readFile(target.path);
    if (!bytes)
        return std::unexpected(bytes.error());

    auto decoded = decodeSource(*bytes);
    if (!decoded)
        return std::unexpected(target.path + ": " + decoded.error());

    auto decodedBase = decodeSource(target.base);
    if (!decodedBase)
        return std::unexpected(target.path + ": HEAD version: " + decodedBase.error());

    auto formatted = formatText(clangFormat, target.style, target.path, decoded->text, decodedBase->text);
    if (!formatted)
        return std::unexpected(formatted.error());

    std::string encoded = encodeSource(*formatted, decoded->lineEndings, decoded->byteOrderMark);
    if (encoded == *bytes)
        return false;
    if (check)
        return true;

    auto written = replaceFileContents(target.path, encoded);
    if (!written)
        return std::unexpected(written.error());
    return true;
}

int formatFiles(std::string_view clangFormat, std::span<const FormatTarget> targets, int workers, Sink out, Sink err,
                bool check)
{
    // Each file's outcome goes in its own slot: no lock is needed while formatting, and writing the
    // outcomes afterward in slot order makes the output independent of which worker finishes first.
    std::vector<std::expected<bool, std::string>> outcomes(targets.size());
    std::atomic<std::size_t> nextIndex{0};

    auto formatNext = [&]
    {
        std::size_t i;
        while ((i = nextIndex.fetch_add(1)) < targets.size())
            outcomes[i] = formatFile(clangFormat, targets[i], check);
    };

    int threadCount = std::max(1, workers);
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(threadCount));
    for (int t = 0; t < threadCount; ++t)
        pool.emplace_back(formatNext);
    for (std::thread& thread : pool)
        thread.join();

    int changed = 0;
    int errors = 0;
    for (std::size_t i = 0; i < targets.size(); ++i)
    {
        if (!outcomes[i])
        {
            ++errors;
            say(err, "forge format: " + outcomes[i].error() + "\n");
        }
        else if (*outcomes[i])
        {
            ++changed;
            say(out, targets[i].path + "\n");
        }
    }
    int unchanged = static_cast<int>(targets.size()) - changed - errors;
    say(err, "forge format: " + std::to_string(changed) + (check ? " would change, " : " changed, ") +
             std::to_string(unchanged) + " unchanged, " +
             std::to_string(errors) + " errors\n");
    return errors > 0 || (check && changed > 0) ? 1 : 0;
}
