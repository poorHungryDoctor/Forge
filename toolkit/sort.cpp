// forge sort: fast cross-platform sort, unique and frequency count over UTF-8 lines.
#include "forge.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

enum class Kind
{
    text,
    numeric,
    human,
    version
};

// One sort key: fields first..last (1-based; last 0 means to the end of the line) compared as kind.
struct KeySpec {
    std::size_t first = 1;
    std::size_t last = 0;
    Kind kind = Kind::text;
    bool reverse = false;
    bool fold = false;
    bool hasModifiers = false; // GNU rule: a key with none of its own inherits the global ones
};

struct Options {
    KeySpec global;
    std::vector<KeySpec> keys;
    std::optional<char> separator;
    bool unique = false;
    bool noLastResort = false;
    bool freq = false;
    bool json = false;
    bool orderingGiven = false;
    std::optional<std::size_t> top;
    std::optional<std::string> output;
    std::vector<std::string_view> files;
};

// A number read from the start of a key, ready for exact comparison without floating point.
struct Number {
    bool negative = false;
    std::string_view whole; // digits without leading zeros
    std::string_view frac;  // digits without trailing zeros
    int rank = 0;           // -h suffix: 0 none, 1 K, 2 M, 3 G, 4 T, 5 P, 6 E, 7 Z, 8 Y
    bool isZero() const { return whole.empty() && frac.empty(); }
};

bool isBlank(char c)
{
    return c == ' ' || c == '\t';
}

bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

// ASCII upper-casing, as GNU sort -f in the C locale: only a-z change, so '_' still sorts after 'Z'.
unsigned char foldByte(char c)
{
    return static_cast<unsigned char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
}

// -1, 0 or 1 for the bytewise (unsigned) order of a against b; a prefix sorts first. fold: ASCII case ignored.
int compareText(std::string_view a, std::string_view b, bool fold)
{
    if (!fold) {
        std::size_t n = std::min(a.size(), b.size());
        int c = n == 0 ? 0 : std::memcmp(a.data(), b.data(), n);
        if (c != 0)
            return c < 0 ? -1 : 1;
    } else {
        std::size_t n = std::min(a.size(), b.size());
        for (std::size_t i = 0; i < n; ++i) {
            unsigned char x = foldByte(a[i]), y = foldByte(b[i]);
            if (x != y)
                return x < y ? -1 : 1;
        }
    }
    return a.size() < b.size() ? -1 : (a.size() > b.size() ? 1 : 0);
}

// Reads text's leading number: blanks, optional '-', digits, optional '.' and digits, then with human
// a suffix K/k M G T P E Z Y. No '+', exponent, grouping or locale: anything else ends the number, and
// no digits at all reads as zero. Zero compares equal whatever its sign or suffix (-0 == 0 == 0K).
Number parseNumber(std::string_view text, bool human)
{
    Number n;
    std::size_t i = 0;
    while (i < text.size() && isBlank(text[i]))
        ++i;
    bool negative = i < text.size() && text[i] == '-';
    if (negative)
        ++i;
    std::size_t start = i;
    while (i < text.size() && isDigit(text[i]))
        ++i;
    n.whole = text.substr(start, i - start);
    std::size_t zeros = 0;
    while (zeros < n.whole.size() && n.whole[zeros] == '0')
        ++zeros;
    n.whole.remove_prefix(zeros);
    bool digits = i > start;
    if (i < text.size() && text[i] == '.') {
        std::size_t fracStart = ++i;
        while (i < text.size() && isDigit(text[i]))
            ++i;
        digits = digits || i > fracStart;
        n.frac = text.substr(fracStart, i - fracStart);
        while (!n.frac.empty() && n.frac.back() == '0')
            n.frac.remove_suffix(1);
    }
    if (human && digits && i < text.size()) {
        std::size_t at = std::string_view("kKMGTPEZY").find(text[i]);
        n.rank = at == std::string_view::npos ? 0 : (at == 0 ? 1 : static_cast<int>(at));
    }
    n.negative = negative;
    return n;
}

// Orders two numbers of the same sign by size: suffix rank first (GNU's order, exact where scaling by 1024^rank
// would need big numbers, so 2000K sorts before 1M), then whole digits by length then bytes, then fraction digits.
int compareMagnitude(const Number& a, const Number& b)
{
    if (a.rank != b.rank)
        return a.rank < b.rank ? -1 : 1;
    if (a.whole.size() != b.whole.size())
        return a.whole.size() < b.whole.size() ? -1 : 1;
    if (int c = compareText(a.whole, b.whole, false))
        return c;
    return compareText(a.frac, b.frac, false);
}

