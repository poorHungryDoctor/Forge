// forge json: fast cross-platform JSON query, shape, format, diff, check, set, and del.
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

std::string jsonUsage()
{
    return "usage: forge json <subcommand> [arguments]\n"
           "\n"
           "subcommands:\n"
           "  shape   [file|-] [--depth N] [--max-keys N] [--pretty]\n"
           "          Summarize document structure (types, keys, array length, merged element schema).\n"
           "  get     <path> [file|-] [--raw] [--pretty] [--limit N] [--count] [--first]\n"
           "          Query values by path expression (.field, [\"key\"], [i], [-i], [], .*, [a:b], [?pred]).\n"
           "  pretty  [file|-] [--indent N] [--sort-keys] [--in-place]\n"
           "          Format JSON with N-space indentation (default 2, range 1..8).\n"
           "  compact [file|-] [--sort-keys] [--in-place]\n"
           "          Minify JSON to one compact line.\n"
           "  check   [file...]\n"
           "          Validate JSON file(s) or stdin with <source>:<line>:<col> errors on stderr.\n"
           "  diff    <fileA> <fileB> [--limit N] [--pretty]\n"
           "          Semantic structural diff ignoring formatting and object key order.\n"
           "  set     <path> <value> [file|-] [--raw] [--pretty] [--in-place]\n"
           "          Set an object key or replace/append ([-]) an array element.\n"
           "  del     <path> [file|-] [--pretty] [--in-place]\n"
           "          Delete an object key or array element at a concrete path.\n"
           "\n"
           "input: file path, '-' for stdin, or omitted file when stdin is piped/redirected.\n"
           "       Omitting the file on an interactive terminal exits 2 instead of blocking.\n"
           "exit codes: 0 success (or equal for diff), 1 runtime/parse error (or mismatch for check/diff),\n"
           "            2 invalid arguments, missing concrete target path, or diff error.\n";
}

void appendEscapedString(std::string& out, std::string_view text)
{
    constexpr char hex[] = "0123456789abcdef";
    out.push_back('"');
    for (unsigned char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out.push_back(hex[c >> 4]);
                out.push_back(hex[c & 15]);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

void appendNumber(std::string& out, const JsonValue& v)
{
    if (!v.numRaw.empty()) {
        out += v.numRaw;
        return;
    }
    if (v.intVal.has_value()) {
        char buf[32];
        auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), *v.intVal);
        if (ec == std::errc()) {
            out.append(buf, end);
            return;
        }
    }
    if (std::isfinite(v.numVal)) {
        char buf[64];
        auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), v.numVal);
        if (ec == std::errc()) {
            out.append(buf, end);
            return;
        }
    }
    out += "0";
}

void formatInto(const JsonValue& v, int indent, bool sortKeys, int depth, std::string& out)
{
    switch (v.kind) {
    case JsonValue::Kind::nullValue:
        out += "null";
        return;
    case JsonValue::Kind::boolean:
        out += v.boolVal ? "true" : "false";
        return;
    case JsonValue::Kind::number:
        appendNumber(out, v);
        return;
    case JsonValue::Kind::string:
        appendEscapedString(out, v.strVal);
        return;
    case JsonValue::Kind::array:
        if (v.arrVal.empty()) {
            out += "[]";
            return;
        }
        out.push_back('[');
        if (indent > 0)
            out.push_back('\n');
        for (std::size_t i = 0; i < v.arrVal.size(); ++i) {
            if (indent > 0)
                out.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
            formatInto(v.arrVal[i], indent, sortKeys, depth + 1, out);
            if (i + 1 < v.arrVal.size())
                out.push_back(',');
            if (indent > 0)
                out.push_back('\n');
        }
        if (indent > 0)
            out.append(static_cast<std::size_t>(depth * indent), ' ');
        out.push_back(']');
        return;
    case JsonValue::Kind::object:
        if (v.objKeys.empty()) {
            out += "{}";
            return;
        }
        std::vector<std::size_t> order(v.objKeys.size());
        for (std::size_t i = 0; i < order.size(); ++i)
            order[i] = i;
        if (sortKeys) {
            std::stable_sort(order.begin(), order.end(),
                             [&](std::size_t a, std::size_t b) { return v.objKeys[a] < v.objKeys[b]; });
        }
        out.push_back('{');
        if (indent > 0)
            out.push_back('\n');
        for (std::size_t i = 0; i < order.size(); ++i) {
            std::size_t idx = order[i];
            if (indent > 0)
                out.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
            appendEscapedString(out, v.objKeys[idx]);
            out.push_back(':');
            if (indent > 0)
                out.push_back(' ');
            formatInto(v.objVals[idx], indent, sortKeys, depth + 1, out);
            if (i + 1 < order.size())
                out.push_back(',');
            if (indent > 0)
                out.push_back('\n');
        }
        if (indent > 0)
            out.append(static_cast<std::size_t>(depth * indent), ' ');
        out.push_back('}');
        return;
    }
}

// Last-write lookup for duplicate object keys (consistent with RFC 8259 / spec §3).
const JsonValue* lastValueForKey(const JsonValue& obj, std::string_view key)
{
    if (!obj.isObject())
        return nullptr;
    for (std::size_t i = obj.objKeys.size(); i > 0; --i) {
        if (obj.objKeys[i - 1] == key)
            return &obj.objVals[i - 1];
    }
    return nullptr;
}

JsonValue* lastValueForKeyMut(JsonValue& obj, std::string_view key)
{
    if (!obj.isObject())
        return nullptr;
    for (std::size_t i = obj.objKeys.size(); i > 0; --i) {
        if (obj.objKeys[i - 1] == key)
            return &obj.objVals[i - 1];
    }
    return nullptr;
}

struct ExactInt {
    bool valid = false;
    bool negative = false;
    std::int64_t s = 0;
    std::uint64_t u = 0;
};

