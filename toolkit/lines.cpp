// forge lines: print a range, the head or the tail of files or stdin byte for byte, or count their
// lines, words, bytes and blank lines (NEXT.md item 41).
#include "forge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef FORGE_TESTS
#include <cstdio>
#include <ctime>
#include <fstream>
#endif

namespace {

constexpr std::string_view linesHelp =
    "usage: forge lines [--head N | --tail N] [--json] [<file>[:<range>] | -]...\n"
    "       forge lines --count [--json] [--no-ignore] [<path> | -]...\n"
    "       forge lines --diff [-U N] <old> <new>\n"
    "\n"
    "Print lines of files or stdin byte for byte, count them, or diff two inputs.\n"
    "\n"
    "  <file>:<range>  only lines A-B (A-B), A to the end (A-), 1 to B (-B), or\n"
    "                  line A alone (A); 1-based and inclusive. The text after the\n"
    "                  last ':' is a range only when it has one of these forms, so\n"
    "                  C:\\x.txt is a plain path.\n"
    "  --head N        the first N lines of each input\n"
    "  --tail N        the last N lines of each input; a file is read backwards from\n"
    "                  its end\n"
    "  --count         lines, words, bytes and blank lines per file, then a total\n"
    "                  line; a directory is walked like forge grep (.gitignore\n"
    "                  aware, .git and links skipped), its files counted in\n"
    "                  parallel\n"
    "  --no-ignore     with --count, do not read .gitignore files\n"
    "  --diff          the unified diff (diff -u, git diff hunks) turning <old> into\n"
    "                  <new>; either may be - for stdin. Lines compare byte for byte\n"
    "                  with their endings, so CRLF against LF is a change. Exit 0\n"
    "                  when equal (no output), 1 when they differ\n"
    "  -U N            with --diff, N unchanged context lines around each change\n"
    "                  (default 3)\n"
    "  --json          JSON instead of the raw lines or the table\n"
    "  -               stdin (-:<range> for a range of it), also the input when no\n"
    "                  path is given; read to its end before output\n"
    "  -h, --help      show this help\n"
    "\n"
    "Lines end at LF. A CR is part of its line, so a CRLF file prints byte for\n"
    "byte. A final line without LF is a line, and is printed without one. With\n"
    "several inputs, \"==> <path> <==\" goes before each, and a blank line between\n"
    "them.\n"
    "Counts:\n"
    "  lines   the LF bytes, plus one when the input is not empty and does not\n"
    "          end with LF (wc -l counts only the LF bytes; PowerShell's\n"
    "          (Get-Content f).Count counts like forge)\n"
    "  words   maximal runs of bytes that are not ASCII space, \\t, \\n, \\v, \\f or\n"
    "          \\r, so a byte above 0x7F never splits a word (Git Bash's wc -w\n"
    "          also splits at byte 0xA0)\n"
    "  bytes   the size\n"
    "  blank   lines holding nothing but ASCII space, \\t, \\v, \\f or \\r\n"
    "A file found by walking a directory with a NUL byte in its first 8192 bytes is\n"
    "    binary: it is skipped and counted in skippedBinary (forge grep's rule). A\n"
    "    file named directly is always counted.\n"
    "\n"
    "--json: {\"files\":[{\"path\":...,\"lines\":[{\"line\":N,\"text\":...}]}]}, text without\n"
    "its LF or CRLF and invalid UTF-8 replaced by U+FFFD (--tail --json reads the\n"
    "whole file to number the lines).\n"
    "--count --json: {\"files\":[{\"path\":...,\"lines\":...,\"words\":...,\"bytes\":...,\n"
    "\"blank\":...}],\"total\":{...},\"skippedBinary\":N}.\n"
    "Exit 0 on success; 1 when a range reaches past the end of its input (the lines\n"
    "that exist are still printed); 2 on bad arguments or an input that cannot be\n"
    "read.\n";

// Which lines of one input to print.
struct LineSelection {
    enum class Kind {
        all,
        range,
        head,
        tail
    } kind = Kind::all;
    std::uint64_t first = 1; // range: 1-based, inclusive
    std::uint64_t last = UINT64_MAX;
    std::uint64_t count = 0; // head, tail
};

struct LinesArgs {
    bool help = false;
    bool count = false;
    bool json = false;
    bool useIgnore = true;
    bool diff = false;
    std::optional<std::uint64_t> context; // -U, with --diff
    std::optional<std::uint64_t> head;
    std::optional<std::uint64_t> tail;
    std::vector<std::pair<std::string, std::optional<LineSelection>>> inputs; // path and its range, if any
};

// A decimal number of up to 19 digits (never overflows 64 bits), or nothing.
std::optional<std::uint64_t> parseCount(std::string_view text)
{
    std::uint64_t value = 0;
    if (text.empty() || text.size() > 19 || !std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

// The range in text ("A-B", "A-", "-B" or "A"), or nothing when text has none of these forms.
// Returns an error for a form with a zero or with A > B.
std::optional<std::expected<LineSelection, std::string>> parseRange(std::string_view text)
{
    std::size_t dash = text.find('-');
    std::string_view a = text.substr(0, dash);
    std::string_view b = dash == std::string_view::npos ? std::string_view() : text.substr(dash + 1);
    auto aVal = parseCount(a);
    auto bVal = parseCount(b);
    bool aOk = aVal.has_value();
    bool bOk = bVal.has_value();
    if (dash == std::string_view::npos ? !aOk : (!(aOk || a.empty()) || !(bOk || b.empty()) || (a.empty() && b.empty())))
        return std::nullopt;
    LineSelection s;
    s.kind = LineSelection::Kind::range;
    s.first = aOk ? *aVal : 1;
    s.last = dash == std::string_view::npos ? s.first : bOk ? *bVal
                                                            : UINT64_MAX;
    if (s.first == 0 || s.last == 0)
        return std::expected<LineSelection, std::string>(std::unexpected("line numbers start at 1: '" + std::string(text) + "'"));
    if (s.first > s.last)
        return std::expected<LineSelection, std::string>(std::unexpected("range ends before it starts: '" + std::string(text) + "'"));
    return std::expected<LineSelection, std::string>(s);
}

std::expected<LinesArgs, std::string> parseLinesArgs(std::span<const std::string_view> args)
{
    LinesArgs a;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "-h" || arg == "--help") {
            a.help = true;
            return a;
        }
        if (arg == "--count")
            a.count = true;
        else if (arg == "--json")
            a.json = true;
        else if (arg == "--no-ignore")
            a.useIgnore = false;
        else if (arg == "--diff")
            a.diff = true;
        else if (arg == "-U") {
            if (i + 1 >= args.size())
                return std::unexpected("-U needs a number of context lines");
            auto n = parseCount(args[++i]);
            if (!n)
                return std::unexpected("-U needs a number of context lines, not '" + std::string(args[i]) + "'");
            a.context = *n;
        } else if (arg == "--head" || arg == "--tail") {
            if (i + 1 >= args.size())
                return std::unexpected(std::string(arg) + " needs a number of lines");
            auto n = parseCount(args[++i]);
            if (!n)
                return std::unexpected(std::string(arg) + " needs a number of lines, not '" + std::string(args[i]) + "'");
            (arg == "--head" ? a.head : a.tail) = *n;
        } else if (arg.starts_with("-") && arg != "-" && !arg.starts_with("-:"))
            return std::unexpected("unknown option '" + std::string(arg) + "'");
        else {
            std::size_t colon = arg.rfind(':');
            std::optional<LineSelection> range;
            if (colon != std::string_view::npos && colon > 0) {
                if (auto parsed = parseRange(arg.substr(colon + 1))) {
                    if (!*parsed)
                        return std::unexpected(parsed->error());
                    range = **parsed;
                    arg = arg.substr(0, colon);
                }
            }
            a.inputs.emplace_back(std::string(arg), range);
        }
    }
    if (a.head && a.tail)
        return std::unexpected("--head and --tail cannot be combined");
    bool anyRange = std::any_of(a.inputs.begin(), a.inputs.end(), [](const auto& in) { return in.second.has_value(); });
    if (a.count && (a.head || a.tail || anyRange))
        return std::unexpected("--count takes no range, --head or --tail");
    if (anyRange && (a.head || a.tail))
        return std::unexpected("a range cannot be combined with --head or --tail");
    if (!a.count && !a.useIgnore)
        return std::unexpected("--no-ignore needs --count");
    if (a.context && !a.diff)
        return std::unexpected("-U needs --diff");
    if (a.diff) {
        if (a.count || a.head || a.tail || a.json || anyRange)
            return std::unexpected("--diff takes no --count, --head, --tail, --json or range");
        if (a.inputs.size() != 2)
            return std::unexpected("--diff needs exactly two inputs, <old> and <new>");
        if (a.inputs[0].first == "-" && a.inputs[1].first == "-")
            return std::unexpected("--diff can read only one side from stdin");
    }
    return a;
}

// The byte span [begin, end) of the selected lines of bytes, and whether a range reached past the
// last line.
struct Slice {
    std::size_t begin = 0;
    std::size_t end = 0;
    bool pastEnd = false;
};

// The offset just after the next LF at or after from, or bytes.size() when there is none.
std::size_t afterNextLf(std::string_view bytes, std::size_t from)
{
    const void* lf = std::memchr(bytes.data() + from, '\n', bytes.size() - from);
    return lf == nullptr ? bytes.size() : static_cast<std::size_t>(static_cast<const char*>(lf) - bytes.data()) + 1;
}

// The number of lines in bytes: LF bytes, plus one for a final line without LF.
std::uint64_t countLinesIn(std::string_view bytes)
{
    auto lf = static_cast<std::uint64_t>(std::count(bytes.begin(), bytes.end(), '\n'));
    return lf + (!bytes.empty() && bytes.back() != '\n' ? 1 : 0);
}

// The lines of bytes that selection names. A head or range reads forward only as far as its last
// line; a tail reads backwards from the end only as far as its first line.
Slice selectLines(std::string_view bytes, const LineSelection& selection)
{
    Slice s;
    s.end = bytes.size();
    switch (selection.kind) {
    case LineSelection::Kind::all:
        return s;
    case LineSelection::Kind::tail: {
        // From the end, less the last line's own LF, back to the count-th LF: the tail starts after
        // it.
        std::size_t pos = bytes.size();
        if (pos > 0 && bytes[pos - 1] == '\n')
            --pos;
        std::uint64_t found = 0;
        while (pos > 0 && selection.count > 0) {
            if (bytes[pos - 1] == '\n' && ++found == selection.count)
                break;
            --pos;
        }
        s.begin = selection.count == 0 ? bytes.size() : pos;
        return s;
    }
    case LineSelection::Kind::head:
    case LineSelection::Kind::range:
        break;
    }
    bool head = selection.kind == LineSelection::Kind::head;
    std::uint64_t first = head ? 1 : selection.first;
    std::uint64_t wanted = head ? selection.count : selection.last - first + 1; // last >= first >= 1: no overflow
    std::size_t pos = 0;
    for (std::uint64_t line = 1; line < first && pos < bytes.size(); ++line)
        pos = afterNextLf(bytes, pos);
    s.begin = pos;
    std::uint64_t taken = 0;
    for (; taken < wanted && pos < bytes.size(); ++taken)
        pos = afterNextLf(bytes, pos);
    s.end = pos;
    // "A-" reaches past the end only when line A does not exist; any other range when it is cut
    // short.
    s.pastEnd = !head && (selection.last == UINT64_MAX ? taken == 0 : taken < wanted);
    return s;
}

// Lines, words, bytes and blank lines in one input (see the help for each definition).
struct LineCounts {
    std::uint64_t lines = 0;
    std::uint64_t words = 0;
    std::uint64_t bytes = 0;
    std::uint64_t blank = 0;
};

LineCounts countBytes(std::string_view bytes)
{
    // ASCII space, \t, \n, \v, \f and \r: wc's isspace in the C locale.
    static constexpr auto space = [] {
        std::array<bool, 256> table{};
        for (unsigned char c : std::string_view(" \t\n\v\f\r"))
            table[c] = true;
        return table;
    }();
    LineCounts c;
    c.bytes = bytes.size();
    bool inWord = false;
    bool lineHasText = false;
    for (char ch : bytes) {
        auto u = static_cast<unsigned char>(ch);
        if (u == '\n') {
            ++c.lines;
            c.blank += lineHasText ? 0 : 1;
            lineHasText = false;
            inWord = false;
        } else if (space[u]) {
            inWord = false;
        } else {
            c.words += inWord ? 0 : 1;
            inWord = true;
            lineHasText = true;
        }
    }
    if (!bytes.empty() && bytes.back() != '\n') {
        ++c.lines;
        c.blank += lineHasText ? 0 : 1;
    }
    return c;
}

// One input's bytes: a file mapped, or stdin read whole.
struct Input {
    std::string display;
    std::optional<MappedFile> mapped;
    std::string owned;
    std::string_view bytes() const { return mapped ? mapped->bytes() : std::string_view(owned); }
};

std::expected<Input, std::string> loadInput(const std::string& path, const JsonIo& io)
{
    Input in;
    if (path == "-") {
        in.display = "(stdin)";
        auto data = io.readStdin ? io.readStdin() : std::expected<std::string, std::string>(std::unexpected("stdin is not available"));
        if (!data)
            return std::unexpected(data.error());
        in.owned = std::move(*data);
        return in;
    }
    in.display = path;
    std::error_code ec;
    if (std::filesystem::is_directory(pathFromUtf8(path), ec))
        return std::unexpected(path + " is a directory (only --count walks directories)");
    auto mapped = mapFile(path);
    if (!mapped)
        return std::unexpected(mapped.error());
    in.mapped = std::move(*mapped);
    return in;
}

int runSlices(const LinesArgs& a, Sink out, Sink err, const JsonIo& io)
{
    int status = 0;
    bool several = a.inputs.size() > 1;
    JsonWriter w;
    w.beginObject().key("files").beginArray();
    bool firstShown = true;
    for (const auto& [path, range] : a.inputs) {
        auto input = loadInput(path, io);
        if (!input) {
            say(err, "forge lines: " + input.error() + "\n");
            status = 2;
            continue;
        }
        LineSelection selection;
        if (range)
            selection = *range;
        else if (a.head)
            selection = { LineSelection::Kind::head, 1, UINT64_MAX, *a.head };
        else if (a.tail)
            selection = { LineSelection::Kind::tail, 1, UINT64_MAX, *a.tail };
        std::string_view bytes = input->bytes();
        Slice slice = selectLines(bytes, selection);
        if (slice.pastEnd) {
            say(err, "forge lines: " + input->display + " has " + std::to_string(countLinesIn(bytes)) + " lines\n");
            status = std::max(status, 1);
        }
        std::string_view text = bytes.substr(slice.begin, slice.end - slice.begin);
        if (!a.json) {
            if (several)
                say(out, std::string(firstShown ? "" : "\n") + "==> " + input->display + " <==\n");
            firstShown = false;
            say(out, text);
            continue;
        }
        std::uint64_t line = selection.kind == LineSelection::Kind::range ? selection.first
                             : selection.kind == LineSelection::Kind::tail
                                 ? 1 + static_cast<std::uint64_t>(std::count(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(slice.begin), '\n'))
                                 : 1;
        w.beginObject().key("path").string(sanitizeUtf8(input->display)).key("lines").beginArray();
        for (std::size_t pos = 0; pos < text.size(); ++line) {
            std::size_t next = afterNextLf(text, pos);
            std::string_view content = text.substr(pos, next - pos);
            if (content.ends_with('\n'))
                content.remove_suffix(content.ends_with("\r\n") ? 2 : 1);
            w.beginObject().key("line").integer(line).key("text").string(sanitizeUtf8(content)).endObject();
            pos = next;
        }
        w.endArray().endObject();
    }
    if (a.json) {
        w.endArray().endObject();
        say(out, w.text() + "\n");
    }
    return status;
}

int runCount(const LinesArgs& a, Sink out, Sink err, const JsonIo& io)
{
    std::vector<std::string> paths;
    bool useStdin = a.inputs.empty();
    for (const auto& input : a.inputs) {
        if (input.first == "-")
            useStdin = true;
        else
            paths.push_back(input.first);
    }
    unsigned threads = std::min(16u, std::max(1u, std::thread::hardware_concurrency()));
    auto walked = walkPaths(paths, a.useIgnore, threads);
    if (!walked) {
        say(err, "forge lines: " + walked.error() + "\n");
        return 2;
    }
    int status = 0;
    if (walked->accessDenied > 0) {
        say(err, "forge lines: " + std::to_string(walked->accessDenied) + " paths could not be read\n");
        status = 2;
    }
    // Files named directly are always counted; files found by walking are skipped when binary.
    // Walking the named files alone (no directory, so no walk) gives their display paths as the
    // full walk shows them.
    std::vector<std::string> filePaths;
    for (const std::string& p : paths) {
        std::error_code ec;
        if (!std::filesystem::is_directory(pathFromUtf8(p), ec))
            filePaths.push_back(p);
    }
    auto namedFiles = walkPaths(filePaths, a.useIgnore, 1);
    std::set<std::string, std::less<>> namedDisplays;
    for (const WalkedFile& f : namedFiles ? namedFiles->files : std::vector<WalkedFile>())
        namedDisplays.insert(f.display);
    std::vector<bool> named(walked->files.size());
    for (std::size_t i = 0; i < walked->files.size(); ++i)
        named[i] = namedDisplays.contains(walked->files[i].display);

    enum class Outcome : std::uint8_t { counted,
                                        binary,
                                        unreadable };
    struct Result {
        Outcome outcome = Outcome::counted;
        LineCounts counts;
        std::string error;
    };
    std::vector<Result> results(walked->files.size());
    std::atomic<std::size_t> next{ 0 };
    auto worker = [&] {
        for (std::size_t i; (i = next.fetch_add(1)) < results.size();) {
            auto mapped = mapFile(walked->files[i].osPath);
            if (!mapped) {
                results[i] = { Outcome::unreadable, {}, mapped.error() };
                continue;
            }
            std::string_view bytes = mapped->bytes();
            if (!named[i] && std::memchr(bytes.data(), 0, std::min(bytes.size(), binarySniffBytes)) != nullptr)
                results[i].outcome = Outcome::binary;
            else
                results[i].counts = countBytes(bytes);
        }
    };
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < std::min<std::size_t>(threads, results.size()); ++t)
        pool.emplace_back(worker);
    worker();
    for (std::thread& t : pool)
        t.join();