// -1, 0 or 1 ordering a against b as signed numbers; zero (of any spelling) equals zero.
int compareNumber(const Number& a, const Number& b)
{
    int sa = a.isZero() ? 0 : (a.negative ? -1 : 1);
    int sb = b.isZero() ? 0 : (b.negative ? -1 : 1);
    if (sa != sb)
        return sa < sb ? -1 : 1;
    if (sa == 0)
        return 0;
    int c = compareMagnitude(a, b);
    return sa < 0 ? -c : c;
}

// One key's value for one line, computed once so a comparison never re-parses.
struct KeyValue {
    std::string_view text;
    Number number;
};

// The text of key spec within line: from the start of field spec.first to the end of field spec.last.
// With a separator, fields are split at each separator byte and exclude it. Without one, a field is a run
// of blanks plus the non-blanks after it, so its leading blanks belong to it (GNU's default). A field
// past the end of the line is empty.
std::string_view keyText(std::string_view line, const KeySpec& spec, std::optional<char> separator)
{
    std::size_t n = line.size(), p = 0, start = n, end = n;
    for (std::size_t f = 1;; ++f) {
        std::size_t s = std::min(p, n), e = s;
        if (separator) {
            std::size_t at = line.find(*separator, s);
            e = at == std::string_view::npos ? n : at;
            p = e + 1;
        } else {
            while (e < n && isBlank(line[e]))
                ++e;
            while (e < n && !isBlank(line[e]))
                ++e;
            p = e;
        }
        if (f == spec.first)
            start = s;
        if (e == n || f == spec.last) {
            if (f >= spec.first)
                end = e;
            else
                start = n;
            break;
        }
        if (spec.last == 0 && f == spec.first)
            break;
    }
    if (spec.last == 0)
        end = n;
    return line.substr(start, end - start);
}

// -1, 0 or 1 comparing a and b as version strings: at each position two digit runs compare by numeric
// value (leading zeros ignored, any length), anything else by byte; the first difference decides and a
// prefix sorts first. fold: ASCII case ignored.
int compareVersion(std::string_view a, std::string_view b, bool fold)
{
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (isDigit(a[i]) && isDigit(b[j])) {
            std::size_t ie = i, je = j;
            while (ie < a.size() && isDigit(a[ie]))
                ++ie;
            while (je < b.size() && isDigit(b[je]))
                ++je;
            std::string_view x = a.substr(i, ie - i), y = b.substr(j, je - j);
            while (x.size() > 0 && x.front() == '0')
                x.remove_prefix(1);
            while (y.size() > 0 && y.front() == '0')
                y.remove_prefix(1);
            if (x.size() != y.size())
                return x.size() < y.size() ? -1 : 1;
            if (int c = compareText(x, y, false))
                return c;
            i = ie;
            j = je;
        } else {
            unsigned char x = fold ? foldByte(a[i]) : static_cast<unsigned char>(a[i]);
            unsigned char y = fold ? foldByte(b[j]) : static_cast<unsigned char>(b[j]);
            if (x != y)
                return x < y ? -1 : 1;
            ++i;
            ++j;
        }
    }
    bool aLeft = i < a.size(), bLeft = j < b.size();
    return aLeft == bLeft ? 0 : (aLeft ? 1 : -1);
}

// One input line and its position in the input, which makes every order total and so deterministic.
struct Row {
    std::string_view line;
    std::size_t index;
};

// Orders rows by the key specs, then (unless disabled) the whole line, then input position.
class RowOrder
{
public:
    // opts: the parsed options. rows: all rows, used to compute key values when the specs need them.
    RowOrder(const Options& opts, const std::vector<Row>& rows) : opts_(opts)
    {
        keyed_ = opts.keys.size() > 1 || opts.keys.front().first != 1 || opts.keys.front().last != 0;
        for (const KeySpec& k : opts.keys)
            keyed_ = keyed_ || k.kind == Kind::numeric || k.kind == Kind::human;
        if (!keyed_)
            return;
        values_.resize(rows.size() * opts.keys.size());
        for (const Row& r : rows)
            for (std::size_t k = 0; k < opts.keys.size(); ++k) {
                const KeySpec& spec = opts.keys[k];
                KeyValue& v = values_[r.index * opts.keys.size() + k];
                v.text = keyText(r.line, spec, opts.separator);
                if (spec.kind == Kind::numeric || spec.kind == Kind::human)
                    v.number = parseNumber(v.text, spec.kind == Kind::human);
            }
    }