ExactInt extractExactInt(const JsonValue& v)
{
    ExactInt out;
    if (!v.isNumber())
        return out;
    if (!v.numRaw.empty()) {
        if (v.numRaw.find_first_of(".eE") != std::string::npos)
            return out;
        if (v.numRaw[0] == '-') {
            std::int64_t sv = 0;
            auto [p, ec] = std::from_chars(v.numRaw.data(), v.numRaw.data() + v.numRaw.size(), sv);
            if (ec == std::errc() && p == v.numRaw.data() + v.numRaw.size()) {
                out.valid = true;
                out.negative = sv < 0;
                out.s = sv;
                if (sv >= 0)
                    out.u = static_cast<std::uint64_t>(sv);
            }
        } else {
            std::uint64_t uv = 0;
            auto [p, ec] = std::from_chars(v.numRaw.data(), v.numRaw.data() + v.numRaw.size(), uv);
            if (ec == std::errc() && p == v.numRaw.data() + v.numRaw.size()) {
                out.valid = true;
                out.negative = false;
                out.u = uv;
                if (uv <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                    out.s = static_cast<std::int64_t>(uv);
            }
        }
        return out;
    }
    if (v.intVal.has_value()) {
        out.valid = true;
        out.negative = *v.intVal < 0;
        out.s = *v.intVal;
        if (*v.intVal >= 0)
            out.u = static_cast<std::uint64_t>(*v.intVal);
    }
    return out;
}

int compareExactInts(const ExactInt& a, const ExactInt& b)
{
    if (a.negative != b.negative)
        return a.negative ? -1 : 1;
    if (a.negative)
        return a.s < b.s ? -1 : (a.s > b.s ? 1 : 0);
    return a.u < b.u ? -1 : (a.u > b.u ? 1 : 0);
}

int compareExactIntToDouble(const ExactInt& a, double d)
{
    if (d < -0x1p63)
        return 1;
    if (d >= 0x1p64)
        return -1;
    double tr = std::trunc(d);
    if (tr != d) {
        // Any finite double with a non-zero fractional part has |d| < 2^53, so floor(d) fits int64_t.
        double fl = std::floor(d);
        ExactInt flInt;
        flInt.valid = true;
        flInt.s = static_cast<std::int64_t>(fl);
        flInt.negative = flInt.s < 0;
        if (!flInt.negative)
            flInt.u = static_cast<std::uint64_t>(flInt.s);
        int c = compareExactInts(a, flInt);
        return c <= 0 ? -1 : 1;
    }
    ExactInt dInt;
    dInt.valid = true;
    if (d < 0.0) {
        dInt.negative = true;
        dInt.s = static_cast<std::int64_t>(d);
    } else {
        dInt.negative = false;
        dInt.u = static_cast<std::uint64_t>(d);
        if (dInt.u <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            dInt.s = static_cast<std::int64_t>(dInt.u);
    }
    return compareExactInts(a, dInt);
}

int compareJsonNumbers(const JsonValue& a, const JsonValue& b)
{
    ExactInt ea = extractExactInt(a);
    ExactInt eb = extractExactInt(b);
    if (ea.valid && eb.valid)
        return compareExactInts(ea, eb);
    if (ea.valid)
        return compareExactIntToDouble(ea, b.numVal);
    if (eb.valid)
        return -compareExactIntToDouble(eb, a.numVal);
    if (a.numVal < b.numVal)
        return -1;
    if (a.numVal > b.numVal)
        return 1;
    return 0;
}

bool jsonValuesEqual(const JsonValue& a, const JsonValue& b)
{
    if (a.kind != b.kind)
        return false;
    switch (a.kind) {
    case JsonValue::Kind::nullValue:
        return true;
    case JsonValue::Kind::boolean:
        return a.boolVal == b.boolVal;
    case JsonValue::Kind::number:
        return compareJsonNumbers(a, b) == 0;
    case JsonValue::Kind::string:
        return a.strVal == b.strVal;
    case JsonValue::Kind::array:
        if (a.arrVal.size() != b.arrVal.size())
            return false;
        for (std::size_t i = 0; i < a.arrVal.size(); ++i)
            if (!jsonValuesEqual(a.arrVal[i], b.arrVal[i]))
                return false;
        return true;
    case JsonValue::Kind::object: {
        std::map<std::string_view, const JsonValue*> ma, mb;
        for (std::size_t i = 0; i < a.objKeys.size(); ++i)
            ma[a.objKeys[i]] = &a.objVals[i];
        for (std::size_t i = 0; i < b.objKeys.size(); ++i)
            mb[b.objKeys[i]] = &b.objVals[i];
        if (ma.size() != mb.size())
            return false;
        auto ia = ma.begin();
        auto ib = mb.begin();
        for (; ia != ma.end(); ++ia, ++ib) {
            if (ia->first != ib->first || !jsonValuesEqual(*ia->second, *ib->second))
                return false;
        }
        return true;
    }
    }
    return false;
}

bool isCanonicalIdentifier(std::string_view key)
{
    if (key.empty())
        return false;
    auto isStart = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    };
    auto isCont = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    };
    if (!isStart(key[0]))
        return false;
    for (std::size_t i = 1; i < key.size(); ++i)
        if (!isCont(key[i]))
            return false;
    return true;
}

std::string appendCanonicalKey(const std::string& base, std::string_view key)
{
    if (isCanonicalIdentifier(key)) {
        if (base == ".")
            return "." + std::string(key);
        return base + "." + std::string(key);
    }
    std::string out = base;
    out.push_back('[');
    appendEscapedString(out, key);
    out.push_back(']');
    return out;
}

std::string appendCanonicalIndex(const std::string& base, std::size_t idx)
{
    return base + "[" + std::to_string(idx) + "]";
}

enum class FilterOp {
    Truthy,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    ContainsIgnoreCase
};

struct PathSegment {
    enum class Kind {
        Field,
        Index,
        Append,
        WildcardArray,
        WildcardObject,
        Slice,
        Filter
    };
    Kind kind = Kind::Field;
    std::string key;
    std::int64_t index = 0;
    std::optional<std::int64_t> sliceStart;
    std::optional<std::int64_t> sliceEnd;
    std::vector<std::string> filterFieldPath;
    FilterOp filterOp = FilterOp::Truthy;
    JsonValue filterRhs;

    bool isMulti() const
    {
        return kind == Kind::WildcardArray || kind == Kind::WildcardObject || kind == Kind::Slice ||
               kind == Kind::Filter;
    }
};

std::expected<std::string, std::string> scanQuotedString(std::string_view s, std::size_t& pos)
{
    if (pos >= s.size() || s[pos] != '"')
        return std::unexpected("expected '\"' in path");
    std::size_t start = pos++;
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '\\') {
            if (pos >= s.size())
                return std::unexpected("unterminated escape in quoted path key");
            ++pos;
        } else if (c == '"') {
            auto parsed = parseJsonDetailed(s.substr(start, pos - start));
            if (!parsed || !parsed->isString())
                return std::unexpected("invalid quoted string in path: " +
                                       (parsed ? std::string("not a string") : parsed.error().message));
            return std::move(parsed->strVal);
        }
    }
    return std::unexpected("unterminated quoted string in path");
}

bool isBareFieldChar(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
           c == '$';
}

std::optional<std::int64_t> parseSignedInt64(std::string_view text)
{
    if (text.empty())
        return std::nullopt;
    std::size_t start = (text[0] == '-') ? 1 : 0;
    if (start == text.size())
        return std::nullopt;
    for (std::size_t i = start; i < text.size(); ++i)
        if (text[i] < '0' || text[i] > '9')
            return std::nullopt;
    std::int64_t v = 0;
    auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc() || p != text.data() + text.size())
        return std::nullopt;
    return v;
}

std::expected<PathSegment, std::string> parseFilterBracket(std::string_view s, std::size_t& pos)
{
    // pos is right after "[?"
    auto skipWs = [&] {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t'))
            ++pos;
    };
    PathSegment seg;
    seg.kind = PathSegment::Kind::Filter;

    skipWs();
    if (pos >= s.size() || s[pos] == ']')
        return std::unexpected("empty filter expression '[?]'");

    // Parse field path (supports quoted keys and dotted paths like a.b)
    while (true) {
        if (pos < s.size() && s[pos] == '"') {
            auto key = scanQuotedString(s, pos);
            if (!key)
                return std::unexpected(key.error());
            seg.filterFieldPath.push_back(std::move(*key));
        } else {
            std::size_t fStart = pos;
            while (pos < s.size() && isBareFieldChar(s[pos]))
                ++pos;
            if (pos == fStart)
                return std::unexpected("expected field name in filter expression");
            seg.filterFieldPath.emplace_back(s.substr(fStart, pos - fStart));
        }
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            continue;
        }
        break;
    }

    skipWs();
    if (pos < s.size() && s[pos] == ']') {
        ++pos;
        seg.filterOp = FilterOp::Truthy;
        return seg;
    }

    // Parse operator
    if (pos + 2 <= s.size() && s.substr(pos, 2) == "==") {
        seg.filterOp = FilterOp::Eq;
        pos += 2;
    } else if (pos + 2 <= s.size() && s.substr(pos, 2) == "!=") {
        seg.filterOp = FilterOp::Ne;
        pos += 2;
    } else if (pos + 2 <= s.size() && s.substr(pos, 2) == "<=") {
        seg.filterOp = FilterOp::Le;
        pos += 2;
    } else if (pos + 2 <= s.size() && s.substr(pos, 2) == ">=") {
        seg.filterOp = FilterOp::Ge;
        pos += 2;
    } else if (pos + 2 <= s.size() && s.substr(pos, 2) == "~=") {
        seg.filterOp = FilterOp::ContainsIgnoreCase;
        pos += 2;
    } else if (pos < s.size() && s[pos] == '<') {
        seg.filterOp = FilterOp::Lt;
        ++pos;
    } else if (pos < s.size() && s[pos] == '>') {
        seg.filterOp = FilterOp::Gt;
        ++pos;
    } else {
        return std::unexpected("expected filter operator (==, !=, <, <=, >, >=, ~=) or ']'");
    }

    skipWs();
    if (pos >= s.size() || s[pos] == ']')
        return std::unexpected("expected value after filter operator");

    if (s[pos] == '"') {
        auto str = scanQuotedString(s, pos);
        if (!str)
            return std::unexpected(str.error());
        seg.filterRhs.kind = JsonValue::Kind::string;
        seg.filterRhs.strVal = std::move(*str);
        skipWs();
        if (pos >= s.size() || s[pos] != ']')
            return std::unexpected("expected ']' to close filter expression");
        ++pos;
        return seg;
    }

    std::size_t valStart = pos;
    while (pos < s.size() && s[pos] != ']' && s[pos] != ' ' && s[pos] != '\t')
        ++pos;
    std::string_view token = s.substr(valStart, pos - valStart);
    skipWs();
    if (pos >= s.size() || s[pos] != ']')
        return std::unexpected("expected ']' to close filter expression");
    ++pos;

    if (token == "true" || token == "false" || token == "null" ||
        (!token.empty() && (token[0] == '-' || (token[0] >= '0' && token[0] <= '9')))) {
        if (auto lit = parseJsonDetailed(token)) {
            seg.filterRhs = std::move(*lit);
            return seg;
        }
    }
    seg.filterRhs.kind = JsonValue::Kind::string;
    seg.filterRhs.strVal = std::string(token);
    return seg;
}

