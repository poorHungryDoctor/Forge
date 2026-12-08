// forge table: streaming JSONL / CSV / TSV query and aggregation.
#include "forge.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef FORGE_TESTS
#include <fstream>
#endif

namespace {

std::string tableUsage()
{
    return "usage: forge table [file... | -] [--format jsonl|csv|tsv] [--skip-bad]\n"
           "                   [--where <pred>]... [--select f1,f2] [--group-by f1,f2]\n"
           "                   [--count] [--sum|--min|--max|--mean|--p50|--p95 f1,f2]\n"
           "                   [--sort f[:desc],...] [--top N]\n"
           "                   [--json | --csv | --text [--width N]]\n"
           "\n"
           "Stream records from JSONL (one JSON object per line), CSV (RFC 4180, header\n"
           "row, quoted fields, doubled quotes, embedded commas and newlines) or TSV\n"
           "(header row, tabs, no quoting); filter, project, group, aggregate and sort\n"
           "them.\n"
           "\n"
           "input:\n"
           "  file...            Read the files in order; the format comes from the\n"
           "                     extension (.jsonl .ndjson, .csv, .tsv .tab). A UTF-8 BOM\n"
           "                     and CRLF are accepted.\n"
           "  -                  Read stdin (also when no file is given and stdin is not\n"
           "                     a terminal); stdin is JSONL unless --format says\n"
           "                     otherwise.\n"
           "  --format F         Read every input as jsonl, csv or tsv.\n"
           "  --skip-bad         Count and skip malformed records (bad JSON, a JSON\n"
           "                     value that is not an object, invalid UTF-8, a broken CSV\n"
           "                     quote, a wrong field count) instead of stopping at the\n"
           "                     first with <file>:<line>. Blank lines are not records.\n"
           "\n"
           "fields (f): JSONL takes a forge json path without the leading dot\n"
           "(a.b.c, a[0], a[-1], [\"key with spaces\"]; one value, so no [] or .*);\n"
           "CSV/TSV take a header name, and a name a file's header lacks is an error.\n"
           "  --where <pred>     Keep the records matching pred; repeat to require\n"
           "                     several (AND):\n"
           "                       f=v  f!=v      equal / not equal: numerically when\n"
           "                                      f and v are both numbers, else f's\n"
           "                                      text against v; a missing f is\n"
           "                                      never equal\n"
           "                       f>n f>=n f<n f<=n\n"
           "                                      numeric; a missing or non-numeric f does\n"
           "                                      not match (counted on stderr)\n"
           "                       f~re           some line of f's text matches regex re\n"
           "                                      (forge grep syntax)\n"
           "                       f?             f is present and not null or empty\n"
           "  --select f1,f2     Output only these fields (default: the whole record).\n"
           "  --group-by f1,f2   One row per distinct combination (exact JSON text),\n"
           "                     in first-seen order.\n"
           "  --count            A count column.\n"
           "  --sum --min --max --mean --p50 --p95 f1,f2\n"
           "                     Numeric aggregates, columns named sum(f) etc., per group\n"
           "                     (one group over everything without --group-by). A number\n"
           "                     is a JSON number, or a string or cell holding one whole\n"
           "                     decimal number (-1.5e3); anything else (missing, null,\n"
           "                     empty, text) is left out and counted in a skipped(f)\n"
           "                     column, and an aggregate over no numbers is null. Sums\n"
           "                     add doubles in input order. p50 and p95 are exact\n"
           "                     nearest-rank percentiles: the ceil(p/100*n)-th smallest\n"
           "                     of the n numbers (p50 of an even count is the lower\n"
           "                     median).\n"
           "  --sort f[:desc],...\n"
           "                     Stable sort. Numbers (and numeric strings) compare by\n"
           "                     value, then strings bytewise (code point order), then\n"
           "                     false, true, arrays and objects; null and missing sort\n"
           "                     last in both directions. With --group-by, f is an\n"
           "                     output column.\n"
           "  --top N            Output at most N rows; without --sort, stop reading\n"
           "                     after N.\n"
           "\n"
           "output (default: JSONL, one object per line, a missing field left out):\n"
           "  --json             One JSON array of the row objects.\n"
           "  --csv              CSV with a header row, quoted where needed, LF line ends.\n"
           "  --text             An aligned table; a column wider than --width code\n"
           "                     points (default 40, 8..1000) is cut and ends in \"...\"\n"
           "                     (U+2026). Numbers are right-aligned.\n"
           "  --csv and --text need --select or --group-by for JSONL (its columns are not\n"
           "  known in advance).\n"
           "\n"
           "memory: the longest record, plus what is kept: the groups (and every number of\n"
           "a --p50/--p95 field), 2N rows for --sort --top N, every output row for --sort\n"
           "or --text without --top.\n"
           "exit codes: 0 success, 1 malformed input or a read error, 2 invalid arguments.\n";
}

// Bytes read from an input per call: the same 64 KiB readRealStdin uses; a record longer than this
// grows the buffer to hold it, so memory follows the longest record, not the input size.
constexpr std::size_t readChunk = 64 * 1024;

enum class InputFormat {
    jsonl,
    csv,
    tsv
};

enum class OutputFormat {
    jsonl,
    json,
    csv,
    text
};

enum class WhereOp {
    eq,
    ne,
    gt,
    ge,
    lt,
    le,
    regex,
    exists
};

enum class AggKind {
    sum,
    min,
    max,
    mean,
    p50,
    p95
};

struct Where {
    std::string text; // as given, for messages
    std::size_t field = 0;
    WhereOp op = WhereOp::eq;
    std::string rhs;
    std::optional<double> rhsNumber;
    std::optional<GrepMatcher> regex;
    std::uint64_t nonNumeric = 0; // records where a numeric comparison met a missing or non-numeric f
};

struct Aggregate {
    AggKind kind = AggKind::sum;
    std::size_t slot = 0; // index into Options::aggFields
    std::string column;   // "sum(f)"
};

struct SortKey {
    std::string name;
    bool desc = false;
    std::size_t index = 0; // a field (rows) or an output column (groups)
};

struct Options {
    std::vector<std::string_view> inputs;
    std::optional<InputFormat> format;
    std::vector<std::string> fields; // every distinct field named by any flag
    std::optional<std::vector<std::size_t>> select;
    std::vector<Where> where;
    std::vector<std::size_t> groupBy;
    bool count = false;
    std::vector<std::size_t> aggFields; // distinct aggregated fields, first-named first
    std::vector<bool> aggNeedsValues;   // whether a percentile of that field is asked for
    std::vector<Aggregate> aggregates;
    std::vector<SortKey> sort;
    std::optional<std::uint64_t> top;
    bool skipBad = false;
    OutputFormat output = OutputFormat::jsonl;
    std::size_t width = 40;
    bool help = false;

    bool grouping() const { return !groupBy.empty() || count || !aggregates.empty(); }
};

std::size_t fieldIndex(Options& opts, std::string_view name)
{
    for (std::size_t i = 0; i < opts.fields.size(); ++i)
        if (opts.fields[i] == name)
            return i;
    opts.fields.emplace_back(name);
    return opts.fields.size() - 1;
}

// Splits a comma list, keeping commas inside [...] and "..." (JSON path keys) in their item.
std::expected<std::vector<std::string>, std::string> splitFieldList(std::string_view flag, std::string_view text)
{
    std::vector<std::string> items;
    std::string cur;
    int depth = 0;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (quoted) {
            cur.push_back(c);
            if (c == '\\' && i + 1 < text.size())
                cur.push_back(text[++i]);
            else if (c == '"')
                quoted = false;
            continue;
        }
        if (c == ',' && depth == 0) {
            items.push_back(std::move(cur));
            cur.clear();
            continue;
        }
        if (c == '"')
            quoted = true;
        else if (c == '[')
            ++depth;
        else if (c == ']' && depth > 0)
            --depth;
        cur.push_back(c);
    }
    items.push_back(std::move(cur));
    for (const std::string& item : items)
        if (item.empty())
            return std::unexpected(std::string(flag) + " has an empty field name in '" + std::string(text) + "'");
    return items;
}

// A JSON-style decimal number filling all of text (-1, 2.5, 1e3), or nothing. No '+', spaces, hex,
// inf or nan; a value outside the finite double range is not a number.
std::optional<double> parseDecimal(std::string_view text)
{
    std::size_t i = !text.empty() && text[0] == '-' ? 1 : 0;
    if (i >= text.size() || text[i] < '0' || text[i] > '9')
        return std::nullopt;
    double value = 0;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || end != text.data() + text.size() || !std::isfinite(value))
        return std::nullopt;
    return value;
}