    std::vector<std::pair<std::string, LineCounts>> rows;
    std::uint64_t skippedBinary = 0;
    for (std::size_t i = 0; i < results.size(); ++i) {
        if (results[i].outcome == Outcome::unreadable) {
            say(err, "forge lines: " + results[i].error + "\n");
            status = 2;
        } else if (results[i].outcome == Outcome::binary)
            ++skippedBinary;
        else
            rows.emplace_back(walked->files[i].display, results[i].counts);
    }
    if (useStdin) {
        auto input = loadInput("-", io);
        if (!input) {
            say(err, "forge lines: " + input.error() + "\n");
            return 2;
        }
        rows.emplace_back(input->display, countBytes(input->bytes()));
    }
    LineCounts total;
    for (const auto& [path, c] : rows) {
        total.lines += c.lines;
        total.words += c.words;
        total.bytes += c.bytes;
        total.blank += c.blank;
    }

    if (a.json) {
        auto counts = [](JsonWriter& w, const LineCounts& c) {
            w.key("lines").integer(c.lines).key("words").integer(c.words).key("bytes").integer(c.bytes).key("blank").integer(c.blank);
        };
        JsonWriter w;
        w.beginObject().key("files").beginArray();
        for (const auto& [path, c] : rows) {
            w.beginObject().key("path").string(sanitizeUtf8(path));
            counts(w, c);
            w.endObject();
        }
        w.endArray().key("total").beginObject();
        counts(w, total);
        w.endObject().key("skippedBinary").integer(skippedBinary).endObject();
        say(out, w.text() + "\n");
        return status;
    }
    std::array<std::size_t, 4> width{ 5, 5, 5, 5 }; // at least the headings' width
    auto fields = [](const LineCounts& c) { return std::array<std::uint64_t, 4>{ c.lines, c.words, c.bytes, c.blank }; };
    for (std::size_t k = 0; k < 4; ++k)
        width[k] = std::max(width[k], std::to_string(fields(total)[k]).size());
    std::string table;
    auto row = [&](const std::array<std::string, 4>& cells, std::string_view name) {
        for (std::size_t k = 0; k < 4; ++k)
            table += std::string(width[k] - cells[k].size() + (k == 0 ? 0 : 2), ' ') + cells[k];
        table += "  " + std::string(name) + "\n";
    };
    auto numbers = [&](const LineCounts& c) {
        auto f = fields(c);
        return std::array<std::string, 4>{ std::to_string(f[0]), std::to_string(f[1]), std::to_string(f[2]), std::to_string(f[3]) };
    };
    row({ "lines", "words", "bytes", "blank" }, "path");
    for (const auto& [path, c] : rows)
        row(numbers(c), path);
    row(numbers(total), "total");
    say(out, table);
    if (skippedBinary > 0)
        say(err, "forge lines: skipped " + std::to_string(skippedBinary) + " binary files\n");
    return status;
}