    // Compares by the keys only; 0 means equal keys (what -u collapses).
    int compareKeys(const Row& a, const Row& b) const
    {
        for (std::size_t k = 0; k < opts_.keys.size(); ++k) {
            const KeySpec& spec = opts_.keys[k];
            int c;
            if (!keyed_) {
                c = spec.kind == Kind::version ? compareVersion(a.line, b.line, spec.fold) : compareText(a.line, b.line, spec.fold);
            } else {
                const KeyValue& x = values_[a.index * opts_.keys.size() + k];
                const KeyValue& y = values_[b.index * opts_.keys.size() + k];
                if (spec.kind == Kind::numeric || spec.kind == Kind::human)
                    c = compareNumber(x.number, y.number);
                else if (spec.kind == Kind::version)
                    c = compareVersion(x.text, y.text, spec.fold);
                else
                    c = compareText(x.text, y.text, spec.fold);
            }
            if (c != 0)
                return spec.reverse ? -c : c;
        }
        return 0;
    }

    bool operator()(const Row& a, const Row& b) const
    {
        if (int c = compareKeys(a, b))
            return c < 0;
        if (!opts_.noLastResort) {
            int c = compareText(a.line, b.line, false);
            if (c != 0)
                return opts_.global.reverse ? c > 0 : c < 0;
        }
        return a.index < b.index;
    }

private:
    const Options& opts_;
    bool keyed_ = false;
    std::vector<KeyValue> values_;
};

std::string sortUsage()
{
    return "usage: forge sort [options] [file...]\n"
           "\n"
           "Sorts the lines of the files (or stdin, with no file or '-') as bytes of UTF-8\n"
           "text and writes them to stdout, each ended by LF. A CR before the LF is part of\n"
           "the line. A last line without LF counts as a line. Invalid UTF-8 passes\n"
           "through and compares bytewise (rejected under --json).\n"
           "\n"
           "ordering (default: bytewise):\n"
           "  -n          leading number: blanks, '-', digits, '.', digits (no '+',\n"
           "              exponent, grouping); else 0\n"
           "  -h          human number: as -n plus suffix K M G T P E Z Y (1024 steps,\n"
           "              ordered by suffix first)\n"
           "  -V          version: digit runs compare by value, other bytes bytewise\n"
           "  -i          ignore ASCII case (a-z only; other bytes are not folded)\n"
           "  -r          reverse\n"
           "  -t SEP      field separator, one byte (default: blank runs)\n"
           "  -k F[,G][nhVri]\n"
           "              key from field F to the end of field G (default: end of line);\n"
           "              modifiers replace the global ones for that key; repeat -k for\n"
           "              more keys\n"
           "  -s          no last-resort whole-line comparison: equal keys keep input\n"
           "              order\n"
           "  -u          one line per equal key (the first in input order); implies -s\n"
           "\n"
           "output:\n"
           "  --top N     only the first N result lines\n"
           "  --freq      count identical lines: 'count<TAB>line', count descending\n"
           "              then line\n"
           "  --json      {\"lines\":[...],\"total\":N,\"truncated\":bool}; with --freq\n"
           "              {\"counts\":[{\"line\":..,\"count\":N}],\"lines\":N,\"total\":N,\n"
           "              \"truncated\":bool}\n"
           "  -o FILE     write to the existing FILE atomically (it may also be an input)\n"
           "  --help      this text\n"
           "\n"
           "A truncated result says so on stderr (text) or in \"truncated\" (JSON).\n"
           "Exit codes: 0 success, 1 unreadable input or unwritable output or --json of\n"
           "            invalid UTF-8, 2 invalid arguments.\n";
}