std::expected<std::vector<PathSegment>, std::string> parseJsonPath(std::string_view expr)
{
    if (expr.empty())
        return std::unexpected("path expression cannot be empty");
    if (expr == ".")
        return std::vector<PathSegment>{};
    if (expr[0] != '.' && expr[0] != '[')
        return std::unexpected("path must start with '.' or '[': " + std::string(expr));

    std::vector<PathSegment> segs;
    std::size_t pos = 0;
    while (pos < expr.size()) {
        if (expr[pos] == '.') {
            ++pos;
            if (pos >= expr.size())
                return std::unexpected("trailing '.' in path: " + std::string(expr));
            if (expr[pos] == '*') {
                ++pos;
                PathSegment s;
                s.kind = PathSegment::Kind::WildcardObject;
                segs.push_back(std::move(s));
                continue;
            }
            if (expr[pos] == '[') {
                // Allow .["key"], .[0], .[], .[?...]
                continue;
            }
            std::size_t start = pos;
            while (pos < expr.size() && isBareFieldChar(expr[pos]))
                ++pos;
            if (pos == start)
                return std::unexpected("invalid field name in path: " + std::string(expr));
            PathSegment s;
            s.kind = PathSegment::Kind::Field;
            s.key = std::string(expr.substr(start, pos - start));
            segs.push_back(std::move(s));
        } else if (expr[pos] == '[') {
            ++pos;
            if (pos >= expr.size())
                return std::unexpected("unterminated '[' in path: " + std::string(expr));
            if (expr[pos] == ']') {
                ++pos;
                PathSegment s;
                s.kind = PathSegment::Kind::WildcardArray;
                segs.push_back(std::move(s));
                continue;
            }
            if (expr[pos] == '"') {
                auto key = scanQuotedString(expr, pos);
                if (!key)
                    return std::unexpected(key.error());
                if (pos >= expr.size() || expr[pos] != ']')
                    return std::unexpected("expected ']' after quoted key in path");
                ++pos;
                PathSegment s;
                s.kind = PathSegment::Kind::Field;
                s.key = std::move(*key);
                segs.push_back(std::move(s));
                continue;
            }
            if (expr[pos] == '?') {
                ++pos;
                auto f = parseFilterBracket(expr, pos);
                if (!f)
                    return std::unexpected(f.error());
                segs.push_back(std::move(*f));
                continue;
            }
            std::size_t close = expr.find(']', pos);
            if (close == std::string_view::npos)
                return std::unexpected("unterminated '[' in path: " + std::string(expr));
            std::string_view inside = expr.substr(pos, close - pos);
            pos = close + 1;
            if (inside == "-") {
                PathSegment s;
                s.kind = PathSegment::Kind::Append;
                segs.push_back(std::move(s));
                continue;
            }
            std::size_t colon = inside.find(':');
            if (colon != std::string_view::npos) {
                if (inside.find(':', colon + 1) != std::string_view::npos)
                    return std::unexpected("invalid slice syntax in path: [" + std::string(inside) + "]");
                std::string_view left = inside.substr(0, colon);
                std::string_view right = inside.substr(colon + 1);
                PathSegment s;
                s.kind = PathSegment::Kind::Slice;
                if (!left.empty()) {
                    auto lv = parseSignedInt64(left);
                    if (!lv)
                        return std::unexpected("invalid slice start: " + std::string(left));
                    s.sliceStart = *lv;
                }
                if (!right.empty()) {
                    auto rv = parseSignedInt64(right);
                    if (!rv)
                        return std::unexpected("invalid slice end: " + std::string(right));
                    s.sliceEnd = *rv;
                }
                segs.push_back(std::move(s));
                continue;
            }
            auto idx = parseSignedInt64(inside);
            if (!idx)
                return std::unexpected("invalid array index: [" + std::string(inside) + "]");
            PathSegment s;
            s.kind = PathSegment::Kind::Index;
            s.index = *idx;
            segs.push_back(std::move(s));
        } else {
            return std::unexpected("unexpected character '" + std::string(1, expr[pos]) + "' in path: " +
                                   std::string(expr));
        }
    }
    return segs;
}

std::optional<std::size_t> resolveIndex(std::int64_t idx, std::size_t len)
{
    std::int64_t n = static_cast<std::int64_t>(len);
    std::int64_t resolved = idx < 0 ? (n + idx) : idx;
    if (resolved < 0 || resolved >= n)
        return std::nullopt;
    return static_cast<std::size_t>(resolved);
}

// Follows Field and Index segments from root (last-write for duplicate keys). Returns the value, or
// nullptr with *why (when why is given) naming the step that did not resolve. segs: concrete only.
const JsonValue* walkConcretePath(const JsonValue& root, std::span<const PathSegment> segs, std::string* why)
{
    const JsonValue* cur = &root;
    for (const PathSegment& s : segs) {
        if (s.kind == PathSegment::Kind::Field) {
            if (!cur->isObject()) {
                if (why)
                    *why = "cannot access field '" + s.key + "' on non-object";
                return nullptr;
            }
            cur = lastValueForKey(*cur, s.key);
            if (!cur) {
                if (why)
                    *why = "key not found: " + s.key;
                return nullptr;
            }
        } else if (s.kind == PathSegment::Kind::Index) {
            if (!cur->isArray()) {
                if (why)
                    *why = "cannot index non-array with [" + std::to_string(s.index) + "]";
                return nullptr;
            }
            auto idx = resolveIndex(s.index, cur->arrVal.size());
            if (!idx) {
                if (why)
                    *why = "array index out of range: [" + std::to_string(s.index) + "]";
                return nullptr;
            }
            cur = &cur->arrVal[*idx];
        }
    }
    return cur;
}

bool isTruthy(const JsonValue& v)
{
    switch (v.kind) {
    case JsonValue::Kind::nullValue: return false;
    case JsonValue::Kind::boolean: return v.boolVal;
    case JsonValue::Kind::number: return v.numVal != 0.0 || (v.intVal && *v.intVal != 0);
    case JsonValue::Kind::string: return !v.strVal.empty();
    case JsonValue::Kind::array: return !v.arrVal.empty();
    case JsonValue::Kind::object: return !v.objKeys.empty();
    }
    return false;
}

bool containsAsciiIgnoreCase(std::string_view haystack, std::string_view needle)
{
    if (needle.empty())
        return true;
    if (needle.size() > haystack.size())
        return false;
    std::string h = lowered(haystack);
    std::string n = lowered(needle);
    return h.find(n) != std::string::npos;
}

bool matchesFilter(const JsonValue& elem, const PathSegment& seg)
{
    const JsonValue* cur = &elem;
    for (const std::string& field : seg.filterFieldPath) {
        cur = lastValueForKey(*cur, field);
        if (!cur)
            return seg.filterOp == FilterOp::Ne;
    }
    switch (seg.filterOp) {
    case FilterOp::Truthy:
        return isTruthy(*cur);
    case FilterOp::Eq:
        return jsonValuesEqual(*cur, seg.filterRhs);
    case FilterOp::Ne:
        return !jsonValuesEqual(*cur, seg.filterRhs);
    case FilterOp::Lt:
    case FilterOp::Le:
    case FilterOp::Gt:
    case FilterOp::Ge: {
        int cmp = 0;
        if (cur->isNumber() && seg.filterRhs.isNumber()) {
            cmp = compareJsonNumbers(*cur, seg.filterRhs);
        } else if (cur->isString() && seg.filterRhs.isString()) {
            cmp = cur->strVal < seg.filterRhs.strVal ? -1 : (cur->strVal > seg.filterRhs.strVal ? 1 : 0);
        } else {
            return false;
        }
        if (seg.filterOp == FilterOp::Lt) return cmp < 0;
        if (seg.filterOp == FilterOp::Le) return cmp <= 0;
        if (seg.filterOp == FilterOp::Gt) return cmp > 0;
        return cmp >= 0;
    }
    case FilterOp::ContainsIgnoreCase:
        return cur->isString() && seg.filterRhs.isString() &&
               containsAsciiIgnoreCase(cur->strVal, seg.filterRhs.strVal);
    }
    return false;
}