std::expected<Where, std::string> parseWhere(Options& opts, std::string_view text)
{
    Where w;
    w.text = std::string(text);
    int depth = 0;
    bool quoted = false;
    std::size_t at = std::string_view::npos, opLen = 0;
    for (std::size_t i = 0; i < text.size() && at == std::string_view::npos; ++i) {
        char c = text[i];
        if (quoted) {
            if (c == '\\')
                ++i;
            else if (c == '"')
                quoted = false;
            continue;
        }
        if (c == '"') {
            quoted = true;
            continue;
        }
        if (c == '[')
            ++depth;
        else if (c == ']' && depth > 0)
            --depth;
        if (depth > 0)
            continue;
        char next = i + 1 < text.size() ? text[i + 1] : '\0';
        at = i;
        opLen = 1;
        if (c == '!' && next == '=') {
            w.op = WhereOp::ne;
            opLen = 2;
        } else if (c == '>' && next == '=') {
            w.op = WhereOp::ge;
            opLen = 2;
        } else if (c == '<' && next == '=') {
            w.op = WhereOp::le;
            opLen = 2;
        } else if (c == '=') {
            w.op = WhereOp::eq;
        } else if (c == '>') {
            w.op = WhereOp::gt;
        } else if (c == '<') {
            w.op = WhereOp::lt;
        } else if (c == '~') {
            w.op = WhereOp::regex;
        } else if (c == '?' && i + 1 == text.size()) {
            w.op = WhereOp::exists;
        } else {
            at = std::string_view::npos;
        }
    }
    if (at == std::string_view::npos || at == 0)
        return std::unexpected("--where '" + w.text + "' needs <field><op><value> with op one of = != > >= < <= ~ or a trailing ?");
    w.field = fieldIndex(opts, text.substr(0, at));
    w.rhs = std::string(text.substr(at + opLen));
    if (w.op == WhereOp::gt || w.op == WhereOp::ge || w.op == WhereOp::lt || w.op == WhereOp::le) {
        w.rhsNumber = parseDecimal(w.rhs);
        if (!w.rhsNumber)
            return std::unexpected("--where '" + w.text + "': '" + w.rhs + "' is not a number");
    } else if (w.op == WhereOp::eq || w.op == WhereOp::ne) {
        w.rhsNumber = parseDecimal(w.rhs);
    } else if (w.op == WhereOp::regex) {
        auto matcher = compileGrepPattern(w.rhs, {});
        if (!matcher)
            return std::unexpected("--where '" + w.text + "': " + matcher.error());
        w.regex = std::move(*matcher);
    }
    return w;
}

std::string_view aggName(AggKind kind)
{
    switch (kind) {
    case AggKind::sum:  return "sum";
    case AggKind::min:  return "min";
    case AggKind::max:  return "max";
    case AggKind::mean: return "mean";
    case AggKind::p50:  return "p50";
    case AggKind::p95:  return "p95";
    }
    return "";
}

// The output columns of grouped mode: group fields, count, aggregates, then skipped(f) per
// aggregated field.
std::vector<std::string> groupColumns(const Options& opts)
{
    std::vector<std::string> columns;
    for (std::size_t f : opts.groupBy)
        columns.push_back(opts.fields[f]);
    if (opts.count)
        columns.push_back("count");
    for (const Aggregate& a : opts.aggregates)
        columns.push_back(a.column);
    for (std::size_t f : opts.aggFields)
        columns.push_back("skipped(" + opts.fields[f] + ")");
    return columns;
}

std::expected<Options, std::string> parseTableArgs(std::span<const std::string_view> args)
{
    Options opts;
    std::optional<std::string_view> selectText, groupText, sortText, widthText;
    std::vector<std::pair<AggKind, std::string_view>> aggTexts;
    bool outputGiven = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        auto value = [&]() -> std::expected<std::string_view, std::string> {
            if (i + 1 >= args.size())
                return std::unexpected(std::string(arg) + " needs a value");
            return args[++i];
        };
        auto once = [&](std::optional<std::string_view>& slot) -> std::expected<void, std::string> {
            if (slot)
                return std::unexpected(std::string(arg) + " given twice");
            auto v = value();
            if (!v)
                return std::unexpected(v.error());
            slot = *v;
            return {};
        };
        std::expected<void, std::string> ok;
        if (arg == "-h" || arg == "--help") {
            opts.help = true;
            return opts;
        } else if (arg == "--format") {
            if (opts.format)
                return std::unexpected("--format given twice");
            auto v = value();
            if (!v)
                return std::unexpected(v.error());
            if (*v == "jsonl")
                opts.format = InputFormat::jsonl;
            else if (*v == "csv")
                opts.format = InputFormat::csv;
            else if (*v == "tsv")
                opts.format = InputFormat::tsv;
            else
                return std::unexpected("--format must be jsonl, csv or tsv, not '" + std::string(*v) + "'");
        } else if (arg == "--select") {
            ok = once(selectText);
        } else if (arg == "--group-by") {
            ok = once(groupText);
        } else if (arg == "--sort") {
            ok = once(sortText);
        } else if (arg == "--width") {
            ok = once(widthText);
        } else if (arg == "--where") {
            auto v = value();
            if (!v)
                return std::unexpected(v.error());
            auto w = parseWhere(opts, *v);
            if (!w)
                return std::unexpected(w.error());
            opts.where.push_back(std::move(*w));
        } else if (arg == "--count") {
            if (opts.count)
                return std::unexpected("--count given twice");
            opts.count = true;
        } else if (arg == "--sum" || arg == "--min" || arg == "--max" || arg == "--mean" || arg == "--p50" || arg == "--p95") {
            AggKind kind = arg == "--sum" ? AggKind::sum : arg == "--min" ? AggKind::min
                                                       : arg == "--max"   ? AggKind::max
                                                       : arg == "--mean"  ? AggKind::mean
                                                       : arg == "--p50"   ? AggKind::p50
                                                                          : AggKind::p95;
            for (const auto& given : aggTexts)
                if (given.first == kind)
                    return std::unexpected(std::string(arg) + " given twice");
            auto v = value();
            if (!v)
                return std::unexpected(v.error());
            aggTexts.emplace_back(kind, *v);
        } else if (arg == "--top") {
            if (opts.top)
                return std::unexpected("--top given twice");
            auto v = value();
            if (!v)
                return std::unexpected(v.error());
            auto n = parseUnsignedInt64(*v);
            if (!n || *n == 0)
                return std::unexpected("--top needs a positive integer, not '" + std::string(*v) + "'");
            opts.top = *n;
        } else if (arg == "--skip-bad") {
            opts.skipBad = true;
        } else if (arg == "--json" || arg == "--csv" || arg == "--text") {
            if (outputGiven)
                return std::unexpected("give at most one of --json, --csv and --text");
            outputGiven = true;
            opts.output = arg == "--json" ? OutputFormat::json : arg == "--csv" ? OutputFormat::csv
                                                                                : OutputFormat::text;
        } else if (arg == "-" || !arg.starts_with("-")) {
            opts.inputs.push_back(arg);
        } else {
            return std::unexpected("unknown option '" + std::string(arg) + "'");
        }
        if (!ok)
            return std::unexpected(ok.error());
    }

    if (selectText) {
        auto names = splitFieldList("--select", *selectText);
        if (!names)
            return std::unexpected(names.error());
        opts.select.emplace();
        for (const std::string& n : *names)
            opts.select->push_back(fieldIndex(opts, n));
    }
    if (groupText) {
        auto names = splitFieldList("--group-by", *groupText);
        if (!names)
            return std::unexpected(names.error());
        for (const std::string& n : *names)
            opts.groupBy.push_back(fieldIndex(opts, n));
    }
    for (const auto& [kind, text] : aggTexts) {
        auto names = splitFieldList("--" + std::string(aggName(kind)), text);
        if (!names)
            return std::unexpected(names.error());
        for (const std::string& n : *names) {
            std::size_t f = fieldIndex(opts, n);
            auto slot = std::find(opts.aggFields.begin(), opts.aggFields.end(), f);
            if (slot == opts.aggFields.end()) {
                opts.aggFields.push_back(f);
                opts.aggNeedsValues.push_back(false);
                slot = opts.aggFields.end() - 1;
            }
            std::size_t s = static_cast<std::size_t>(slot - opts.aggFields.begin());
            if (kind == AggKind::p50 || kind == AggKind::p95)
                opts.aggNeedsValues[s] = true;
            opts.aggregates.push_back(Aggregate{ kind, s, std::string(aggName(kind)) + "(" + n + ")" });
        }
    }
    if (opts.select && opts.grouping())
        return std::unexpected("--select does not combine with --group-by, --count or aggregates: their columns are the group fields and aggregates");
    if (widthText) {
        if (opts.output != OutputFormat::text)
            return std::unexpected("--width applies only to --text");
        auto n = parseUnsignedInt64(*widthText);
        if (!n || *n < 8 || *n > 1000)
            return std::unexpected("--width needs an integer in 8..1000, not '" + std::string(*widthText) + "'");
        opts.width = static_cast<std::size_t>(*n);
    }
    if (sortText) {
        auto items = splitFieldList("--sort", *sortText);
        if (!items)
            return std::unexpected(items.error());
        std::vector<std::string> columns = opts.grouping() ? groupColumns(opts) : std::vector<std::string>{};
        for (std::string& item : *items) {
            SortKey key;
            if (item.ends_with(":desc")) {
                key.desc = true;
                item.resize(item.size() - 5);
            } else if (item.ends_with(":asc")) {
                item.resize(item.size() - 4);
            }
            if (item.empty())
                return std::unexpected("--sort has an empty field name");
            key.name = item;
            if (opts.grouping()) {
                auto at = std::find(columns.begin(), columns.end(), item);
                if (at == columns.end()) {
                    std::string list;
                    for (const std::string& c : columns)
                        list += (list.empty() ? "" : ", ") + c;
                    return std::unexpected("--sort '" + item + "' is not an output column (" + list + ")");
                }
                key.index = static_cast<std::size_t>(at - columns.begin());
            } else {
                key.index = fieldIndex(opts, item);
            }
            opts.sort.push_back(std::move(key));
        }
    }
    return opts;
}

// --- Values ---