// Applies one ordering modifier letter to spec; returns false for a conflicting numeric/version kind.
bool applyModifier(KeySpec& spec, char c)
{
    Kind kind = c == 'n' ? Kind::numeric : (c == 'h' ? Kind::human : (c == 'V' ? Kind::version : Kind::text));
    if (kind != Kind::text) {
        if (spec.kind != Kind::text && spec.kind != kind)
            return false;
        spec.kind = kind;
    } else if (c == 'r') {
        spec.reverse = true;
    } else {
        spec.fold = true;
    }
    spec.hasModifiers = true;
    return true;
}

std::optional<std::size_t> parseCount(std::string_view text)
{
    auto value = parseUnsignedInt64(text);
    if (!value || *value > SIZE_MAX)
        return std::nullopt;
    return static_cast<std::size_t>(*value);
}

// Parses a -k argument F[,G][modifiers]. Character positions (F.C) are rejected, not approximated.
std::expected<KeySpec, std::string> parseKeyDef(std::string_view text)
{
    KeySpec spec;
    std::size_t i = 0;
    auto number = [&]() -> std::optional<std::size_t> {
        std::size_t start = i;
        while (i < text.size() && isDigit(text[i]))
            ++i;
        return parseCount(text.substr(start, i - start));
    };
    auto first = number();
    if (!first || *first == 0)
        return std::unexpected("invalid -k '" + std::string(text) + "': the field number must be 1 or more");
    spec.first = *first;
    if (i < text.size() && text[i] == ',') {
        ++i;
        auto last = number();
        if (!last || *last == 0)
            return std::unexpected("invalid -k '" + std::string(text) + "': the end field number must be 1 or more");
        if (*last < spec.first)
            return std::unexpected("invalid -k '" + std::string(text) + "': the end field is before the start field");
        spec.last = *last;
    }
    if (i < text.size() && text[i] == '.')
        return std::unexpected("invalid -k '" + std::string(text) + "': character positions are not supported");
    for (; i < text.size(); ++i) {
        if (std::string_view("nhVri").find(text[i]) == std::string_view::npos)
            return std::unexpected("invalid -k '" + std::string(text) + "': unknown modifier '" + std::string(1, text[i]) + "'");
        if (!applyModifier(spec, text[i]))
            return std::unexpected("invalid -k '" + std::string(text) + "': -n, -h and -V are mutually exclusive");
    }
    return spec;
}

// Parses args into Options, or returns the named error (exit 2). help: set when --help was given.
std::expected<Options, std::string> parseArgs(std::span<const std::string_view> args, bool& help)
{
    Options opts;
    bool onlyFiles = false;
    auto value = [&](std::size_t& i, std::string_view rest, std::string_view name) -> std::expected<std::string_view, std::string> {
        if (!rest.empty())
            return rest;
        if (i + 1 >= args.size())
            return std::unexpected("option " + std::string(name) + " needs a value");
        return args[++i];
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (onlyFiles || arg == "-" || arg.size() < 2 || arg[0] != '-') {
            opts.files.push_back(arg);
        } else if (arg == "--") {
            onlyFiles = true;
        } else if (arg == "--help") {
            help = true;
            return opts;
        } else if (arg == "--json") {
            opts.json = true;
        } else if (arg == "--freq") {
            opts.freq = true;
        } else if (arg == "--top" || arg.starts_with("--top=")) {
            std::string_view text = arg.size() > 5 ? arg.substr(6) : std::string_view();
            if (arg == "--top") {
                auto next = value(i, {}, "--top");
                if (!next)
                    return std::unexpected(next.error());
                text = *next;
            }
            opts.top = parseCount(text);
            if (!opts.top)
                return std::unexpected("invalid --top '" + std::string(text) + "': expected a number of lines, 0 or more");
        } else if (arg[1] == '-') {
            return std::unexpected("unknown option '" + std::string(arg) + "'");
        } else {
            for (std::size_t j = 1; j < arg.size(); ++j) {
                char c = arg[j];
                std::string_view rest = arg.substr(j + 1);
                if (std::string_view("nhVri").find(c) != std::string_view::npos) {
                    opts.orderingGiven = true;
                    if (!applyModifier(opts.global, c))
                        return std::unexpected("-n, -h and -V are mutually exclusive");
                } else if (c == 'u' || c == 's') {
                    opts.unique = opts.unique || c == 'u';
                    opts.noLastResort = true;
                    opts.orderingGiven = true;
                } else if (c == 't' || c == 'k' || c == 'o') {
                    auto text = value(i, rest, std::string(1, '-') + c);
                    if (!text)
                        return std::unexpected(text.error());
                    if (c == 'o') {
                        opts.output = std::string(*text);
                    } else if (c == 't') {
                        if (text->size() != 1)
                            return std::unexpected("-t needs exactly one byte, got '" + std::string(*text) + "'");
                        opts.separator = (*text)[0];
                        opts.orderingGiven = true;
                    } else {
                        auto key = parseKeyDef(*text);
                        if (!key)
                            return std::unexpected(key.error());
                        opts.keys.push_back(*key);
                        opts.orderingGiven = true;
                    }
                    break;
                } else {
                    return std::unexpected("unknown option '-" + std::string(1, c) + "'");
                }
            }
        }
    }
    if (opts.freq && (opts.orderingGiven || opts.unique))
        return std::unexpected("--freq orders by count and takes none of -n -h -V -i -r -s -u -t -k");
    if (opts.keys.empty())
        opts.keys.push_back(opts.global);
    for (KeySpec& k : opts.keys)
        if (!k.hasModifiers) {
            k.kind = opts.global.kind;
            k.reverse = opts.global.reverse;
            k.fold = opts.global.fold;
        }
    if (opts.unique)
        opts.noLastResort = true;
    return opts;
}