// --diff: prints the unified diff from a.inputs[0] to a.inputs[1]. Returns 0 equal, 1 different, 2
// when an input cannot be read.
int runDiff(const LinesArgs& a, Sink out, Sink err, const JsonIo& io)
{
    auto oldInput = loadInput(a.inputs[0].first, io);
    if (!oldInput) {
        say(err, "forge lines: " + oldInput.error() + "\n");
        return 2;
    }
    auto newInput = loadInput(a.inputs[1].first, io);
    if (!newInput) {
        say(err, "forge lines: " + newInput.error() + "\n");
        return 2;
    }
    std::string diff = unifiedDiff(oldInput->display, newInput->display, oldInput->bytes(), newInput->bytes(),
                                   static_cast<std::size_t>(a.context.value_or(3)));
    say(out, diff);
    return diff.empty() ? 0 : 1;
}

} // namespace

int runLinesWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    auto parsed = parseLinesArgs(args);
    if (!parsed) {
        say(err, "forge lines: " + parsed.error() + " (see forge lines --help)\n");
        return 2;
    }
    LinesArgs& a = *parsed;
    if (a.help) {
        sayHelp(out, linesHelp);
        return 0;
    }
    if (a.inputs.empty()) {
        if (io.stdinIsTty && io.stdinIsTty()) {
            say(err, "forge lines: no path given and stdin is a terminal; pass a path or pipe text on stdin\n");
            return 2;
        }
        if (!a.count)
            a.inputs.emplace_back("-", std::nullopt);
    }
    if (a.diff)
        return runDiff(a, out, err, io);
    return a.count ? runCount(a, out, err, io) : runSlices(a, out, err, io);
}

int linesCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    return runLinesWithIo(args, out, err, JsonIo{ readRealStdin, realStdinIsTty });
}

#ifdef FORGE_TESTS
namespace {

struct LinesSinkBuffer {
    std::string text;
    static void write(void* context, std::string_view value) { static_cast<LinesSinkBuffer*>(context)->text += value; }
    Sink sink() { return Sink{ this, &LinesSinkBuffer::write }; }
};

struct LinesRun {
    int code;
    std::string out;
    std::string err;
};

// Runs forge lines with args and stdin holding stdinText.
LinesRun runLines(std::vector<std::string> args, std::string stdinText = "")
{
    std::vector<std::string_view> views(args.begin(), args.end());
    LinesSinkBuffer out;
    LinesSinkBuffer err;
    JsonIo io{ [&]() -> std::expected<std::string, std::string> { return stdinText; }, [] { return false; } };
    int code = runLinesWithIo(views, out.sink(), err.sink(), io);
    return { code, out.text, err.text };
}

void writeLinesFile(const std::filesystem::path& path, std::string_view bytes)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

} // namespace

int runLinesTests()
{
    namespace fs = std::filesystem;
    int failures = 0;
    auto check = [&](bool ok, const char* expr, int line) {
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "lines test failed at line %d: %s\n", line, expr);
        }
    };