// --- Shape builder (incremental O(N) merge) ---

struct ShapeNode {
    std::vector<std::string> kinds;
    bool hasObject = false;
    bool objectExpanded = false;
    std::unordered_set<std::string> seenObjectKeys;
    std::vector<std::string> displayedKeyOrder;
    std::unordered_map<std::string, std::unique_ptr<ShapeNode>> keyShapes;

    bool hasArray = false;
    bool arrayExpanded = false;
    bool hasFixedLength = false;
    std::size_t fixedLength = 0;
    bool sawElements = false;
    std::unique_ptr<ShapeNode> elementShape;

    void addKind(std::string_view k)
    {
        for (const std::string& existing : kinds)
            if (existing == k)
                return;
        kinds.emplace_back(k);
    }
};

std::string_view kindName(JsonValue::Kind k)
{
    switch (k) {
    case JsonValue::Kind::nullValue: return "null";
    case JsonValue::Kind::boolean: return "bool";
    case JsonValue::Kind::number: return "number";
    case JsonValue::Kind::string: return "string";
    case JsonValue::Kind::array: return "array";
    case JsonValue::Kind::object: return "object";
    }
    return "null";
}

void mergeIntoShape(ShapeNode& node, const JsonValue& v, std::size_t depth, std::size_t maxDepth,
                    std::size_t maxKeys, bool trackArrayLength)
{
    node.addKind(kindName(v.kind));
    if (v.isObject()) {
        node.hasObject = true;
        // Deduplicate keys with last-write semantics while preserving first-seen key order
        std::vector<std::string_view> uniqueKeys;
        std::unordered_map<std::string_view, const JsonValue*> lastVals;
        lastVals.reserve(v.objKeys.size());
        for (std::size_t i = 0; i < v.objKeys.size(); ++i) {
            auto [it, inserted] = lastVals.emplace(v.objKeys[i], &v.objVals[i]);
            if (inserted)
                uniqueKeys.push_back(v.objKeys[i]);
            else
                it->second = &v.objVals[i];
        }
        for (std::string_view k : uniqueKeys)
            node.seenObjectKeys.emplace(k);

        if (depth < maxDepth) {
            node.objectExpanded = true;
            for (std::string_view k : uniqueKeys) {
                std::string keyOwned(k);
                auto it = node.keyShapes.find(keyOwned);
                if (it == node.keyShapes.end()) {
                    if (node.displayedKeyOrder.size() >= maxKeys)
                        continue;
                    auto child = std::make_unique<ShapeNode>();
                    mergeIntoShape(*child, *lastVals[k], depth + 1, maxDepth, maxKeys, true);
                    node.displayedKeyOrder.push_back(keyOwned);
                    node.keyShapes.emplace(std::move(keyOwned), std::move(child));
                } else {
                    mergeIntoShape(*it->second, *lastVals[k], depth + 1, maxDepth, maxKeys, false);
                }
            }
        }
    } else if (v.isArray()) {
        node.hasArray = true;
        if (trackArrayLength) {
            node.hasFixedLength = true;
            node.fixedLength = v.arrVal.size();
        } else {
            node.hasFixedLength = false;
        }
        if (depth < maxDepth && !v.arrVal.empty()) {
            node.arrayExpanded = true;
            node.sawElements = true;
            if (!node.elementShape)
                node.elementShape = std::make_unique<ShapeNode>();
            for (const JsonValue& elem : v.arrVal)
                mergeIntoShape(*node.elementShape, elem, depth + 1, maxDepth, maxKeys, false);
        }
    }
}

JsonValue makeIntJson(std::size_t n)
{
    JsonValue v;
    v.kind = JsonValue::Kind::number;
    v.numVal = static_cast<double>(n);
    if (n <= static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
        v.intVal = static_cast<std::int64_t>(n);
    v.numRaw = std::to_string(n);
    return v;
}

JsonValue makeStringJson(std::string s)
{
    JsonValue v;
    v.kind = JsonValue::Kind::string;
    v.strVal = std::move(s);
    return v;
}

JsonValue materializeShape(const ShapeNode& node)
{
    if (node.kinds.size() == 1) {
        const std::string& k = node.kinds[0];
        if (k == "object") {
            JsonValue obj;
            obj.kind = JsonValue::Kind::object;
            obj.setKey("type", makeStringJson("object"));
            if (node.objectExpanded) {
                JsonValue keysObj;
                keysObj.kind = JsonValue::Kind::object;
                for (const std::string& keyName : node.displayedKeyOrder) {
                    auto it = node.keyShapes.find(keyName);
                    if (it != node.keyShapes.end())
                        keysObj.setKey(keyName, materializeShape(*it->second));
                }
                obj.setKey("keys", std::move(keysObj));
            }
            obj.setKey("keyCount", makeIntJson(node.seenObjectKeys.size()));
            if (node.objectExpanded && node.seenObjectKeys.size() > node.displayedKeyOrder.size())
                obj.setKey("omittedKeys", makeIntJson(node.seenObjectKeys.size() - node.displayedKeyOrder.size()));
            return obj;
        }
        if (k == "array") {
            JsonValue arr;
            arr.kind = JsonValue::Kind::object;
            arr.setKey("type", makeStringJson("array"));
            if (node.hasFixedLength)
                arr.setKey("length", makeIntJson(node.fixedLength));
            if (node.arrayExpanded && node.sawElements && node.elementShape)
                arr.setKey("element", materializeShape(*node.elementShape));
            return arr;
        }
        return makeStringJson(k);
    }

    std::string joined;
    for (std::size_t i = 0; i < node.kinds.size(); ++i) {
        if (i > 0)
            joined.push_back('|');
        joined += node.kinds[i];
    }
    return makeStringJson(std::move(joined));
}

// --- Structural semantic diff ---

void diffRecursive(const JsonValue& a, const JsonValue& b, const std::string& path,
                   std::optional<std::size_t> limit, JsonDiffResult& out)
{
    auto record = [&](std::string op, const std::string& p, std::optional<JsonValue> oldV,
                      std::optional<JsonValue> newV) {
        ++out.totalChanges;
        out.equal = false;
        if (!limit || out.changes.size() < *limit)
            out.changes.push_back(JsonDiffEntry{ std::move(op), p, std::move(oldV), std::move(newV) });
        else
            out.truncated = true;
    };

    if (a.kind != b.kind) {
        record("replace", path, a, b);
        return;
    }

    switch (a.kind) {
    case JsonValue::Kind::nullValue:
        return;
    case JsonValue::Kind::boolean:
        if (a.boolVal != b.boolVal)
            record("replace", path, a, b);
        return;
    case JsonValue::Kind::number:
        if (compareJsonNumbers(a, b) != 0)
            record("replace", path, a, b);
        return;
    case JsonValue::Kind::string:
        if (a.strVal != b.strVal)
            record("replace", path, a, b);
        return;
    case JsonValue::Kind::array: {
        std::size_t maxLen = std::max(a.arrVal.size(), b.arrVal.size());
        for (std::size_t i = 0; i < maxLen; ++i) {
            std::string elemPath = appendCanonicalIndex(path, i);
            if (i >= a.arrVal.size())
                record("add", elemPath, std::nullopt, b.arrVal[i]);
            else if (i >= b.arrVal.size())
                record("remove", elemPath, a.arrVal[i], std::nullopt);
            else
                diffRecursive(a.arrVal[i], b.arrVal[i], elemPath, limit, out);
        }
        return;
    }
    case JsonValue::Kind::object: {
        std::map<std::string_view, const JsonValue*> ma, mb;
        for (std::size_t i = 0; i < a.objKeys.size(); ++i)
            ma[a.objKeys[i]] = &a.objVals[i];
        for (std::size_t i = 0; i < b.objKeys.size(); ++i)
            mb[b.objKeys[i]] = &b.objVals[i];

        auto ia = ma.begin();
        auto ib = mb.begin();
        while (ia != ma.end() || ib != mb.end()) {
            if (ib == mb.end() || (ia != ma.end() && ia->first < ib->first)) {
                record("remove", appendCanonicalKey(path, ia->first), *ia->second, std::nullopt);
                ++ia;
            } else if (ia == ma.end() || ib->first < ia->first) {
                record("add", appendCanonicalKey(path, ib->first), std::nullopt, *ib->second);
                ++ib;
            } else {
                diffRecursive(*ia->second, *ib->second, appendCanonicalKey(path, ia->first), limit, out);
                ++ia;
                ++ib;
            }
        }
        return;
    }
    }
}

// --- Input loading helpers ---

std::expected<LoadedCliInput, std::pair<int, std::string>> loadInput(std::optional<std::string_view> fileArg,
                                                                     const JsonIo& io)
{
    return loadCliInput("forge json", fileArg, io);
}

std::string formatParseError(std::string_view source, const JsonParseError& err)
{
    return std::string(source) + ":" + std::to_string(err.line) + ":" + std::to_string(err.column) + ": " +
           err.message + "\n";
}

int emitOrWriteInPlace(std::string formatted, bool inPlace, std::optional<std::string_view> fileArg, Sink out, Sink err)
{
    formatted.push_back('\n');
    if (inPlace) {
        if (!fileArg || *fileArg == "-") {
            say(err, "forge json: --in-place requires a real file path\n");
            return 2;
        }
        auto res = replaceFileContents(*fileArg, formatted);
        if (!res) {
            say(err, "forge json: " + res.error() + "\n");
            return 1;
        }
        return 0;
    }
    say(out, formatted);
    return 0;
}

int cmdShape(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::size_t depth = 4;
    std::size_t maxKeys = 32;
    bool pretty = false;
    std::optional<std::string_view> fileArg;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (a == "--help" || a == "-h") {
            sayHelp(out, jsonUsage());
            return 0;
        } else if (a == "--depth") {
            if (i + 1 >= args.size()) {
                say(err, "forge json: --depth requires a value\n");
                return 2;
            }
            auto v = parseUnsignedInt64(args[++i]);
            if (!v || *v > 128) {
                say(err, "forge json: invalid --depth (expected 0..128): " + std::string(args[i]) + "\n");
                return 2;
            }
            depth = static_cast<std::size_t>(*v);
        } else if (a == "--max-keys") {
            if (i + 1 >= args.size()) {
                say(err, "forge json: --max-keys requires a value\n");
                return 2;
            }
            auto v = parseUnsignedInt64(args[++i]);
            if (!v || *v == 0 || *v > 100000) {
                say(err, "forge json: invalid --max-keys (expected 1..100000): " + std::string(args[i]) + "\n");
                return 2;
            }
            maxKeys = static_cast<std::size_t>(*v);
        } else if (a == "--pretty") {
            pretty = true;
        } else if (a.starts_with("-") && a != "-") {
            say(err, "forge json: unknown option '" + std::string(a) + "' for shape\n");
            return 2;
        } else if (!fileArg) {
            fileArg = a;
        } else {
            say(err, "forge json: unexpected argument '" + std::string(a) + "' for shape\n");
            return 2;
        }
    }

    auto input = loadInput(fileArg, io);
    if (!input) {
        say(err, input.error().second);
        return input.error().first;
    }
    auto parsed = parseJsonDetailed(input->bytes());
    if (!parsed) {
        say(err, formatParseError(input->sourceName, parsed.error()));
        return 1;
    }
    JsonValue sh = jsonShape(*parsed, depth, maxKeys);
    say(out, formatJsonValue(sh, pretty ? 2 : 0, false));
    say(out, "\n");
    return 0;
}