// All the bytes of the input files and stdin, kept alive while rows borrow from them.
struct Input {
    std::vector<MappedFile> maps;
    std::string stdinBytes;
    std::vector<Row> rows;
};

// Appends the lines of bytes to rows. A final line without LF is a line; an empty buffer has none.
void splitInto(std::string_view bytes, std::vector<Row>& rows)
{
    rows.reserve(rows.size() + bytes.size() / 64 + 1);
    while (!bytes.empty()) {
        const void* lf = std::memchr(bytes.data(), '\n', bytes.size());
        std::size_t n = lf == nullptr ? bytes.size() : static_cast<std::size_t>(static_cast<const char*>(lf) - bytes.data());
        rows.push_back({ bytes.substr(0, n), rows.size() });
        bytes.remove_prefix(std::min(n + 1, bytes.size()));
    }
}

// Reads every operand (stdin for none or "-") into input. Returns the exit code and message on failure.
std::optional<std::pair<int, std::string>> load(const Options& opts, const JsonIo& io, Input& input)
{
    std::vector<std::string_view> files = opts.files;
    if (files.empty()) {
        if (io.stdinIsTty())
            return std::pair{ 2, "no input file and stdin is a terminal; give a file or pipe input" };
        files.push_back("-");
    }
    bool stdinRead = false;
    // Mapping first, splitting after: maps may move while pushed, but their bytes do not.
    std::vector<std::string_view> buffers;
    for (std::string_view file : files) {
        if (file == "-") {
            if (stdinRead)
                continue;
            stdinRead = true;
            auto bytes = io.readStdin();
            if (!bytes)
                return std::pair{ 1, bytes.error() };
            input.stdinBytes = std::move(*bytes);
        } else {
            auto mapped = mapFile(file);
            if (!mapped)
                return std::pair{ 1, mapped.error() };
            input.maps.push_back(std::move(*mapped));
        }
    }
    // Input order is the operand order; stdin goes where its first "-" was.
    std::size_t mapIndex = 0;
    stdinRead = false;
    for (std::string_view file : files) {
        if (file != "-")
            splitInto(input.maps[mapIndex++].bytes(), input.rows);
        else if (!stdinRead) {
            stdinRead = true;
            splitInto(input.stdinBytes, input.rows);
        }
    }
    return std::nullopt;
}

// Appends text to pending and, unless the result is going to a file, writes it out once it is large.
void emit(std::string& pending, std::string_view text, Sink out, bool toFile)
{
    pending += text;
    if (!toFile && pending.size() >= (1u << 20)) {
        say(out, pending);
        pending.clear();
    }
}

// Names the first line that is not valid UTF-8 among the rows, for --json, or returns an empty string.
std::string firstInvalidUtf8(std::span<const Row> rows)
{
    for (const Row& r : rows)
        if (!validateUtf8(r.line))
            return "--json needs valid UTF-8 but input line " + std::to_string(r.index + 1) + " is not";
    return {};
}