// One field of one record: a JSON value (JSONL), a cell (CSV/TSV), or neither (missing).
struct Field {
    const JsonValue* json = nullptr;
    const std::string* cell = nullptr;
    bool present() const { return json || cell; }
};

std::optional<double> numberOf(const JsonValue& v)
{
    if (v.isNumber())
        return v.numVal;
    if (v.isString())
        return parseDecimal(v.strVal);
    return std::nullopt;
}

std::optional<double> numberOf(const Field& f)
{
    if (f.cell)
        return parseDecimal(*f.cell);
    if (f.json)
        return numberOf(*f.json);
    return std::nullopt;
}

// A value as text: a string's contents, a number's lexeme, true/false/null, or compact JSON.
std::string textOf(const JsonValue& v)
{
    if (v.isString())
        return v.strVal;
    return formatJsonValue(v);
}

std::string textOf(const Field& f)
{
    if (f.cell)
        return *f.cell;
    return f.json ? textOf(*f.json) : std::string();
}

std::optional<JsonValue> jsonOf(const Field& f)
{
    if (f.json)
        return *f.json;
    if (!f.cell)
        return std::nullopt;
    JsonValue v;
    v.kind = JsonValue::Kind::string;
    v.strVal = *f.cell;
    return v;
}

// A number written in shortest round-trip form, except that a whole number below 2^53 (where every
// integer is exact in a double) is written as an integer: 1999000000, not 1.999e+09.
JsonValue numberJson(double value)
{
    JsonValue v;
    v.kind = JsonValue::Kind::number;
    v.numVal = value;
    if (std::abs(value) < 9007199254740992.0 && value == std::trunc(value))
        v.intVal = static_cast<std::int64_t>(value);
    return v;
}

JsonValue countJson(std::uint64_t value)
{
    JsonValue v = numberJson(static_cast<double>(value));
    v.numRaw = std::to_string(value);
    return v;
}

// A precomputed sort key. cls orders the kinds: numbers, strings, booleans, compounds, then null
// and missing, which sort last whatever the direction.
struct SortValue {
    int cls = 5;
    double number = 0;
    std::string text;
};

constexpr int nullClass = 4;

SortValue sortValueOf(const std::optional<JsonValue>& v)
{
    SortValue s;
    if (!v)
        return s;
    if (auto n = numberOf(*v)) {
        s.cls = 0;
        s.number = *n;
    } else if (v->isString()) {
        s.cls = 1;
        s.text = v->strVal;
    } else if (v->isBool()) {
        s.cls = 2;
        s.number = v->boolVal ? 1 : 0;
    } else if (v->isNull()) {
        s.cls = nullClass;
    } else {
        s.cls = 3;
        s.text = formatJsonValue(*v);
    }
    return s;
}

int compareSortValues(const SortValue& a, const SortValue& b, bool desc)
{
    if (a.cls >= nullClass || b.cls >= nullClass)
        return a.cls < b.cls ? -1 : a.cls > b.cls ? 1
                                                  : 0;
    int c = 0;
    if (a.cls != b.cls)
        c = a.cls < b.cls ? -1 : 1;
    else if (a.cls == 0 || a.cls == 2)
        c = a.number < b.number ? -1 : a.number > b.number ? 1
                                                           : 0;
    else
        c = (a.text > b.text) - (a.text < b.text);
    return desc ? -c : c;
}

// One output row. raw: a JSONL record passed through whole (no columns). seq: input or first-seen
// order, the last sort tie-break, so sorting is stable.
struct Row {
    std::uint64_t seq = 0;
    std::string raw;
    std::vector<std::optional<JsonValue>> cells;
    std::vector<SortValue> keys;
};

// --- Input ---

using ReadFn = std::function<std::expected<std::size_t, std::string>(std::span<char>)>;

// Splits a byte stream into lines without holding more than the longest line plus one read.
class LineReader
{
public:
    explicit LineReader(ReadFn read) : read_(std::move(read)) {}

    // The next line without its '\n' (and, on line 1, without a UTF-8 BOM), nothing at the end of
    // input, or a read error. The view lasts until the next call.
    std::expected<std::optional<std::string_view>, std::string> next()
    {
        while (true) {
            std::string_view data(buf_.data() + begin_, buf_.size() - begin_);
            std::size_t nl = data.find('\n', scanned_);
            if (nl != std::string_view::npos || (eof_ && !data.empty())) {
                std::size_t len = nl != std::string_view::npos ? nl : data.size();
                std::string_view line = data.substr(0, len);
                begin_ += nl != std::string_view::npos ? len + 1 : len;
                scanned_ = 0;
                if (++line_ == 1 && line.starts_with("\xEF\xBB\xBF"))
                    line.remove_prefix(3);
                return line;
            }
            if (eof_)
                return std::nullopt;
            scanned_ = data.size();
            buf_.erase(0, begin_);
            begin_ = 0;
            std::size_t old = buf_.size();
            buf_.resize(old + readChunk);
            auto got = read_(std::span<char>(buf_.data() + old, readChunk));
            if (!got)
                return std::unexpected(got.error());
            buf_.resize(old + *got);
            eof_ = *got == 0;
        }
    }

    std::uint64_t line() const { return line_; }
    std::size_t capacity() const { return buf_.capacity(); }

private:
    ReadFn read_;
    std::string buf_;
    std::size_t begin_ = 0;   // first unread byte
    std::size_t scanned_ = 0; // bytes from begin_ already searched for '\n'
    bool eof_ = false;
    std::uint64_t line_ = 0;
};

// Builds CSV (quoting) or TSV (no quoting) records from physical lines.
class DelimitedParser
{
public:
    enum class Status {
        done,
        more,
        bad
    };

    DelimitedParser(char separator, bool quoting) : separator_(separator), quoting_(quoting) {}

    // Feeds one line (no '\n'). done: fields() holds the record; more: a quoted field spans into
    // the next line; bad: error() says why, and the parser is reset for the next record.
    Status feed(std::string_view line)
    {
        bool cr = !line.empty() && line.back() == '\r';
        if (cr)
            line.remove_suffix(1);
        for (std::size_t i = 0; i < line.size(); ++i) {
            char c = line[i];
            switch (state_) {
            case State::fieldStart:
                if (c == '"' && quoting_) {
                    state_ = State::quoted;
                } else if (c == separator_) {
                    fields_.emplace_back();
                } else {
                    field_.push_back(c);
                    state_ = State::unquoted;
                }
                break;
            case State::unquoted:
                if (c == separator_) {
                    endField();
                } else if (c == '"' && quoting_) {
                    return fail("'\"' inside an unquoted field (byte " + std::to_string(i + 1) + " of the line); quote the whole field and double the quote");
                } else {
                    field_.push_back(c);
                }
                break;
            case State::quoted:
                if (c == '"')
                    state_ = State::quoteSeen;
                else
                    field_.push_back(c);
                break;
            case State::quoteSeen:
                if (c == '"') {
                    field_.push_back('"');
                    state_ = State::quoted;
                } else if (c == separator_) {
                    endField();
                } else {
                    return fail("unexpected character after a closing quote (byte " + std::to_string(i + 1) + " of the line)");
                }
                break;
            }
        }
        if (state_ == State::quoted) {
            if (cr)
                field_.push_back('\r');
            field_.push_back('\n');
            return Status::more;
        }
        endField();
        state_ = State::fieldStart;
        return Status::done;
    }

    // At the end of input: a record still open is an unterminated quoted field.
    bool open() const { return state_ == State::quoted; }
    std::vector<std::string>& fields() { return fields_; }
    const std::string& error() const { return error_; }

    // Clears the fields for the next record.
    void reset()
    {
        fields_.clear();
        field_.clear();
        state_ = State::fieldStart;
    }

private:
    enum class State {
        fieldStart,
        unquoted,
        quoted,
        quoteSeen
    };

    void endField()
    {
        fields_.push_back(std::move(field_));
        field_.clear();
        state_ = State::fieldStart;
    }

    Status fail(std::string message)
    {
        error_ = std::move(message);
        reset();
        return Status::bad;
    }

    char separator_;
    bool quoting_;
    State state_ = State::fieldStart;
    std::vector<std::string> fields_;
    std::string field_;
    std::string error_;
};

std::expected<InputFormat, std::string> formatFromName(std::string_view name)
{
    std::size_t dot = name.find_last_of('.');
    std::size_t slash = name.find_last_of("/\\");
    std::string ext;
    if (dot != std::string_view::npos && (slash == std::string_view::npos || dot > slash))
        for (char c : name.substr(dot))
            ext.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    if (ext == ".jsonl" || ext == ".ndjson")
        return InputFormat::jsonl;
    if (ext == ".csv")
        return InputFormat::csv;
    if (ext == ".tsv" || ext == ".tab")
        return InputFormat::tsv;
    return std::unexpected("cannot tell the format of '" + std::string(name) + "' from its extension; pass --format jsonl|csv|tsv" +
                           (ext == ".json" ? " (or use forge json for one JSON document)" : ""));
}

// --- Output ---