int cmdGet(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    bool raw = false;
    bool pretty = false;
    bool countOnly = false;
    bool firstOnly = false;
    std::optional<std::size_t> limit;
    std::optional<std::string_view> pathArg;
    std::optional<std::string_view> fileArg;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (a == "--help" || a == "-h") {
            sayHelp(out, jsonUsage());
            return 0;
        } else if (a == "--raw") {
            raw = true;
        } else if (a == "--pretty") {
            pretty = true;
        } else if (a == "--count") {
            countOnly = true;
        } else if (a == "--first") {
            firstOnly = true;
        } else if (a == "--limit") {
            if (i + 1 >= args.size()) {
                say(err, "forge json: --limit requires a value\n");
                return 2;
            }
            auto v = parseUnsignedInt64(args[++i]);
            if (!v || *v == 0) {
                say(err, "forge json: invalid --limit (expected positive integer): " + std::string(args[i]) + "\n");
                return 2;
            }
            limit = static_cast<std::size_t>(*v);
        } else if (a.starts_with("-") && a != "-") {
            say(err, "forge json: unknown option '" + std::string(a) + "' for get\n");
            return 2;
        } else if (!pathArg) {
            pathArg = a;
        } else if (!fileArg) {
            fileArg = a;
        } else {
            say(err, "forge json: unexpected argument '" + std::string(a) + "' for get\n");
            return 2;
        }
    }

    if (!pathArg) {
        say(err, "forge json: get requires a <path> argument\n");
        return 2;
    }
    if (countOnly && (firstOnly || raw || limit.has_value())) {
        say(err, "forge json: --count cannot be combined with --first, --raw, or --limit\n");
        return 2;
    }
    if (firstOnly && limit.has_value()) {
        say(err, "forge json: --first cannot be combined with --limit\n");
        return 2;
    }

    auto input = loadInput(fileArg, io);
    if (!input) {
        say(err, input.error().second);
        return input.error().first;
    }
    auto parsed = parseJsonDetailed(input->bytes());
    if (!parsed) {
        say(err, formatParseError(input->sourceName, parsed.error()));
        return 1;
    }

    auto queried = jsonQuery(*parsed, *pathArg);
    if (!queried) {
        say(err, "forge json: " + queried.error() + "\n");
        return 2;
    }

    auto emitSingle = [&](const JsonValue& v) {
        if (raw) {
            if (v.isString()) {
                say(out, v.strVal);
                say(out, "\n");
            } else if (v.isArray()) {
                for (const JsonValue& elem : v.arrVal) {
                    if (elem.isString())
                        say(out, elem.strVal);
                    else
                        say(out, formatJsonValue(elem, 0, false));
                    say(out, "\n");
                }
            } else {
                say(out, formatJsonValue(v, 0, false));
                say(out, "\n");
            }
        } else {
            say(out, formatJsonValue(v, pretty ? 2 : 0, false));
            say(out, "\n");
        }
    };

    if (countOnly) {
        say(out, std::to_string(queried->values.size()));
        say(out, "\n");
        return 0;
    }

    if (!queried->isMulti) {
        emitSingle(*queried->values[0]);
        return 0;
    }

    if (firstOnly) {
        if (queried->values.empty()) {
            say(err, "forge json: no matches for path '" + std::string(*pathArg) + "'\n");
            return 2;
        }
        emitSingle(*queried->values[0]);
        return 0;
    }

    std::size_t total = queried->values.size();
    std::size_t shown = limit ? std::min(total, *limit) : total;
    bool truncated = shown < total;

    if (raw) {
        for (std::size_t i = 0; i < shown; ++i) {
            const JsonValue& v = *queried->values[i];
            if (v.isString())
                say(out, v.strVal);
            else
                say(out, formatJsonValue(v, 0, false));
            say(out, "\n");
        }
        if (truncated) {
            say(err, "forge json: truncated to " + std::to_string(shown) + " of " + std::to_string(total) +
                         " matches\n");
        }
        return 0;
    }

    if (limit) {
        JsonValue env;
        env.kind = JsonValue::Kind::object;
        env.setKey("totalMatches", makeIntJson(total));
        JsonValue truncVal;
        truncVal.kind = JsonValue::Kind::boolean;
        truncVal.boolVal = truncated;
        env.setKey("truncated", std::move(truncVal));
        JsonValue arr;
        arr.kind = JsonValue::Kind::array;
        arr.arrVal.reserve(shown);
        for (std::size_t i = 0; i < shown; ++i)
            arr.arrVal.push_back(*queried->values[i]);
        env.setKey("matches", std::move(arr));
        say(out, formatJsonValue(env, pretty ? 2 : 0, false));
        say(out, "\n");
        return 0;
    }

    JsonValue arr;
    arr.kind = JsonValue::Kind::array;
    arr.arrVal.reserve(total);
    for (const JsonValue* ptr : queried->values)
        arr.arrVal.push_back(*ptr);
    say(out, formatJsonValue(arr, pretty ? 2 : 0, false));
    say(out, "\n");
    return 0;
}