// Sorts or counts the input and appends the result to pending (flushing to out as it grows unless -o).
// Returns the exit code. The input is released on return, so pending may then replace an input file.
int execute(const Options& opts, const JsonIo& io, Sink out, Sink err, std::string& pending)
{
    Input input;
    if (auto failure = load(opts, io, input)) {
        say(err, "forge sort: " + failure->second + "\n");
        return failure->first;
    }
    bool toFile = opts.output.has_value();
    std::vector<Row>& rows = input.rows;
    std::size_t limit = opts.top.value_or(std::numeric_limits<std::size_t>::max());

    if (opts.freq) {
        std::unordered_map<std::string_view, std::size_t> counts;
        for (const Row& r : rows)
            ++counts[r.line];
        std::vector<std::pair<std::string_view, std::size_t>> entries(counts.begin(), counts.end());
        auto before = [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : compareText(a.first, b.first, false) < 0; };
        std::size_t total = entries.size(), shown = std::min(limit, total);
        std::partial_sort(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(shown), entries.end(), before);
        entries.resize(shown);
        if (opts.json) {
            for (const auto& e : entries)
                if (!validateUtf8(e.first)) {
                    say(err, "forge sort: --json needs valid UTF-8 but a counted line is not\n");
                    return 1;
                }
            JsonWriter w;
            w.beginObject().key("counts").beginArray();
            for (const auto& e : entries)
                w.beginObject().key("line").string(e.first).key("count").integer(e.second).endObject();
            w.endArray().key("lines").integer(rows.size()).key("total").integer(total).key("truncated").boolean(shown < total).endObject();
            emit(pending, w.text() + "\n", out, toFile);
        } else {
            for (const auto& e : entries) {
                emit(pending, std::to_string(e.second) + "\t", out, toFile);
                emit(pending, e.first, out, toFile);
                emit(pending, "\n", out, toFile);
            }
            if (shown < total)
                say(err, "forge sort: truncated: --top " + std::to_string(shown) + " of " + std::to_string(total) + " distinct lines\n");
        }
        return 0;
    }

    RowOrder order(opts, rows);
    std::size_t total = rows.size();
    if (opts.unique) {
        std::sort(rows.begin(), rows.end(), order);
        std::size_t kept = 0;
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (kept == 0 || order.compareKeys(rows[kept - 1], rows[i]) != 0)
                rows[kept++] = rows[i];
        rows.resize(kept);
        total = kept;
    } else if (limit < rows.size()) {
        std::partial_sort(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(limit), rows.end(), order);
    } else {
        std::sort(rows.begin(), rows.end(), order);
    }
    std::size_t shown = std::min(limit, total);
    std::span<const Row> result(rows.data(), shown);

    if (opts.json) {
        std::string bad = firstInvalidUtf8(result);
        if (!bad.empty()) {
            say(err, "forge sort: " + bad + "\n");
            return 1;
        }
        JsonWriter w;
        w.beginObject().key("lines").beginArray();
        for (const Row& r : result)
            w.string(r.line);
        w.endArray().key("total").integer(total).key("truncated").boolean(shown < total).endObject();
        emit(pending, w.text() + "\n", out, toFile);
    } else {
        for (const Row& r : result) {
            emit(pending, r.line, out, toFile);
            emit(pending, "\n", out, toFile);
        }
        if (shown < total)
            say(err, "forge sort: truncated: --top " + std::to_string(shown) + " of " + std::to_string(total) + " lines\n");
    }
    return 0;
}

} // namespace

int sortCompareNumbers(std::string_view a, std::string_view b, bool human)
{
    return compareNumber(parseNumber(a, human), parseNumber(b, human));
}

int sortCompareVersions(std::string_view a, std::string_view b, bool fold)
{
    return compareVersion(a, b, fold);
}

int runSortWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    bool help = false;
    auto opts = parseArgs(args, help);
    if (!opts) {
        say(err, "forge sort: " + opts.error() + "\n");
        return 2;
    }
    if (help) {
        sayHelp(out, sortUsage());
        return 0;
    }
    std::string pending;
    int code = execute(*opts, io, out, err, pending);
    if (code != 0)
        return code;
    if (!opts->output) {
        say(out, pending);
        return 0;
    }
    auto written = replaceFileContents(*opts->output, pending);
    if (!written) {
        say(err, "forge sort: " + written.error() + "\n");
        return 1;
    }
    return 0;
}

int sortCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    JsonIo io{ readRealStdin, realStdinIsTty };
    return runSortWithIo(args, out, err, io);
}