// Display text for one --text cell: control characters escaped, cut to width code points with "…".
std::string displayCell(std::string_view text, std::size_t width)
{
    std::string clean;
    for (char c : text) {
        if (c == '\n')
            clean += "\\n";
        else if (c == '\r')
            clean += "\\r";
        else if (c == '\t')
            clean += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20) {
            static const char hex[] = "0123456789abcdef";
            clean += "\\x";
            clean.push_back(hex[(c >> 4) & 0xF]);
            clean.push_back(hex[c & 0xF]);
        } else
            clean.push_back(c);
    }
    std::size_t points = 0, cut = std::string::npos;
    for (std::size_t i = 0; i < clean.size(); ++i) {
        if ((static_cast<unsigned char>(clean[i]) & 0xC0) == 0x80)
            continue;
        if (points == width - 1)
            cut = i;
        if (++points > width) {
            clean.resize(cut);
            clean += "\xE2\x80\xA6"; // U+2026
            break;
        }
    }
    return clean;
}

std::size_t codePoints(std::string_view text)
{
    std::size_t n = 0;
    for (char c : text)
        n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    return n;
}

class Emitter
{
public:
    Emitter(OutputFormat format, std::size_t width, Sink out) : format_(format), width_(width), out_(out) {}

    // Writes or buffers one row. columns: the output column names, empty for a raw JSONL
    // pass-through.
    void row(const std::vector<std::string>& columns, Row&& r)
    {
        ++rows_;
        if (format_ == OutputFormat::text) {
            std::vector<std::string> cells;
            numeric_.resize(columns.size(), true);
            for (std::size_t c = 0; c < columns.size(); ++c) {
                const std::optional<JsonValue>& v = r.cells[c];
                if (v && !v->isNumber())
                    numeric_[c] = false;
                cells.push_back(displayCell(v ? textOf(*v) : std::string(), width_));
            }
            text_.push_back(std::move(cells));
            return;
        }
        if (format_ == OutputFormat::csv) {
            if (!started_)
                csvLine(columns);
            started_ = true;
            std::vector<std::string> texts;
            for (const auto& v : r.cells)
                texts.push_back(v ? textOf(*v) : std::string());
            csvLine(texts);
        } else {
            if (format_ == OutputFormat::json)
                buf_ += started_ ? "," : "[";
            started_ = true;
            if (columns.empty()) {
                buf_ += r.raw;
            } else {
                JsonValue obj;
                obj.kind = JsonValue::Kind::object;
                for (std::size_t c = 0; c < columns.size(); ++c) {
                    if (!r.cells[c])
                        continue;
                    obj.objKeys.push_back(columns[c]);
                    obj.objVals.push_back(std::move(*r.cells[c]));
                }
                buf_ += formatJsonValue(obj);
            }
            if (format_ == OutputFormat::jsonl)
                buf_.push_back('\n');
        }
        if (buf_.size() >= readChunk)
            flush();
    }

    // Ends the output: closes the JSON array, writes a CSV header for no rows, or lays out the
    // table.
    void finish(const std::vector<std::string>& columns)
    {
        if (format_ == OutputFormat::json)
            buf_ += started_ ? "]\n" : "[]\n";
        else if (format_ == OutputFormat::csv && !started_ && !columns.empty())
            csvLine(columns);
        else if (format_ == OutputFormat::text && !columns.empty())
            layoutText(columns);
        flush();
    }

    std::uint64_t rows() const { return rows_; }

private:
    void csvLine(const std::vector<std::string>& texts)
    {
        for (std::size_t i = 0; i < texts.size(); ++i) {
            if (i > 0)
                buf_.push_back(',');
            appendCsvField(buf_, texts[i]);
        }
        buf_.push_back('\n');
    }

    void layoutText(const std::vector<std::string>& columns)
    {
        std::vector<std::string> header;
        for (const std::string& c : columns)
            header.push_back(displayCell(c, width_));
        std::vector<std::size_t> widths(columns.size(), 0);
        for (std::size_t c = 0; c < columns.size(); ++c)
            widths[c] = codePoints(header[c]);
        for (const auto& cells : text_)
            for (std::size_t c = 0; c < cells.size(); ++c)
                widths[c] = std::max(widths[c], codePoints(cells[c]));
        // A column right-aligns, header included, when it has rows and every value in it is a
        // number.
        numeric_.resize(columns.size(), false);
        auto line = [&](const std::vector<std::string>& cells) {
            std::string out;
            for (std::size_t c = 0; c < cells.size(); ++c) {
                std::size_t pad = widths[c] - codePoints(cells[c]);
                if (c > 0)
                    out += "  ";
                if (numeric_[c])
                    out.append(pad, ' ');
                out += cells[c];
                if (!numeric_[c])
                    out.append(pad, ' ');
            }
            while (!out.empty() && out.back() == ' ')
                out.pop_back();
            buf_ += out;
            buf_.push_back('\n');
            if (buf_.size() >= readChunk)
                flush();
        };
        line(header);
        for (const auto& cells : text_)
            line(cells);
    }

    void flush()
    {
        if (!buf_.empty())
            say(out_, buf_);
        buf_.clear();
    }

    OutputFormat format_;
    std::size_t width_;
    Sink out_;
    std::string buf_;
    bool started_ = false;
    std::uint64_t rows_ = 0;
    std::vector<std::vector<std::string>> text_;
    std::vector<bool> numeric_;
};

// --- Engine ---

struct AggState {
    double sum = 0;
    double min = 0;
    double max = 0;
    std::uint64_t n = 0;
    std::uint64_t skipped = 0;
    std::vector<double> values; // only for a field with a percentile
};

struct Group {
    std::vector<std::optional<JsonValue>> key;
    std::uint64_t count = 0;
    std::vector<AggState> aggs;
};

// Exact nearest-rank percentile: the ceil(p/100*n)-th smallest of values (n >= 1), in integers.
double nearestRank(std::vector<double>& values, std::uint64_t p)
{
    std::uint64_t n = values.size();
    std::uint64_t rank = (p * n + 99) / 100;
    auto at = values.begin() + static_cast<std::ptrdiff_t>(rank - 1);
    std::nth_element(values.begin(), at, values.end());
    return *at;
}

struct Record {
    const JsonValue* json = nullptr;
    std::string_view raw;
    const std::vector<std::string>* cells = nullptr;
    const std::vector<std::size_t>* columns = nullptr; // field index -> cell index
};

class Engine
{
public:
    Engine(Options& opts, Sink out, Sink err) : opts_(opts), err_(err), emitter_(opts.output, opts.width, out)
    {
        if (opts_.grouping()) {
            columns_ = groupColumns(opts_);
            if (opts_.groupBy.empty())
                groupFor(Record{});
        } else if (opts_.select) {
            for (std::size_t f : *opts_.select)
                columns_.push_back(opts_.fields[f]);
        }
    }

    // Reads one input to its end (or until --top is met). Returns 0, or the exit code of a failure
    // already reported.
    int read(std::string_view name, InputFormat format, ReadFn source)
    {
        LineReader lines(std::move(source));
        if (format == InputFormat::jsonl)
            return readJsonl(name, lines);
        return readDelimited(name, format, lines);
    }

    bool stopped() const { return stopped_; }

    // Writes what was kept and the stderr summary. Returns the exit code.
    int finish()
    {
        if (opts_.grouping()) {
            std::uint64_t seq = 0;
            for (Group& g : groups_)
                keep(groupRow(g, seq++));
        }
        if (!opts_.sort.empty()) {
            std::sort(rows_.begin(), rows_.end(), [&](const Row& a, const Row& b) { return rowLess(a, b); });
            if (opts_.top && rows_.size() > *opts_.top)
                rows_.resize(static_cast<std::size_t>(*opts_.top));
            for (Row& r : rows_)
                emit(std::move(r));
            rows_.clear();
        }
        emitter_.finish(columns_);
        if (bad_ > 0)
            say(err_, "forge table: skipped " + std::to_string(bad_) + " malformed record" + (bad_ == 1 ? "" : "s") + "; first: " + firstBad_ + "\n");
        for (const Where& w : opts_.where)
            if (w.nonNumeric > 0)
                say(err_, "forge table: --where '" + w.text + "': " + std::to_string(w.nonNumeric) + " record" + (w.nonNumeric == 1 ? "" : "s") + " had a missing or non-numeric " + opts_.fields[w.field] + " (no match)\n");
        if (emitter_.rows() == 0)
            say(err_, "forge table: no rows: " + std::to_string(records_) + " record" + (records_ == 1 ? "" : "s") + " read, " + std::to_string(rejected_) + " rejected by --where\n");
        return 0;
    }

private:
    int malformed(std::string_view name, std::uint64_t line, std::string_view message)
    {
        std::string where = std::string(name) + ":" + std::to_string(line) + ": " + std::string(message);
        if (!opts_.skipBad) {
            say(err_, "forge table: " + where + "\n");
            return 1;
        }
        if (bad_++ == 0)
            firstBad_ = where;
        return 0;
    }

    int readJsonl(std::string_view name, LineReader& lines)
    {
        if (paths_.empty()) {
            for (const std::string& f : opts_.fields) {
                std::string expr = f.starts_with("[") ? f : "." + f;
                auto path = compileJsonPath(expr);
                if (!path) {
                    say(err_, "forge table: field '" + f + "': " + path.error() + "\n");
                    return 2;
                }
                paths_.push_back(std::move(*path));
            }
        }
        if (!opts_.grouping() && !opts_.select && (opts_.output == OutputFormat::csv || opts_.output == OutputFormat::text)) {
            say(err_, "forge table: --csv and --text need --select or --group-by for JSONL input (" + std::string(name) + "): its columns are not known in advance\n");
            return 2;
        }
        while (!stopped_) {
            auto next = lines.next();
            if (!next) {
                say(err_, "forge table: " + std::string(name) + ": " + next.error() + "\n");
                return 1;
            }
            if (!*next)
                break;
            std::string_view line = trim(**next);
            if (line.empty())
                continue;
            if (auto utf8 = validateUtf8(line); !utf8) {
                if (int code = malformed(name, lines.line(), utf8.error()))
                    return code;
                continue;
            }
            auto doc = parseJsonDetailed(line);
            if (!doc) {
                std::string message = "column " + std::to_string(doc.error().column) + ": " + doc.error().message;
                if (int code = malformed(name, lines.line(), message))
                    return code;
                continue;
            }
            if (!doc->isObject()) {
                if (int code = malformed(name, lines.line(), "a JSON value that is not an object"))
                    return code;
                continue;
            }
            Record rec;
            rec.json = &*doc;
            rec.raw = line;
            process(rec);
        }
        return 0;
    }