int cmdFormat(bool isPretty, std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    int indent = isPretty ? 2 : 0;
    bool sortKeys = false;
    bool inPlace = false;
    std::optional<std::string_view> fileArg;
    std::string_view name = isPretty ? "pretty" : "compact";

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (a == "--help" || a == "-h") {
            sayHelp(out, jsonUsage());
            return 0;
        } else if (a == "--indent" && isPretty) {
            if (i + 1 >= args.size()) {
                say(err, "forge json: --indent requires a value\n");
                return 2;
            }
            auto v = parseUnsignedInt64(args[++i]);
            if (!v || *v < 1 || *v > 8) {
                say(err, "forge json: invalid --indent (expected 1..8): " + std::string(args[i]) + "\n");
                return 2;
            }
            indent = static_cast<int>(*v);
        } else if (a == "--sort-keys") {
            sortKeys = true;
        } else if (a == "--in-place") {
            inPlace = true;
        } else if (a.starts_with("-") && a != "-") {
            say(err, "forge json: unknown option '" + std::string(a) + "' for " + std::string(name) + "\n");
            return 2;
        } else if (!fileArg) {
            fileArg = a;
        } else {
            say(err, "forge json: unexpected argument '" + std::string(a) + "' for " + std::string(name) + "\n");
            return 2;
        }
    }

    if (inPlace && (!fileArg || *fileArg == "-")) {
        say(err, "forge json: --in-place requires a real file path\n");
        return 2;
    }

    auto input = loadInput(fileArg, io);
    if (!input) {
        say(err, input.error().second);
        return input.error().first;
    }
    auto parsed = parseJsonDetailed(input->bytes());
    if (!parsed) {
        say(err, formatParseError(input->sourceName, parsed.error()));
        return 1;
    }
    return emitOrWriteInPlace(formatJsonValue(*parsed, indent, sortKeys), inPlace, fileArg, out, err);
}

int cmdCheck(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::vector<std::string_view> files;
    for (std::string_view a : args) {
        if (a == "--help" || a == "-h") {
            sayHelp(out, jsonUsage());
            return 0;
        } else if (a.starts_with("-") && a != "-") {
            say(err, "forge json: unknown option '" + std::string(a) + "' for check\n");
            return 2;
        } else {
            files.push_back(a);
        }
    }

    bool readFromDefaultStdin = files.empty();
    if (readFromDefaultStdin && io.stdinIsTty && io.stdinIsTty()) {
        say(err, "forge json: no input file and stdin is a terminal; pass file path(s) or pipe JSON on stdin\n");
        return 2;
    }

    struct CheckEntry {
        std::string path;
        bool valid = false;
        std::optional<std::size_t> line;
        std::optional<std::size_t> column;
        std::string error;
    };

    std::vector<CheckEntry> results;
    std::size_t validCount = 0;
    std::size_t invalidCount = 0;
    bool stdinConsumed = false;

    auto checkOne = [&](std::optional<std::string_view> arg) {
        CheckEntry entry;
        if (!arg || *arg == "-") {
            entry.path = "<stdin>";
            if (stdinConsumed) {
                entry.error = "stdin can only be checked once";
                say(err, "forge json: <stdin>: " + entry.error + "\n");
                ++invalidCount;
                results.push_back(std::move(entry));
                return;
            }
            stdinConsumed = true;
        } else {
            entry.path = std::string(*arg);
        }

        auto input = loadInput(arg, io);
        if (!input) {
            entry.error = input.error().second;
            while (!entry.error.empty() && (entry.error.back() == '\n' || entry.error.back() == '\r'))
                entry.error.pop_back();
            say(err, input.error().second);
            ++invalidCount;
            results.push_back(std::move(entry));
            return;
        }

        auto parsed = parseJsonDetailed(input->bytes());
        if (parsed) {
            entry.valid = true;
            ++validCount;
        } else {
            entry.valid = false;
            entry.line = parsed.error().line;
            entry.column = parsed.error().column;
            entry.error = parsed.error().message;
            say(err, formatParseError(entry.path, parsed.error()));
            ++invalidCount;
        }
        results.push_back(std::move(entry));
    };

    if (readFromDefaultStdin) {
        checkOne(std::nullopt);
    } else {
        for (std::string_view f : files)
            checkOne(f);
    }

    JsonWriter json;
    json.beginObject();
    json.key("checked").integer(results.size());
    json.key("valid").integer(validCount);
    json.key("invalid").integer(invalidCount);
    json.key("files").beginArray();
    for (const CheckEntry& e : results) {
        json.beginObject();
        json.key("path").string(e.path);
        json.key("valid").boolean(e.valid);
        if (!e.valid) {
            if (e.line)
                json.key("line").integer(*e.line);
            if (e.column)
                json.key("column").integer(*e.column);
            json.key("error").string(e.error);
        }
        json.endObject();
    }
    json.endArray();
    json.endObject();
    say(out, json.text());
    say(out, "\n");
    return invalidCount == 0 ? 0 : 1;
}

int cmdDiff(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::optional<std::size_t> limit;
    bool pretty = false;
    std::vector<std::string_view> files;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (a == "--help" || a == "-h") {
            sayHelp(out, jsonUsage());
            return 0;
        } else if (a == "--limit") {
            if (i + 1 >= args.size()) {
                say(err, "forge json: --limit requires a value\n");
                return 2;
            }
            auto v = parseUnsignedInt64(args[++i]);
            if (!v || *v == 0) {
                say(err, "forge json: invalid --limit (expected positive integer): " + std::string(args[i]) + "\n");
                return 2;
            }
            limit = static_cast<std::size_t>(*v);
        } else if (a == "--pretty") {
            pretty = true;
        } else if (a.starts_with("-") && a != "-") {
            say(err, "forge json: unknown option '" + std::string(a) + "' for diff\n");
            return 2;
        } else {
            files.push_back(a);
        }
    }

    if (files.size() != 2) {
        say(err, "forge json: diff requires exactly two files (<fileA> <fileB>)\n");
        return 2;
    }
    if (files[0] == "-" && files[1] == "-") {
        say(err, "forge json: diff cannot read both inputs from stdin ('-')\n");
        return 2;
    }

    auto inA = loadInput(files[0], io);
    if (!inA) {
        say(err, inA.error().second);
        return 2;
    }
    auto inB = loadInput(files[1], io);
    if (!inB) {
        say(err, inB.error().second);
        return 2;
    }

    auto docA = parseJsonDetailed(inA->bytes());
    if (!docA) {
        say(err, formatParseError(inA->sourceName, docA.error()));
        return 2;
    }
    auto docB = parseJsonDetailed(inB->bytes());
    if (!docB) {
        say(err, formatParseError(inB->sourceName, docB.error()));
        return 2;
    }

    JsonDiffResult diff = jsonDiff(*docA, *docB, limit);

    JsonValue root;
    root.kind = JsonValue::Kind::object;
    JsonValue eqVal;
    eqVal.kind = JsonValue::Kind::boolean;
    eqVal.boolVal = diff.equal;
    root.setKey("equal", std::move(eqVal));
    root.setKey("totalChanges", makeIntJson(diff.totalChanges));
    JsonValue trVal;
    trVal.kind = JsonValue::Kind::boolean;
    trVal.boolVal = diff.truncated;
    root.setKey("truncated", std::move(trVal));

    JsonValue changesArr;
    changesArr.kind = JsonValue::Kind::array;
    changesArr.arrVal.reserve(diff.changes.size());
    for (JsonDiffEntry& e : diff.changes) {
        JsonValue item;
        item.kind = JsonValue::Kind::object;
        item.setKey("op", makeStringJson(std::move(e.op)));
        item.setKey("path", makeStringJson(std::move(e.path)));
        if (e.oldVal)
            item.setKey("old", std::move(*e.oldVal));
        if (e.newVal)
            item.setKey("new", std::move(*e.newVal));
        changesArr.arrVal.push_back(std::move(item));
    }
    root.setKey("changes", std::move(changesArr));

    say(out, formatJsonValue(root, pretty ? 2 : 0, false));
    say(out, "\n");
    return diff.equal ? 0 : 1;
}