#define CHECK_LINES(expr) check(static_cast<bool>(expr), #expr, __LINE__)

    fs::path dir = fs::temp_directory_path() / ("forge-lines-test-" + std::to_string(std::hash<std::string>{}(__FILE__) ^
                                                                                     static_cast<std::size_t>(std::time(nullptr))));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    // Five lines: the second CRLF, the last without LF. The path has a drive colon on Windows.
    std::string f = pathToUtf8(dir / "f.txt");
    writeLinesFile(dir / "f.txt", "1\n2\r\n3\n4\n5");
    auto out = [&](std::vector<std::string> args) { return runLines(std::move(args)).out; };

    // Ranges in every form, byte for byte (the CR kept, no LF added to the last line).
    CHECK_LINES(out({ f + ":2-3" }) == "2\r\n3\n");
    CHECK_LINES(out({ f + ":4-" }) == "4\n5");
    CHECK_LINES(out({ f + ":-2" }) == "1\n2\r\n");
    CHECK_LINES(out({ f + ":5" }) == "5");
    CHECK_LINES(out({ f }) == "1\n2\r\n3\n4\n5");
    // Past the end: the lines that exist, exit 1 and the input's line count; a bad range is exit 2.
    {
        LinesRun r = runLines({ f + ":4-9" });
        CHECK_LINES(r.code == 1 && r.out == "4\n5" && r.err == "forge lines: " + f + " has 5 lines\n");
        CHECK_LINES(runLines({ f + ":6-" }).code == 1);
        CHECK_LINES(runLines({ f + ":5-" }).code == 0);
        CHECK_LINES(runLines({ f + ":1-5" }).code == 0);
        CHECK_LINES(runLines({ f + ":0-2" }).code == 2);
        CHECK_LINES(runLines({ f + ":3-2" }).code == 2);
    }
    // Head and tail, including 0, more than there are, and a tail whose last line is empty.
    CHECK_LINES(out({ "--head", "2", f }) == "1\n2\r\n");
    CHECK_LINES(out({ "--head", "0", f }).empty());
    CHECK_LINES(runLines({ "--head", "9", f }).code == 0);
    CHECK_LINES(out({ "--tail", "2", f }) == "4\n5");
    CHECK_LINES(out({ "--tail", "0", f }).empty());
    CHECK_LINES(out({ "--tail", "9", f }) == "1\n2\r\n3\n4\n5");
    CHECK_LINES(runLines({ "--tail", "1" }, "a\nb\n").out == "b\n");
    CHECK_LINES(runLines({ "--tail", "1", "-" }, "a\n\n").out == "\n");
    CHECK_LINES(runLines({ "-:2" }, "a\nb\nc").out == "b\n");

    // Several inputs get headers; JSON numbers lines (a tail's too) and drops LF or CRLF; invalid
    // UTF-8 becomes U+FFFD so the document stays valid.
    CHECK_LINES(runLines({ "--head", "1", f, "-" }, "s\n").out == "==> " + f + " <==\n1\n\n==> (stdin) <==\ns\n");
    {
        JsonWriter path;
        path.string(f);
        CHECK_LINES(out({ "--json", f + ":2-3" }) == "{\"files\":[{\"path\":" + path.text() +
                                                         ",\"lines\":[{\"line\":2,\"text\":\"2\"},{\"line\":3,\"text\":\"3\"}]}]}\n");
        CHECK_LINES(out({ "--json", "--tail", "2", f }) == "{\"files\":[{\"path\":" + path.text() +
                                                               ",\"lines\":[{\"line\":4,\"text\":\"4\"},{\"line\":5,\"text\":\"5\"}]}]}\n");
        CHECK_LINES(runLines({ "--json" }, "a\xFF\n").out ==
                    "{\"files\":[{\"path\":\"(stdin)\",\"lines\":[{\"line\":1,\"text\":\"a\xEF\xBF\xBD\"}]}]}\n");
    }

    // Counts: a final line without LF is a line, CR-only lines are blank, words split on ASCII
    // space.
    CHECK_LINES(runLines({ "--count", "--json", "-" }, "a b\n\r\n  \ncc\td").out ==
                "{\"files\":[{\"path\":\"(stdin)\",\"lines\":4,\"words\":4,\"bytes\":13,\"blank\":2}],"
                "\"total\":{\"lines\":4,\"words\":4,\"bytes\":13,\"blank\":2},\"skippedBinary\":0}\n");
    // A walked directory honours .gitignore and skips binary files, but a binary file named
    // directly is counted; the table is right-aligned under its headings with a total line.
    {
        fs::path tree = dir / "tree";
        fs::create_directories(tree / "sub", ec);
        fs::create_directories(tree / ".git", ec);
        writeLinesFile(tree / ".gitignore", "skip.txt\n");
        writeLinesFile(tree / "skip.txt", "x\n");
        writeLinesFile(tree / "bin.dat", std::string("a\0b\n", 4));
        writeLinesFile(tree / "sub" / "a.txt", std::string(120, 'w') + "\n\n");
        std::string t = pathToUtf8(tree);
        LinesRun r = runLines({ "--count", t });
        CHECK_LINES(r.code == 0);
        CHECK_LINES(r.out == "lines  words  bytes  blank  path\n"
                             "    1      1      9      0  " +
                                 t + "/.gitignore\n"
                                     "    2      1    122      1  " +
                                 t + "/sub/a.txt\n"
                                     "    3      2    131      1  total\n");
        CHECK_LINES(r.err == "forge lines: skipped 1 binary files\n");
        CHECK_LINES(runLines({ "--count", "--no-ignore", t }).out.find("skip.txt") != std::string::npos);
        LinesRun named = runLines({ "--count", "--json", t + "/bin.dat" });
        CHECK_LINES(named.out.find("\"lines\":1,\"words\":1,\"bytes\":4,\"blank\":0}],") != std::string::npos);
    }

    // --diff: forge grep --replace's unifiedDiff over whole inputs; the CRLF-to-LF change on line 2
    // is a change, the shared last line without LF is context with its marker.
    {
        std::string g = pathToUtf8(dir / "g.txt");
        writeLinesFile(dir / "g.txt", "1\n2\n3\nfour\n5");
        LinesRun r = runLines({ "--diff", f, g });
        CHECK_LINES(r.code == 1);
        CHECK_LINES(r.out == "--- " + f + "\n+++ " + g + "\n@@ -1,5 +1,5 @@\n 1\n-2\r\n+2\n 3\n-4\n+four\n 5\n"
                                                         "\\ No newline at end of file\n");
        LinesRun zero = runLines({ "--diff", "-U", "0", f, g });
        CHECK_LINES(zero.code == 1 && zero.out.find("@@ -2 +2 @@\n-2\r\n+2\n@@ -4 +4 @@\n-4\n+four\n") != std::string::npos);
        LinesRun same = runLines({ "--diff", "-", g }, "1\n2\n3\nfour\n5");
        CHECK_LINES(same.code == 0 && same.out.empty());
        CHECK_LINES(runLines({ "--diff", f }).code == 2);
        CHECK_LINES(runLines({ "--diff", f, g, g }).code == 2);
        CHECK_LINES(runLines({ "--diff", "-", "-" }).code == 2);
        CHECK_LINES(runLines({ "--diff", f + ":1-2", g }).code == 2);
        CHECK_LINES(runLines({ "--diff", "--json", f, g }).code == 2);
        CHECK_LINES(runLines({ "-U", "1", f }).code == 2);
        CHECK_LINES(runLines({ "--diff", f, pathToUtf8(dir / "missing") }).code == 2);
    }

    // Bad arguments and inputs.
    CHECK_LINES(runLines({ "--head", "1", "--tail", "1", f }).code == 2);
    CHECK_LINES(runLines({ "--count", f + ":1-2" }).code == 2);
    CHECK_LINES(runLines({ "--head", "x", f }).code == 2);
    CHECK_LINES(runLines({ "--bogus" }).code == 2);
    CHECK_LINES(runLines({ pathToUtf8(dir) }).code == 2);
    CHECK_LINES(runLines({ pathToUtf8(dir / "missing") }).code == 2);
    CHECK_LINES(runLines({ "--count", pathToUtf8(dir / "missing") }).code == 2);
    CHECK_LINES(runLines({ "--help" }).out.starts_with("usage: forge lines"));

    fs::remove_all(dir, ec);
#undef CHECK_LINES
    return failures;
}
#endif