    int readDelimited(std::string_view name, InputFormat format, LineReader& lines)
    {
        DelimitedParser parser(format == InputFormat::csv ? ',' : '\t', format == InputFormat::csv);
        std::vector<std::string> header;
        std::vector<std::size_t> columns;
        bool haveHeader = false;
        bool continuing = false;
        std::uint64_t start = 0;
        while (!stopped_) {
            auto next = lines.next();
            if (!next) {
                say(err_, "forge table: " + std::string(name) + ": " + next.error() + "\n");
                return 1;
            }
            if (!*next) {
                if (parser.open()) {
                    parser.reset();
                    if (int code = malformed(name, start, "a quoted field is not closed before the end of the input"))
                        return code;
                }
                break;
            }
            std::string_view line = **next;
            if (!continuing) {
                if (line.empty() || line == "\r")
                    continue;
                start = lines.line();
            }
            if (auto utf8 = validateUtf8(line); !utf8) {
                parser.reset();
                continuing = false;
                if (int code = malformed(name, lines.line(), utf8.error()))
                    return code;
                continue;
            }
            auto status = parser.feed(line);
            continuing = status == DelimitedParser::Status::more;
            if (status == DelimitedParser::Status::bad) {
                if (int code = malformed(name, start, parser.error()))
                    return code;
                continue;
            }
            if (continuing)
                continue;
            std::vector<std::string>& cells = parser.fields();
            if (!haveHeader) {
                header = std::move(cells);
                parser.reset();
                haveHeader = true;
                if (int code = useHeader(name, header, columns))
                    return code;
                continue;
            }
            if (cells.size() != header.size()) {
                std::string message = "a record of " + std::to_string(cells.size()) + " fields under a header of " + std::to_string(header.size());
                parser.reset();
                if (int code = malformed(name, start, message))
                    return code;
                continue;
            }
            Record rec;
            rec.cells = &cells;
            rec.columns = &columns;
            process(rec);
            parser.reset();
        }
        return 0;
    }

    // Maps every field to its header column, and fixes the pass-through columns. Returns 0 or 2.
    int useHeader(std::string_view name, const std::vector<std::string>& header, std::vector<std::size_t>& columns)
    {
        for (std::size_t i = 0; i < header.size(); ++i)
            for (std::size_t j = 0; j < i; ++j)
                if (header[i] == header[j]) {
                    say(err_, "forge table: " + std::string(name) + ": the header names column '" + header[i] + "' twice\n");
                    return 2;
                }
        columns.clear();
        for (const std::string& f : opts_.fields) {
            auto at = std::find(header.begin(), header.end(), f);
            if (at == header.end()) {
                std::string list;
                for (const std::string& h : header)
                    list += (list.empty() ? "" : ", ") + h;
                say(err_, "forge table: " + std::string(name) + ": no column '" + f + "' in the header (" + list + ")\n");
                return 2;
            }
            columns.push_back(static_cast<std::size_t>(at - header.begin()));
        }
        if (!opts_.grouping() && !opts_.select) {
            if (!passHeader_) {
                passHeader_ = true;
                columns_ = header;
            } else if (columns_ != header) {
                say(err_, "forge table: " + std::string(name) + ": its header differs from the first file's; pass --select to choose common columns\n");
                return 2;
            }
        }
        return 0;
    }

    Field field(const Record& rec, std::size_t f) const
    {
        if (rec.json)
            return Field{ paths_[f].find(*rec.json), nullptr };
        if (rec.cells)
            return Field{ nullptr, &(*rec.cells)[(*rec.columns)[f]] };
        return Field{};
    }

    bool matches(const Record& rec)
    {
        for (Where& w : opts_.where) {
            Field f = field(rec, w.field);
            bool ok = false;
            switch (w.op) {
            case WhereOp::exists:
                ok = f.present() && !(f.json && (f.json->isNull() || (f.json->isString() && f.json->strVal.empty()))) &&
                     !(f.cell && f.cell->empty());
                break;
            case WhereOp::eq:
            case WhereOp::ne: {
                bool equal = false;
                if (f.present()) {
                    auto n = w.rhsNumber ? numberOf(f) : std::nullopt;
                    equal = n ? *n == *w.rhsNumber : textOf(f) == w.rhs;
                }
                ok = (w.op == WhereOp::eq) == equal;
                break;
            }
            case WhereOp::regex: {
                if (!f.present())
                    break;
                std::string text = textOf(f);
                std::string_view rest = text;
                while (!ok) {
                    std::size_t nl = rest.find('\n');
                    std::string_view one = rest.substr(0, nl);
                    if (one.ends_with('\r'))
                        one.remove_suffix(1);
                    ok = w.regex->matchLine(one);
                    if (nl == std::string_view::npos)
                        break;
                    rest.remove_prefix(nl + 1);
                }
                break;
            }
            default: {
                auto n = numberOf(f);
                if (!n) {
                    ++w.nonNumeric;
                    break;
                }
                double r = *w.rhsNumber;
                ok = w.op == WhereOp::gt ? *n > r : w.op == WhereOp::ge ? *n >= r
                                                : w.op == WhereOp::lt   ? *n < r
                                                                        : *n <= r;
            }
            }
            if (!ok)
                return false;
        }
        return true;
    }

    void process(const Record& rec)
    {
        ++records_;
        if (!matches(rec)) {
            ++rejected_;
            return;
        }
        if (opts_.grouping()) {
            Group& g = groupFor(rec);
            ++g.count;
            for (std::size_t s = 0; s < opts_.aggFields.size(); ++s) {
                AggState& a = g.aggs[s];
                auto n = numberOf(field(rec, opts_.aggFields[s]));
                if (!n) {
                    ++a.skipped;
                    continue;
                }
                a.min = a.n == 0 ? *n : std::min(a.min, *n);
                a.max = a.n == 0 ? *n : std::max(a.max, *n);
                a.sum += *n;
                ++a.n;
                if (opts_.aggNeedsValues[s])
                    a.values.push_back(*n);
            }
            return;
        }
        Row r;
        r.seq = seq_++;
        if (opts_.select) {
            for (std::size_t f : *opts_.select)
                r.cells.push_back(jsonOf(field(rec, f)));
        } else if (rec.json) {
            r.raw = std::string(rec.raw);
        } else {
            for (const std::string& cell : *rec.cells)
                r.cells.push_back(jsonOf(Field{ nullptr, &cell }));
        }
        for (const SortKey& k : opts_.sort)
            r.keys.push_back(sortValueOf(jsonOf(field(rec, k.index))));
        keep(std::move(r));
    }

    // Emits r now (no --sort), or keeps it for sorting, pruned to the best 2N rows under --top N.
    void keep(Row&& r)
    {
        if (opts_.sort.empty()) {
            if (opts_.top && emitter_.rows() >= *opts_.top)
                return;
            emit(std::move(r));
            if (opts_.top && emitter_.rows() >= *opts_.top)
                stopped_ = true;
            return;
        }
        rows_.push_back(std::move(r));
        if (opts_.top && rows_.size() >= 2 * *opts_.top) {
            auto mid = rows_.begin() + static_cast<std::ptrdiff_t>(*opts_.top);
            std::nth_element(rows_.begin(), mid, rows_.end(), [&](const Row& a, const Row& b) { return rowLess(a, b); });
            rows_.erase(mid, rows_.end());
        }
    }

    // A JSONL record passed through whole has no cells and is written as it came.
    void emit(Row&& r)
    {
        static const std::vector<std::string> noColumns;
        emitter_.row(r.cells.empty() ? noColumns : columns_, std::move(r));
    }

    bool rowLess(const Row& a, const Row& b) const
    {
        for (std::size_t k = 0; k < opts_.sort.size(); ++k)
            if (int c = compareSortValues(a.keys[k], b.keys[k], opts_.sort[k].desc))
                return c < 0;
        return a.seq < b.seq;
    }

    Group& groupFor(const Record& rec)
    {
        std::string key;
        std::vector<std::optional<JsonValue>> values;
        for (std::size_t f : opts_.groupBy) {
            std::optional<JsonValue> v = jsonOf(field(rec, f));
            key += v ? "\x02" + formatJsonValue(*v) : std::string("\x01");
            key.push_back('\0');
            values.push_back(std::move(v));
        }
        auto [it, inserted] = groupIndex_.try_emplace(std::move(key), groups_.size());
        if (inserted) {
            Group g;
            g.key = std::move(values);
            g.aggs.resize(opts_.aggFields.size());
            groups_.push_back(std::move(g));
        }
        return groups_[it->second];
    }