int cmdSet(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    bool raw = false;
    bool pretty = false;
    bool inPlace = false;
    std::optional<std::string_view> pathArg;
    std::optional<std::string_view> valueArg;
    std::optional<std::string_view> fileArg;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (a == "--help" || a == "-h") {
            sayHelp(out, jsonUsage());
            return 0;
        } else if (a == "--raw") {
            raw = true;
        } else if (a == "--pretty") {
            pretty = true;
        } else if (a == "--in-place") {
            inPlace = true;
        } else if (a.starts_with("--")) {
            say(err, "forge json: unknown option '" + std::string(a) + "' for set\n");
            return 2;
        } else if (!pathArg) {
            pathArg = a;
        } else if (!valueArg) {
            valueArg = a;
        } else if (!fileArg) {
            fileArg = a;
        } else {
            say(err, "forge json: unexpected argument '" + std::string(a) + "' for set\n");
            return 2;
        }
    }

    if (!pathArg || !valueArg) {
        say(err, "forge json: set requires <path> and <value>\n");
        return 2;
    }
    if (inPlace && (!fileArg || *fileArg == "-")) {
        say(err, "forge json: --in-place requires a real file path\n");
        return 2;
    }

    JsonValue newVal;
    if (raw) {
        newVal.kind = JsonValue::Kind::string;
        newVal.strVal = std::string(*valueArg);
    } else {
        auto parsedVal = parseJsonDetailed(*valueArg);
        if (!parsedVal) {
            say(err, "forge json: invalid JSON <value> (pass --raw for a string): " + parsedVal.error().message + "\n");
            return 2;
        }
        newVal = std::move(*parsedVal);
    }

    auto input = loadInput(fileArg, io);
    if (!input) {
        say(err, input.error().second);
        return input.error().first;
    }
    auto doc = parseJsonDetailed(input->bytes());
    if (!doc) {
        say(err, formatParseError(input->sourceName, doc.error()));
        return 1;
    }

    auto res = jsonSet(*doc, *pathArg, std::move(newVal));
    if (!res) {
        say(err, "forge json: " + res.error() + "\n");
        return 2;
    }
    return emitOrWriteInPlace(formatJsonValue(*doc, pretty ? 2 : 0, false), inPlace, fileArg, out, err);
}

int cmdDel(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    bool pretty = false;
    bool inPlace = false;
    std::optional<std::string_view> pathArg;
    std::optional<std::string_view> fileArg;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (a == "--help" || a == "-h") {
            sayHelp(out, jsonUsage());
            return 0;
        } else if (a == "--pretty") {
            pretty = true;
        } else if (a == "--in-place") {
            inPlace = true;
        } else if (a.starts_with("-") && a != "-") {
            say(err, "forge json: unknown option '" + std::string(a) + "' for del\n");
            return 2;
        } else if (!pathArg) {
            pathArg = a;
        } else if (!fileArg) {
            fileArg = a;
        } else {
            say(err, "forge json: unexpected argument '" + std::string(a) + "' for del\n");
            return 2;
        }
    }

    if (!pathArg) {
        say(err, "forge json: del requires a <path> argument\n");
        return 2;
    }
    if (inPlace && (!fileArg || *fileArg == "-")) {
        say(err, "forge json: --in-place requires a real file path\n");
        return 2;
    }

    auto input = loadInput(fileArg, io);
    if (!input) {
        say(err, input.error().second);
        return input.error().first;
    }
    auto doc = parseJsonDetailed(input->bytes());
    if (!doc) {
        say(err, formatParseError(input->sourceName, doc.error()));
        return 1;
    }

    auto res = jsonDel(*doc, *pathArg);
    if (!res) {
        say(err, "forge json: " + res.error() + "\n");
        return 2;
    }
    return emitOrWriteInPlace(formatJsonValue(*doc, pretty ? 2 : 0, false), inPlace, fileArg, out, err);
}

} // namespace

std::expected<std::string, std::string> readRealStdin()
{
    std::string out;
    char buf[65536];
    while (std::size_t n = std::fread(buf, 1, sizeof(buf), stdin))
        out.append(buf, n);
    if (std::ferror(stdin))
        return std::unexpected("cannot read stdin: " + std::error_code(errno, std::generic_category()).message());
    return out;
}

bool realStdinIsTty()
{
#ifdef _WIN32
    // _isatty is also true for NUL, which is an empty input, not a person to wait for; only a console has a console mode.
    DWORD mode = 0;
    return _isatty(_fileno(stdin)) != 0 && GetConsoleMode(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdin))), &mode) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
}

std::string formatJsonValue(const JsonValue& value, int indent, bool sortKeys)
{
    std::string out;
    formatInto(value, indent, sortKeys, 0, out);
    return out;
}

JsonValue jsonShape(const JsonValue& value, std::size_t maxDepth, std::size_t maxKeys)
{
    ShapeNode root;
    mergeIntoShape(root, value, 0, maxDepth, maxKeys, true);
    return materializeShape(root);
}

JsonDiffResult jsonDiff(const JsonValue& a, const JsonValue& b, std::optional<std::size_t> limit)
{
    JsonDiffResult out;
    diffRecursive(a, b, ".", limit, out);
    return out;
}

struct JsonPath::Impl {
    std::vector<PathSegment> segs;
};

std::expected<JsonPath, std::string> compileJsonPath(std::string_view expr)
{
    auto segs = parseJsonPath(expr);
    if (!segs)
        return std::unexpected(segs.error());
    for (const PathSegment& s : *segs)
        if (s.isMulti() || s.kind == PathSegment::Kind::Append)
            return std::unexpected("path must name one value (no [], .*, slices, filters or [-]): " + std::string(expr));
    JsonPath path;
    path.impl_ = std::make_shared<const JsonPath::Impl>(JsonPath::Impl{ std::move(*segs) });
    return path;
}

const JsonValue* JsonPath::find(const JsonValue& root) const
{
    return walkConcretePath(root, impl_->segs, nullptr);
}

std::expected<JsonQueryResult, std::string> jsonQuery(const JsonValue& root, std::string_view pathExpr)
{
    auto segs = parseJsonPath(pathExpr);
    if (!segs)
        return std::unexpected(segs.error());

    bool hasMulti = false;
    for (const PathSegment& s : *segs) {
        if (s.kind == PathSegment::Kind::Append)
            return std::unexpected("'[-]' append index is only valid in 'set'");
        if (s.isMulti())
            hasMulti = true;
    }

    JsonQueryResult res;
    res.isMulti = hasMulti;
    if (!hasMulti) {
        std::string why;
        const JsonValue* cur = walkConcretePath(root, *segs, &why);
        if (!cur)
            return std::unexpected(why);
        res.values.push_back(cur);
        return res;
    }

    std::vector<const JsonValue*> cur = { &root };
    for (const PathSegment& s : *segs) {
        std::vector<const JsonValue*> next;
        for (const JsonValue* node : cur) {
            switch (s.kind) {
            case PathSegment::Kind::Field:
                if (const JsonValue* child = lastValueForKey(*node, s.key))
                    next.push_back(child);
                break;
            case PathSegment::Kind::Index:
                if (node->isArray()) {
                    if (auto idx = resolveIndex(s.index, node->arrVal.size()))
                        next.push_back(&node->arrVal[*idx]);
                }
                break;
            case PathSegment::Kind::WildcardArray:
                if (node->isArray()) {
                    for (const JsonValue& elem : node->arrVal)
                        next.push_back(&elem);
                }
                break;
            case PathSegment::Kind::WildcardObject:
                if (node->isObject()) {
                    std::vector<std::string_view> order;
                    std::unordered_map<std::string_view, const JsonValue*> lastVals;
                    for (std::size_t i = 0; i < node->objKeys.size(); ++i) {
                        auto [it, ins] = lastVals.emplace(node->objKeys[i], &node->objVals[i]);
                        if (ins)
                            order.push_back(node->objKeys[i]);
                        else
                            it->second = &node->objVals[i];
                    }
                    for (std::string_view k : order)
                        next.push_back(lastVals[k]);
                }
                break;
            case PathSegment::Kind::Slice:
                if (node->isArray()) {
                    std::int64_t n = static_cast<std::int64_t>(node->arrVal.size());
                    std::int64_t st = s.sliceStart.value_or(0);
                    std::int64_t en = s.sliceEnd.value_or(n);
                    if (st < 0) st += n;
                    if (en < 0) en += n;
                    st = std::clamp<std::int64_t>(st, 0, n);
                    en = std::clamp<std::int64_t>(en, 0, n);
                    for (std::int64_t i = st; i < en; ++i)
                        next.push_back(&node->arrVal[static_cast<std::size_t>(i)]);
                }
                break;
            case PathSegment::Kind::Filter:
                if (node->isArray()) {
                    for (const JsonValue& elem : node->arrVal) {
                        if (elem.isObject() && matchesFilter(elem, s))
                            next.push_back(&elem);
                    }
                }
                break;
            case PathSegment::Kind::Append:
                break;
            }
        }
        cur = std::move(next);
    }
    res.values = std::move(cur);
    return res;
}

std::expected<void, std::string> jsonSet(JsonValue& root, std::string_view pathExpr, JsonValue newValue)
{
    auto segs = parseJsonPath(pathExpr);
    if (!segs)
        return std::unexpected(segs.error());

    for (std::size_t i = 0; i < segs->size(); ++i) {
        const PathSegment& s = (*segs)[i];
        if (s.isMulti())
            return std::unexpected("set requires a concrete path (wildcards, slices, and filters are not allowed)");
        if (s.kind == PathSegment::Kind::Append && i + 1 != segs->size())
            return std::unexpected("'[-]' append index is only allowed as the final path segment");
    }

    if (segs->empty()) {
        root = std::move(newValue);
        return {};
    }

    JsonValue* cur = &root;
    for (std::size_t i = 0; i + 1 < segs->size(); ++i) {
        const PathSegment& s = (*segs)[i];
        if (s.kind == PathSegment::Kind::Field) {
            if (!cur->isObject())
                return std::unexpected("cannot traverse field '" + s.key + "' on non-object");
            cur = lastValueForKeyMut(*cur, s.key);
            if (!cur)
                return std::unexpected("parent key not found: " + s.key);
        } else if (s.kind == PathSegment::Kind::Index) {
            if (!cur->isArray())
                return std::unexpected("cannot index non-array with [" + std::to_string(s.index) + "]");
            auto idx = resolveIndex(s.index, cur->arrVal.size());
            if (!idx)
                return std::unexpected("array index out of range: [" + std::to_string(s.index) + "]");
            cur = &cur->arrVal[*idx];
        }
    }

    const PathSegment& leaf = segs->back();
    if (leaf.kind == PathSegment::Kind::Field) {
        if (!cur->isObject())
            return std::unexpected("cannot set field '" + leaf.key + "' on non-object");
        // Deduplicate any prior duplicate keys and update in place, or append if absent.
        std::optional<std::size_t> lastMatch;
        for (std::size_t i = 0; i < cur->objKeys.size(); ++i)
            if (cur->objKeys[i] == leaf.key)
                lastMatch = i;
        if (!lastMatch) {
            cur->objKeys.push_back(leaf.key);
            cur->objVals.push_back(std::move(newValue));
        } else {
            cur->objVals[*lastMatch] = std::move(newValue);
            for (std::size_t i = *lastMatch; i > 0; --i) {
                if (cur->objKeys[i - 1] == leaf.key) {
                    cur->objKeys.erase(cur->objKeys.begin() + static_cast<std::ptrdiff_t>(i - 1));
                    cur->objVals.erase(cur->objVals.begin() + static_cast<std::ptrdiff_t>(i - 1));
                }
            }
        }
        return {};
    }
    if (leaf.kind == PathSegment::Kind::Index) {
        if (!cur->isArray())
            return std::unexpected("cannot set array index on non-array");
        auto idx = resolveIndex(leaf.index, cur->arrVal.size());
        if (!idx)
            return std::unexpected("array index out of range: [" + std::to_string(leaf.index) + "]");
        cur->arrVal[*idx] = std::move(newValue);
        return {};
    }
    if (leaf.kind == PathSegment::Kind::Append) {
        if (!cur->isArray())
            return std::unexpected("cannot append with '[-]' to non-array");
        cur->arrVal.push_back(std::move(newValue));
        return {};
    }
    return std::unexpected("unsupported path segment in set");
}

std::expected<void, std::string> jsonDel(JsonValue& root, std::string_view pathExpr)
{
    auto segs = parseJsonPath(pathExpr);
    if (!segs)
        return std::unexpected(segs.error());

    if (segs->empty())
        return std::unexpected("cannot delete document root '.'");

    for (const PathSegment& s : *segs) {
        if (s.isMulti())
            return std::unexpected("del requires a concrete path (wildcards, slices, and filters are not allowed)");
        if (s.kind == PathSegment::Kind::Append)
            return std::unexpected("'[-]' append index is not valid in del");
    }

    JsonValue* cur = &root;
    for (std::size_t i = 0; i + 1 < segs->size(); ++i) {
        const PathSegment& s = (*segs)[i];
        if (s.kind == PathSegment::Kind::Field) {
            if (!cur->isObject())
                return std::unexpected("cannot traverse field '" + s.key + "' on non-object");
            cur = lastValueForKeyMut(*cur, s.key);
            if (!cur)
                return std::unexpected("parent key not found: " + s.key);
        } else if (s.kind == PathSegment::Kind::Index) {
            if (!cur->isArray())
                return std::unexpected("cannot index non-array with [" + std::to_string(s.index) + "]");
            auto idx = resolveIndex(s.index, cur->arrVal.size());
            if (!idx)
                return std::unexpected("array index out of range: [" + std::to_string(s.index) + "]");
            cur = &cur->arrVal[*idx];
        }
    }

    const PathSegment& leaf = segs->back();
    if (leaf.kind == PathSegment::Kind::Field) {
        if (!cur->isObject())
            return std::unexpected("cannot delete field '" + leaf.key + "' on non-object");
        bool found = false;
        for (std::size_t i = cur->objKeys.size(); i > 0; --i) {
            if (cur->objKeys[i - 1] == leaf.key) {
                cur->objKeys.erase(cur->objKeys.begin() + static_cast<std::ptrdiff_t>(i - 1));
                cur->objVals.erase(cur->objVals.begin() + static_cast<std::ptrdiff_t>(i - 1));
                found = true;
            }
        }
        if (!found)
            return std::unexpected("key not found: " + leaf.key);
        return {};
    }
    if (leaf.kind == PathSegment::Kind::Index) {
        if (!cur->isArray())
            return std::unexpected("cannot delete array index on non-array");
        auto idx = resolveIndex(leaf.index, cur->arrVal.size());
        if (!idx)
            return std::unexpected("array index out of range: [" + std::to_string(leaf.index) + "]");
        cur->arrVal.erase(cur->arrVal.begin() + static_cast<std::ptrdiff_t>(*idx));
        return {};
    }
    return std::unexpected("unsupported path segment in del");
}

int runJsonWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    if (args.empty()) {
        say(err, "forge json: missing subcommand (expected shape, get, pretty, compact, check, diff, set, or del)\n");
        return 2;
    }
    std::string_view sub = args[0];
    if (sub == "--help" || sub == "-h" || sub == "help") {
        sayHelp(out, jsonUsage());
        return 0;
    }
    auto rest = args.subspan(1);
    if (sub == "shape")
        return cmdShape(rest, out, err, io);
    if (sub == "get")
        return cmdGet(rest, out, err, io);
    if (sub == "pretty")
        return cmdFormat(true, rest, out, err, io);
    if (sub == "compact")
        return cmdFormat(false, rest, out, err, io);
    if (sub == "check")
        return cmdCheck(rest, out, err, io);
    if (sub == "diff")
        return cmdDiff(rest, out, err, io);
    if (sub == "set")
        return cmdSet(rest, out, err, io);
    if (sub == "del")
        return cmdDel(rest, out, err, io);
    say(err, "forge json: unknown subcommand '" + std::string(sub) + "'\n");
    return 2;
}

int jsonCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    JsonIo io{ readRealStdin, realStdinIsTty };
    return runJsonWithIo(args, out, err, io);
}