    Row groupRow(Group& g, std::uint64_t seq)
    {
        Row r;
        r.seq = seq;
        r.cells = std::move(g.key);
        if (opts_.count)
            r.cells.push_back(countJson(g.count));
        for (const Aggregate& a : opts_.aggregates) {
            AggState& s = g.aggs[a.slot];
            if (s.n == 0) {
                r.cells.push_back(JsonValue{});
                continue;
            }
            double v = 0;
            switch (a.kind) {
            case AggKind::sum:  v = s.sum; break;
            case AggKind::min:  v = s.min; break;
            case AggKind::max:  v = s.max; break;
            case AggKind::mean: v = s.sum / static_cast<double>(s.n); break;
            case AggKind::p50:  v = nearestRank(s.values, 50); break;
            case AggKind::p95:  v = nearestRank(s.values, 95); break;
            }
            r.cells.push_back(numberJson(v));
        }
        for (const AggState& s : g.aggs)
            r.cells.push_back(countJson(s.skipped));
        for (const SortKey& k : opts_.sort)
            r.keys.push_back(sortValueOf(r.cells[k.index]));
        return r;
    }

    Options& opts_;
    Sink err_;
    Emitter emitter_;
    std::vector<std::string> columns_;
    bool passHeader_ = false;
    std::vector<JsonPath> paths_;
    std::vector<Row> rows_;
    std::unordered_map<std::string, std::size_t> groupIndex_;
    std::vector<Group> groups_;
    std::uint64_t seq_ = 0;
    std::uint64_t records_ = 0;
    std::uint64_t rejected_ = 0;
    std::uint64_t bad_ = 0;
    std::string firstBad_;
    bool stopped_ = false;
};

// Opens path (UTF-8) for reading in chunks, or a named error.
std::expected<ReadFn, std::string> openFileSource(std::string_view path)
{
    std::filesystem::path p = pathFromUtf8(path);
    FILE* raw = nullptr;
#ifdef _WIN32
    if (_wfopen_s(&raw, p.c_str(), L"rb") != 0)
        raw = nullptr;
#else
    raw = std::fopen(p.c_str(), "rb");
#endif
    if (!raw)
        return std::unexpected("cannot open '" + std::string(path) + "': " + std::error_code(errno, std::generic_category()).message());
    std::shared_ptr<FILE> file(raw, [](FILE* f) { std::fclose(f); });
    std::string name(path);
    return ReadFn([file, name](std::span<char> buf) -> std::expected<std::size_t, std::string> {
        std::size_t n = std::fread(buf.data(), 1, buf.size(), file.get());
        if (n == 0 && std::ferror(file.get()))
            return std::unexpected("cannot read '" + name + "'");
        return n;
    });
}

std::expected<std::size_t, std::string> readRealStdinChunk(std::span<char> buf)
{
    std::size_t n = std::fread(buf.data(), 1, buf.size(), stdin);
    if (n == 0 && std::ferror(stdin))
        return std::unexpected("cannot read stdin: " + std::error_code(errno, std::generic_category()).message());
    return n;
}

} // namespace

void appendCsvField(std::string& out, std::string_view field)
{
    if (field.find_first_of(",\"\r\n") == std::string_view::npos) {
        out += field;
        return;
    }
    out.push_back('"');
    for (char c : field) {
        if (c == '"')
            out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
}

int runTableWithIo(std::span<const std::string_view> args, Sink out, Sink err, const TableIo& io)
{
    auto opts = parseTableArgs(args);
    if (!opts) {
        say(err, "forge table: " + opts.error() + "\n");
        return 2;
    }
    if (opts->help) {
        sayHelp(out, tableUsage());
        return 0;
    }
    if (opts->inputs.empty()) {
        if (io.stdinIsTty()) {
            say(err, "forge table: no input file and stdin is a terminal; pass a file or pipe records on stdin\n");
            return 2;
        }
        opts->inputs.push_back("-");
    }
    std::vector<InputFormat> formats;
    for (std::string_view input : opts->inputs) {
        if (opts->format) {
            formats.push_back(*opts->format);
        } else if (input == "-") {
            formats.push_back(InputFormat::jsonl);
        } else {
            auto f = formatFromName(input);
            if (!f) {
                say(err, "forge table: " + f.error() + "\n");
                return 2;
            }
            formats.push_back(*f);
        }
    }
    Engine engine(*opts, out, err);
    for (std::size_t i = 0; i < opts->inputs.size() && !engine.stopped(); ++i) {
        std::string_view input = opts->inputs[i];
        ReadFn source;
        if (input == "-") {
            source = io.readStdin;
        } else {
            auto file = openFileSource(input);
            if (!file) {
                say(err, "forge table: " + file.error() + "\n");
                return 1;
            }
            source = std::move(*file);
        }
        if (int code = engine.read(input == "-" ? "<stdin>" : input, formats[i], std::move(source)))
            return code;
    }
    return engine.finish();
}

int tableCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    TableIo io{ readRealStdinChunk, realStdinIsTty };
    return runTableWithIo(args, out, err, io);
}

#ifdef FORGE_TESTS
namespace {

struct TableRun {
    int code = 0;
    std::string out;
    std::string err;
};

void tableWrite(void* context, std::string_view text)
{
    *static_cast<std::string*>(context) += text;
}

// Runs forge table with stdin served piece bytes per read, so records cross read boundaries.
TableRun runTable(std::vector<std::string_view> args, std::string stdinText = {}, std::size_t piece = 7)
{
    TableRun r;
    auto pos = std::make_shared<std::size_t>(0);
    TableIo io{ [stdinText = std::move(stdinText), pos, piece](std::span<char> buf) -> std::expected<std::size_t, std::string> {
                   std::size_t n = std::min({ piece, buf.size(), stdinText.size() - *pos });
                   std::memcpy(buf.data(), stdinText.data() + *pos, n);
                   *pos += n;
                   return n;
               },
                []() { return false; } };
    r.code = runTableWithIo(args, Sink{ &r.out, tableWrite }, Sink{ &r.err, tableWrite }, io);
    return r;
}

} // namespace

int runTableTests()
{
    int checks = 0;
    int failures = 0;
    auto check = [&](bool ok, const char* expr, int line) {
        ++checks;
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "table test failed at line %d: %s\n", line, expr);
        }
    };
#define CHECK_TABLE(expr) check(static_cast<bool>(expr), #expr, __LINE__)
    namespace fs = std::filesystem;

    // CSV per RFC 4180: quoted commas, doubled quotes, embedded LF and CRLF, CRLF ends, BOM, empty
    // fields; 7-byte reads put record boundaries inside reads, and one read of everything agrees.
    {
        std::string csv = "\xEF\xBB\xBFname,note,n\r\n"
                          "a,\"x, y\",1\r\n"
                          "b,\"say \"\"hi\"\"\",\r\n"
                          "c,\"two\nlines\",3\r\n"
                          "d,\"crlf\r\ninside\",4\r\n"
                          "\r\n"
                          ",,\r\n";
        auto r = runTable({ "--format", "csv" }, csv);
        std::string expected = "{\"name\":\"a\",\"note\":\"x, y\",\"n\":\"1\"}\n"
                               "{\"name\":\"b\",\"note\":\"say \\\"hi\\\"\",\"n\":\"\"}\n"
                               "{\"name\":\"c\",\"note\":\"two\\nlines\",\"n\":\"3\"}\n"
                               "{\"name\":\"d\",\"note\":\"crlf\\r\\ninside\",\"n\":\"4\"}\n"
                               "{\"name\":\"\",\"note\":\"\",\"n\":\"\"}\n";
        CHECK_TABLE(r.code == 0 && r.out == expected && r.err.empty());
        auto whole = runTable({ "--format", "csv" }, csv, csv.size());
        CHECK_TABLE(whole.code == 0 && whole.out == expected);
        // Round trip through --csv quotes what needs it and nothing else.
        auto back = runTable({ "--format", "csv", "--csv" }, csv);
        CHECK_TABLE(back.code == 0 && back.out == "name,note,n\na,\"x, y\",1\nb,\"say \"\"hi\"\"\",\nc,\"two\nlines\",3\nd,\"crlf\r\ninside\",4\n,,\n");
    }

    // Malformed CSV names file:line and stops; --skip-bad counts, reports the first, and resumes at
    // the next line.
    {
        std::string csv = "a,b\n1,2\n3,x\"y\n4\n5,\"6\" \n7,8\n";
        auto r = runTable({ "--format", "csv" }, csv);
        CHECK_TABLE(r.code == 1 && r.err == "forge table: <stdin>:3: '\"' inside an unquoted field (byte 4 of the line); quote the whole field and double the quote\n");
        auto skip = runTable({ "--format", "csv", "--skip-bad", "--select", "a" }, csv);
        CHECK_TABLE(skip.code == 0 && skip.out == "{\"a\":\"1\"}\n{\"a\":\"7\"}\n");
        CHECK_TABLE(skip.err == "forge table: skipped 3 malformed records; first: <stdin>:3: '\"' inside an unquoted field (byte 4 of the line); quote the whole field and double the quote\n");
        auto open = runTable({ "--format", "csv" }, "a\n\"never closed\nmore\n");
        CHECK_TABLE(open.code == 1 && open.err == "forge table: <stdin>:2: a quoted field is not closed before the end of the input\n");
        auto count = runTable({ "--format", "csv" }, "a,b\n1\n");
        CHECK_TABLE(count.code == 1 && count.err == "forge table: <stdin>:2: a record of 1 fields under a header of 2\n");
    }

    // TSV has no quoting: quotes are text; a header name is matched exactly, unicode included.
    {
        auto r = runTable({ "--format", "tsv", "--select", "na\xC3\xAFve,b" }, "na\xC3\xAFve\tb\r\n\"q\"\tx,y\n");
        CHECK_TABLE(r.code == 0 && r.out == "{\"na\xC3\xAFve\":\"\\\"q\\\"\",\"b\":\"x,y\"}\n");
        auto missing = runTable({ "--format", "tsv", "--select", "c" }, "a\tb\n1\t2\n");
        CHECK_TABLE(missing.code == 2 && missing.err == "forge table: <stdin>: no column 'c' in the header (a, b)\n");
        auto twice = runTable({ "--format", "tsv" }, "a\ta\n");
        CHECK_TABLE(twice.code == 2);
    }

    // JSONL: nested paths, indices, missing fields left out, blank lines skipped, whole records
    // passed through byte for byte; bad JSON, non-objects and invalid UTF-8 are named errors.
    {
        std::string jsonl = "{\"a\":{\"b\":[10,20]},\"t\":\"x\"}\n\n  {\"t\":\"y\", \"a\":5}  \r\n{\"t\":\"z\",\"a\":{\"b\":[]}}\n";
        auto r = runTable({ "--select", "t,a.b[0],a.b[-1],a.c" }, jsonl);
        CHECK_TABLE(r.code == 0 && r.out == "{\"t\":\"x\",\"a.b[0]\":10,\"a.b[-1]\":20}\n{\"t\":\"y\"}\n{\"t\":\"z\"}\n");
        auto pass = runTable({}, jsonl);
        CHECK_TABLE(pass.code == 0 && pass.out == "{\"a\":{\"b\":[10,20]},\"t\":\"x\"}\n{\"t\":\"y\", \"a\":5}\n{\"t\":\"z\",\"a\":{\"b\":[]}}\n");
        auto badJson = runTable({}, "{\"a\":1}\n{\"a\":}\n");
        CHECK_TABLE(badJson.code == 1 && badJson.err.starts_with("forge table: <stdin>:2: column 6: "));
        auto array = runTable({}, "[1,2]\n");
        CHECK_TABLE(array.code == 1 && array.err == "forge table: <stdin>:1: a JSON value that is not an object\n");
        auto utf8 = runTable({}, "{\"a\":\"\xC3\x28\"}\n");
        CHECK_TABLE(utf8.code == 1 && utf8.err.starts_with("forge table: <stdin>:1: not valid UTF-8"));
        auto skip = runTable({ "--skip-bad", "--count" }, "{\"a\":1}\nnope\n[]\n{\"b\":2}\n");
        CHECK_TABLE(skip.code == 0 && skip.out == "{\"count\":2}\n" && skip.err.starts_with("forge table: skipped 2 malformed records; first: <stdin>:2: "));
        auto wildcard = runTable({ "--select", "a[]" }, "{\"a\":[1]}\n");
        CHECK_TABLE(wildcard.code == 2 && wildcard.err.starts_with("forge table: field 'a[]': path must name one value"));
        // A \u escape and the literal UTF-8 are one group.
        auto uni = runTable({ "--group-by", "k", "--count" }, "{\"k\":\"\\u00e9\"}\n{\"k\":\"\xC3\xA9\"}\n");
        CHECK_TABLE(uni.code == 0 && uni.out == "{\"k\":\"\xC3\xA9\",\"count\":2}\n");
    }

    // --where: every operator, numbers against numeric strings, missing fields, regex over lines,
    // AND.
    {
        std::string jsonl = "{\"id\":1,\"n\":5,\"s\":\"apple\"}\n"
                            "{\"id\":2,\"n\":\"10\",\"s\":\"Banana\\nsplit\"}\n"
                            "{\"id\":3,\"n\":\"many\",\"s\":\"\"}\n"
                            "{\"id\":4,\"s\":null}\n"
                            "{\"id\":5,\"n\":5.0,\"s\":\"5\"}\n";
        auto ids = [&](std::vector<std::string_view> where) {
            std::vector<std::string_view> args;
            for (std::string_view w : where) {
                args.push_back("--where");
                args.push_back(w);
            }
            args.push_back("--select");
            args.push_back("id");
            args.push_back("--csv");
            auto r = runTable(args, jsonl);
            return r.code == 0 ? r.out : "exit " + std::to_string(r.code) + ": " + r.err;
        };
        CHECK_TABLE(ids({ "n=5" }) == "id\n1\n5\n");
        CHECK_TABLE(ids({ "n!=5" }) == "id\n2\n3\n4\n");
        CHECK_TABLE(ids({ "s=5" }) == "id\n5\n");
        CHECK_TABLE(ids({ "n>5" }) == "id\n2\n");
        CHECK_TABLE(ids({ "n>=5" }) == "id\n1\n2\n5\n");
        CHECK_TABLE(ids({ "n<10" }) == "id\n1\n5\n");
        CHECK_TABLE(ids({ "n<=10" }) == "id\n1\n2\n5\n");
        CHECK_TABLE(ids({ "s~^split$" }) == "id\n2\n");
        CHECK_TABLE(ids({ "s~^[A-Z]" }) == "id\n2\n");
        CHECK_TABLE(ids({ "s?" }) == "id\n1\n2\n5\n");
        CHECK_TABLE(ids({ "n?", "n<=5" }) == "id\n1\n5\n");
        auto counted = runTable({ "--where", "n>1", "--count" }, jsonl);
        CHECK_TABLE(counted.out == "{\"count\":3}\n" && counted.err == "forge table: --where 'n>1': 2 records had a missing or non-numeric n (no match)\n");
        CHECK_TABLE(runTable({ "--where", "n>abc" }, jsonl).code == 2);
        CHECK_TABLE(runTable({ "--where", "s~(" }, jsonl).code == 2);
        CHECK_TABLE(runTable({ "--where", "=5" }, jsonl).code == 2);
        auto none = runTable({ "--where", "id>100" }, jsonl);
        CHECK_TABLE(none.code == 0 && none.out.empty() && none.err == "forge table: no rows: 5 records read, 5 rejected by --where\n");
    }

    // Grouping and aggregates: first-seen group order, skipped(f) counts missing and non-numeric.
    {
        std::string jsonl = "{\"g\":\"a\",\"v\":1}\n{\"g\":\"b\",\"v\":10}\n{\"g\":\"a\",\"v\":\"3\"}\n{\"g\":\"a\"}\n{\"g\":\"b\",\"v\":\"x\"}\n{\"v\":7}\n";
        auto r = runTable({ "--group-by", "g", "--count", "--sum", "v", "--min", "v", "--max", "v", "--mean", "v" }, jsonl);
        CHECK_TABLE(r.code == 0 && r.out == "{\"g\":\"a\",\"count\":3,\"sum(v)\":4,\"min(v)\":1,\"max(v)\":3,\"mean(v)\":2,\"skipped(v)\":1}\n"
                                            "{\"g\":\"b\",\"count\":2,\"sum(v)\":10,\"min(v)\":10,\"max(v)\":10,\"mean(v)\":10,\"skipped(v)\":1}\n"
                                            "{\"count\":1,\"sum(v)\":7,\"min(v)\":7,\"max(v)\":7,\"mean(v)\":7,\"skipped(v)\":0}\n");
        auto all = runTable({ "--sum", "v" }, jsonl);
        CHECK_TABLE(all.out == "{\"sum(v)\":21,\"skipped(v)\":2}\n");
        // Whole sums print as integers, fractions in shortest round-trip form.
        auto big = runTable({ "--sum", "v", "--mean", "v" }, "{\"v\":1000000000}\n{\"v\":999000000}\n{\"v\":0.5}\n");
        CHECK_TABLE(big.out == "{\"sum(v)\":1999000000.5,\"mean(v)\":666333333.5,\"skipped(v)\":0}\n");
        auto whole = runTable({ "--sum", "v" }, "{\"v\":1000000000}\n{\"v\":999000000}\n");
        CHECK_TABLE(whole.out == "{\"sum(v)\":1999000000,\"skipped(v)\":0}\n");
        auto empty = runTable({ "--count", "--mean", "v" }, "");
        CHECK_TABLE(empty.code == 0 && empty.out == "{\"count\":0,\"mean(v)\":null,\"skipped(v)\":0}\n");
        auto emptyGroups = runTable({ "--group-by", "g", "--count" }, "");
        CHECK_TABLE(emptyGroups.code == 0 && emptyGroups.out.empty() && emptyGroups.err == "forge table: no rows: 0 records read, 0 rejected by --where\n");
        auto distinct = runTable({ "--group-by", "g,v" }, "{\"g\":1,\"v\":2}\n{\"g\":1,\"v\":2}\n{\"g\":1,\"v\":\"2\"}\n");
        CHECK_TABLE(distinct.out == "{\"g\":1,\"v\":2}\n{\"g\":1,\"v\":\"2\"}\n");
        CHECK_TABLE(runTable({ "--group-by", "g", "--select", "g" }, jsonl).code == 2);
    }

    // Exact nearest-rank percentiles on known sets: 1..10 gives p50 5 (lower median) and p95 10;
    // {15,20,35,40,50} gives 35 and 50 (ranks 3 and 5); one value is every percentile.
    {
        std::string ten;
        for (int i : { 7, 1, 10, 3, 5, 2, 9, 4, 8, 6 })
            ten += "{\"v\":" + std::to_string(i) + "}\n";
        CHECK_TABLE(runTable({ "--p50", "v", "--p95", "v" }, ten).out == "{\"p50(v)\":5,\"p95(v)\":10,\"skipped(v)\":0}\n");
        CHECK_TABLE(runTable({ "--format", "csv", "--p50", "v", "--p95", "v" }, "v\n50\n15\n40\n20\n35\n").out == "{\"p50(v)\":35,\"p95(v)\":50,\"skipped(v)\":0}\n");
        CHECK_TABLE(runTable({ "--p95", "v" }, "{\"v\":-2.5}\n").out == "{\"p95(v)\":-2.5,\"skipped(v)\":0}\n");
        // 1..100: p95 is exactly the 95th value, not an interpolation.
        std::string hundred;
        for (int i = 100; i >= 1; --i)
            hundred += "{\"v\":" + std::to_string(i) + "}\n";
        CHECK_TABLE(runTable({ "--p95", "v", "--p50", "v" }, hundred).out == "{\"p95(v)\":95,\"p50(v)\":50,\"skipped(v)\":0}\n");
    }

    // Sorting: numbers by value before strings, strings bytewise, null and missing last both ways,
    // stable ties; --top with --sort keeps the same rows as a full sort cut to N.
    {
        std::string jsonl = "{\"id\":1,\"k\":\"10\"}\n{\"id\":2,\"k\":9}\n{\"id\":3}\n{\"id\":4,\"k\":\"b\"}\n{\"id\":5,\"k\":null}\n"
                            "{\"id\":6,\"k\":\"B\"}\n{\"id\":7,\"k\":9}\n";
        CHECK_TABLE(runTable({ "--sort", "k", "--select", "id", "--csv" }, jsonl).out == "id\n2\n7\n1\n6\n4\n5\n3\n");
        CHECK_TABLE(runTable({ "--sort", "k:desc", "--select", "id", "--csv" }, jsonl).out == "id\n4\n6\n1\n2\n7\n5\n3\n");
        CHECK_TABLE(runTable({ "--sort", "k:desc,id:desc", "--select", "id", "--csv" }, jsonl).out == "id\n4\n6\n1\n7\n2\n5\n3\n");
        std::string many;
        for (int i = 0; i < 500; ++i)
            many += "{\"id\":" + std::to_string(i) + ",\"k\":" + std::to_string((i * 37) % 23) + "}\n";
        auto full = runTable({ "--sort", "k:desc", "--select", "id" }, many);
        auto top = runTable({ "--sort", "k:desc", "--select", "id", "--top", "7" }, many);
        std::string firstSeven;
        std::size_t at = 0;
        for (int i = 0; i < 7; ++i)
            at = full.out.find('\n', at) + 1;
        firstSeven = full.out.substr(0, at);
        CHECK_TABLE(top.code == 0 && top.out == firstSeven);
        auto groups = runTable({ "--group-by", "t", "--count", "--sort", "count:desc", "--top", "2" }, "{\"t\":\"a\"}\n{\"t\":\"b\"}\n{\"t\":\"b\"}\n{\"t\":\"c\"}\n{\"t\":\"c\"}\n");
        CHECK_TABLE(groups.out == "{\"t\":\"b\",\"count\":2}\n{\"t\":\"c\",\"count\":2}\n");
        CHECK_TABLE(runTable({ "--group-by", "t", "--count", "--sort", "nope" }, "").code == 2);
    }

    // --top without --sort stops reading: a read error after the first rows is never reached.
    {
        std::string rows;
        for (int i = 0; i < 100; ++i)
            rows += "{\"i\":" + std::to_string(i) + "}\n";
        int reads = 0;
        TableIo io{ [&](std::span<char> buf) -> std::expected<std::size_t, std::string> {
                       if (reads++ > 0)
                           return std::unexpected("broken pipe");
                       std::memcpy(buf.data(), rows.data(), rows.size());
                       return rows.size();
                   },
                    []() { return false; } };
        std::string out, err;
        std::vector<std::string_view> topArgs{ "--top", "2" };
        int code = runTableWithIo(topArgs, Sink{ &out, tableWrite }, Sink{ &err, tableWrite }, io);
        CHECK_TABLE(code == 0 && out == "{\"i\":0}\n{\"i\":1}\n" && reads == 1);
        reads = 0;
        out.clear();
        err.clear();
        std::vector<std::string_view> allArgs;
        code = runTableWithIo(allArgs, Sink{ &out, tableWrite }, Sink{ &err, tableWrite }, io);
        CHECK_TABLE(code == 1 && err == "forge table: <stdin>: broken pipe\n");
    }

    // Output: --json is one array; --text aligns, right-aligns numbers, escapes control characters
    // and cuts wide cells to --width code points with U+2026.
    {
        std::string jsonl = "{\"name\":\"\xC3\xA9t\xC3\xA9\",\"n\":5}\n{\"name\":\"a\\tb\",\"n\":123}\n{\"name\":\"abcdefghijklmnop\",\"n\":-1}\n";
        CHECK_TABLE(runTable({ "--select", "n", "--json" }, jsonl).out == "[{\"n\":5},{\"n\":123},{\"n\":-1}]\n");
        CHECK_TABLE(runTable({ "--select", "n", "--json", "--where", "n>1000" }, jsonl).out == "[]\n");
        auto text = runTable({ "--select", "name,n", "--text", "--width", "8" }, jsonl);
        CHECK_TABLE(text.code == 0 && text.out == "name        n\n"
                                                  "\xC3\xA9t\xC3\xA9         5\n"
                                                  "a\\tb      123\n"
                                                  "abcdefg\xE2\x80\xA6   -1\n");
        CHECK_TABLE(runTable({ "--csv" }, jsonl).code == 2);
        CHECK_TABLE(runTable({ "--width", "8" }, jsonl).code == 2);
    }

    // Files: format from the extension, read in order, a missing file and an unknown extension
    // named.
    {
        fs::path dir = fs::temp_directory_path() / ("forge-table-test-" + std::to_string(std::hash<std::string>{}(__FILE__)));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        auto write = [](const fs::path& p, std::string_view text) {
            std::ofstream f(p, std::ios::binary);
            f.write(text.data(), static_cast<std::streamsize>(text.size()));
        };
        write(dir / "a.csv", "t,v\nx,1\n");
        write(dir / "b.JSONL", "{\"t\":\"y\",\"v\":2}\n");
        write(dir / "c.tsv", "v\tt\n3\tx\n");
        write(dir / "d.json", "{}");
        std::string a = pathToUtf8(dir / "a.csv"), b = pathToUtf8(dir / "b.JSONL"), c = pathToUtf8(dir / "c.tsv"), d = pathToUtf8(dir / "d.json");
        auto r = runTable({ a, b, c, "--group-by", "t", "--sum", "v" });
        CHECK_TABLE(r.code == 0 && r.out == "{\"t\":\"x\",\"sum(v)\":4,\"skipped(v)\":0}\n{\"t\":\"y\",\"sum(v)\":2,\"skipped(v)\":0}\n");
        auto mixed = runTable({ a, c });
        CHECK_TABLE(mixed.code == 2 && mixed.err.find("header differs") != std::string::npos);
        auto json = runTable({ d });
        CHECK_TABLE(json.code == 2 && json.err.find("forge json") != std::string::npos);
        auto missing = runTable({ pathToUtf8(dir / "none.csv") });
        CHECK_TABLE(missing.code == 1 && missing.err.starts_with("forge table: cannot open"));
        fs::remove_all(dir, ec);
    }

    // Arguments.
    {
        CHECK_TABLE(runTable({ "--help" }).code == 0);
        CHECK_TABLE(runTable({ "--bogus" }).code == 2);
        CHECK_TABLE(runTable({ "--top", "0" }).code == 2);
        CHECK_TABLE(runTable({ "--json", "--csv" }).code == 2);
        CHECK_TABLE(runTable({ "--select", "a,,b" }).code == 2);
        CHECK_TABLE(runTable({ "--sum", "a", "--sum", "b" }).code == 2);
        auto quotedKey = runTable({ "--select", "[\"a,b\"]" }, "{\"a,b\":1}\n");
        CHECK_TABLE(quotedKey.code == 0 && quotedKey.out == "{\"[\\\"a,b\\\"]\":1}\n");
    }

    // Streaming: 16 MiB of generated lines pass through a reader whose buffer stays near one read
    // plus the longest line, not the input size.
    {
        const std::size_t total = 16u << 20;
        std::size_t produced = 0;
        std::string line = "{\"k\":\"" + std::string(90, 'x') + "\"}\n";
        LineReader reader([&](std::span<char> buf) -> std::expected<std::size_t, std::string> {
            std::size_t n = std::min(buf.size(), total - produced);
            for (std::size_t i = 0; i < n; ++i)
                buf[i] = line[(produced + i) % line.size()];
            produced += n;
            return n;
        });
        std::uint64_t lines = 0;
        std::size_t maxCapacity = 0;
        while (true) {
            auto next = reader.next();
            if (!next || !*next)
                break;
            ++lines;
            maxCapacity = std::max(maxCapacity, reader.capacity());
        }
        CHECK_TABLE(produced == total && lines == (total + line.size() - 1) / line.size());
        CHECK_TABLE(maxCapacity <= 4 * readChunk);
    }

#undef CHECK_TABLE
    std::fprintf(stderr, "table: %d checks, %d failures\n", checks, failures);
    return failures;
}
#endif
