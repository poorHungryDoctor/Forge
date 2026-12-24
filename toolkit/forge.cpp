// forge: deterministic developer tools that an AI can call; they never call an AI.
// This file: the command line, running child processes, and finding the tools forge runs.
#include "forge.h"
#include "version.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <dxgi1_4.h>

#include <cwctype>
#include <delayimp.h>
#include <fcntl.h>
#include <io.h>
#else
#include <spawn.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <optional>
#include <queue>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#ifndef _WIN32
extern char** environ; // POSIX (not declared by any header) so posix_spawnp can pass it through
#endif

// --- RFC 8259 JSON parser: fills a JsonDocument; parseJsonDetailed copies that into a JsonValue ---

namespace {
// The offset of the first byte at or after from that ends a plain run of JSON string bytes: '"',
// '\\' or a control byte below 0x20, the bytes a parser must interpret and a writer must escape;
// text.size() when there is none. Sixteen bytes per step with SSE2 (baseline on x86-64): parsing
// strings byte by byte was 48% of forge retro's time, and escaping them 51% of forge json compact's.
// AVX2 (32 bytes) and AVX-512BW (64 bytes) versions behind a runtime switch gave no gain on an Ice
// Lake i5-1035G4 (interleaved medians vs this: retro all history +3.7% and +5.5%, json compact
// +2.0% and 0.0%, json check +0.9% and +4.0%; every 95% interval reached zero or above), so there
// is no dispatch. The likely cause, unmeasured: plain runs in these strings are short.
std::size_t jsonPlainRunEnd(std::string_view text, std::size_t from)
{
    std::size_t i = from;
#if defined(__SSE2__)
    const __m128i quote = _mm_set1_epi8('"');
    const __m128i backslash = _mm_set1_epi8('\\');
    const __m128i control = _mm_set1_epi8(0x1F);
    for (; i + 16 <= text.size(); i += 16) {
        __m128i bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(text.data() + i));
        __m128i stop = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(bytes, quote), _mm_cmpeq_epi8(bytes, backslash)),
                                    _mm_cmpeq_epi8(_mm_min_epu8(bytes, control), bytes)); // unsigned byte <= 0x1F
        if (int mask = _mm_movemask_epi8(stop))
            return i + static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(mask)));
    }
#endif
    for (; i < text.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '"' || c == '\\' || c < 0x20)
            return i;
    }
    return i;
}
} // namespace

// One parse over src. nodes: the document's node array to fill, or null when only decoding one
// string (JsonDocument::decode). Values are appended in document order with their subtree end and
// member/item count, so reading a document allocates nothing per value.
struct JsonParser {
    using Node = JsonDocument::Node;
    using Kind = JsonValue::Kind;

    std::string_view src;
    std::size_t pos = 0;
    std::vector<Node>* nodes = nullptr;

    std::size_t errOffset = 0;
    std::string errMsg;

    bool fail(std::size_t at, std::string msg)
    {
        if (errMsg.empty()) {
            errOffset = at;
            errMsg = std::move(msg);
        }
        return false;
    }

    static void computeLineCol(std::string_view text, std::size_t offset, std::size_t& line, std::size_t& column)
    {
        line = 1;
        column = 1;
        std::size_t limit = std::min(offset, text.size());
        for (std::size_t i = 0; i < limit; ++i) {
            if (text[i] == '\n') {
                ++line;
                column = 1;
            } else if (text[i] != '\r') {
                ++column;
            }
        }
    }

    void skipWs()
    {
        while (pos < src.size()) {
            char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                ++pos;
            else
                break;
        }
    }

    bool parseHex4(std::uint32_t& out)
    {
        if (pos + 4 > src.size())
            return fail(pos, "incomplete \\uXXXX unicode escape");
        out = 0;
        for (int i = 0; i < 4; ++i) {
            std::size_t digitPos = pos;
            char c = src[pos++];
            out <<= 4;
            if (c >= '0' && c <= '9')
                out |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                out |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                out |= static_cast<std::uint32_t>(c - 'A' + 10);
            else
                return fail(digitPos, "invalid hex digit in \\uXXXX escape");
        }
        return true;
    }

    // Parses the string at pos. out: receives the decoded value, or null to validate only;
    // escaped: set when the string holds an escape sequence.
    bool parseString(std::string* out, bool& escaped)
    {
        if (pos >= src.size() || src[pos] != '"')
            return fail(pos, "expected '\"' to start string");
        std::size_t openPos = pos;
        ++pos;
        if (out)
            out->clear();
        escaped = false;
        while (pos < src.size()) {
            if (std::size_t end = jsonPlainRunEnd(src, pos); end != pos) {
                if (out)
                    out->append(src.data() + pos, end - pos);
                pos = end;
                continue;
            }
            // jsonPlainRunEnd stopped here, so c is '"', '\\' or a control byte.
            std::size_t charPos = pos;
            char c = src[pos++];
            if (c == '"')
                return true;
            if (c != '\\')
                return fail(charPos, "unescaped control character in string");
            escaped = true;
            if (pos >= src.size())
                return fail(pos, "unterminated escape sequence in string");
            std::size_t escPos = pos;
            char esc = src[pos++];
            char plain = 0;
            switch (esc) {
            case '"':  plain = '"'; break;
            case '\\': plain = '\\'; break;
            case '/':  plain = '/'; break;
            case 'b':  plain = '\b'; break;
            case 'f':  plain = '\f'; break;
            case 'n':  plain = '\n'; break;
            case 'r':  plain = '\r'; break;
            case 't':  plain = '\t'; break;
            case 'u':  {
                std::uint32_t cp = 0;
                if (!parseHex4(cp))
                    return false;
                if (cp >= 0xD800 && cp <= 0xDBFF && pos + 2 <= src.size() && src[pos] == '\\' && src[pos + 1] == 'u') {
                    pos += 2;
                    std::uint32_t low = 0;
                    if (!parseHex4(low))
                        return false;
                    if (low >= 0xDC00 && low <= 0xDFFF)
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                }
                if (out)
                    appendUtf8(*out, cp);
                continue;
            }
            default:
                return fail(escPos, std::string("invalid escape sequence '\\") + esc + "'");
            }
            if (out)
                out->push_back(plain);
        }
        return fail(openPos, "unterminated string");
    }

    // Appends a node of kind; its index, or nullopt past the 32-bit node indices.
    std::optional<std::uint32_t> push(Kind kind)
    {
        if (nodes->size() >= JsonDocument::notDecoded) {
            fail(pos, "document has more than 2^32 - 1 values");
            return std::nullopt;
        }
        nodes->emplace_back().kind = kind;
        return static_cast<std::uint32_t>(nodes->size() - 1);
    }

    // Appends the string at pos as a node: its raw bytes between the quotes, decoded on read.
    bool parseStringNode()
    {
        auto index = push(Kind::string);
        if (!index)
            return false;
        std::size_t start = pos + 1;
        bool escaped = false;
        if (!parseString(nullptr, escaped))
            return false;
        Node& node = (*nodes)[*index];
        node.text = src.substr(start, pos - 1 - start);
        node.escaped = escaped;
        node.end = *index + 1;
        return true;
    }

    bool parseValue(int depth = 0)
    {
        if (depth > 128)
            return fail(pos, "maximum nesting depth (128) exceeded");
        skipWs();
        if (pos >= src.size())
            return fail(pos, "unexpected end of input");
        char c = src[pos];
        if (c == '"')
            return parseStringNode();
        if (c == '{' || c == '[') {
            const bool object = c == '{';
            const char close = object ? '}' : ']';
            auto index = push(object ? Kind::object : Kind::array);
            if (!index)
                return false;
            ++pos;
            std::uint32_t count = 0;
            auto finish = [&] {
                ++pos;
                (*nodes)[*index].count = count;
                (*nodes)[*index].end = static_cast<std::uint32_t>(nodes->size());
                return true;
            };
            skipWs();
            if (pos < src.size() && src[pos] == close)
                return finish();
            while (pos < src.size()) {
                if (object) {
                    skipWs();
                    if (!parseStringNode())
                        return false;
                    skipWs();
                    if (pos >= src.size() || src[pos] != ':')
                        return fail(pos, "expected ':' after object key");
                    ++pos;
                }
                if (!parseValue(depth + 1))
                    return false;
                ++count;
                skipWs();
                if (pos < src.size() && src[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < src.size() && src[pos] == close)
                    return finish();
                return fail(pos, object ? "expected ',' or '}' in object" : "expected ',' or ']' in array");
            }
            return fail(pos, object ? "unterminated object" : "unterminated array");
        }
        auto literal = [&](std::string_view word, Kind kind, bool value) {
            if (src.substr(pos, word.size()) != word)
                return fail(pos, "invalid literal (expected '" + std::string(word) + "')");
            auto index = push(kind);
            if (!index)
                return false;
            pos += word.size();
            (*nodes)[*index].boolVal = value;
            (*nodes)[*index].end = *index + 1;
            return true;
        };
        if (c == 't')
            return literal("true", Kind::boolean, true);
        if (c == 'f')
            return literal("false", Kind::boolean, false);
        if (c == 'n')
            return literal("null", Kind::nullValue, false);
        if (c == '-' || (c >= '0' && c <= '9')) {
            std::size_t start = pos;
            if (src[pos] == '-')
                ++pos;
            auto isDigit = [&] { return pos < src.size() && src[pos] >= '0' && src[pos] <= '9'; };
            if (!isDigit())
                return fail(pos, "expected digit in number");
            if (src[pos] == '0') {
                ++pos;
                if (isDigit())
                    return fail(pos, "leading zero in number");
            } else {
                while (isDigit())
                    ++pos;
            }
            bool isFloat = false;
            if (pos < src.size() && src[pos] == '.') {
                isFloat = true;
                ++pos;
                if (!isDigit())
                    return fail(pos, "expected digit after decimal point");
                while (isDigit())
                    ++pos;
            }
            if (pos < src.size() && (src[pos] == 'e' || src[pos] == 'E')) {
                isFloat = true;
                ++pos;
                if (pos < src.size() && (src[pos] == '+' || src[pos] == '-'))
                    ++pos;
                if (!isDigit())
                    return fail(pos, "expected digit in exponent");
                while (isDigit())
                    ++pos;
            }
            const char* first = src.data() + start;
            const char* last = src.data() + pos;
            double num = 0.0;
            auto [end, error] = std::from_chars(first, last, num, std::chars_format::general);
            if (error != std::errc() || end != last || !std::isfinite(num))
                return fail(start, "number out of finite double range");
            auto index = push(Kind::number);
            if (!index)
                return false;
            Node& node = (*nodes)[*index];
            node.text = src.substr(start, pos - start);
            node.num = num;
            node.end = *index + 1;
            if (!isFloat) {
                auto [p, ec] = std::from_chars(first, last, node.intVal);
                node.hasInt = ec == std::errc() && p == last;
            } else if (num >= -0x1p63 && num < 0x1p63) {
                // INT64_MAX rounds up to 2^63 as a double, so the upper bound is exclusive.
                node.intVal = static_cast<std::int64_t>(num);
                node.hasInt = true;
            }
            return true;
        }
        return fail(pos, std::string("unexpected character '") + c + "'");
    }
};

std::expected<JsonRef, JsonParseError> JsonDocument::parse(std::string_view text)
{
    nodes_.clear();
    decodedUsed_ = 0;
    JsonParser p;
    p.src = text;
    p.nodes = &nodes_;
    auto error = [&](std::size_t offset, std::string message) {
        JsonParseError err;
        err.offset = offset;
        JsonParser::computeLineCol(text, offset, err.line, err.column);
        err.message = std::move(message);
        return std::unexpected(std::move(err));
    };
    if (!p.parseValue())
        return error(p.errOffset, p.errMsg.empty() ? "invalid JSON" : std::move(p.errMsg));
    p.skipWs();
    if (p.pos != text.size())
        return error(p.pos, "unexpected trailing content");
    return JsonRef(this, 0);
}

void JsonDocument::decodeInto(const Node& node, std::string& out)
{
    // The quotes around node.text are still in the parsed text, which parse validated.
    JsonParser p;
    p.src = std::string_view(node.text.data() - 1, node.text.size() + 2);
    bool escaped = false;
    p.parseString(&out, escaped);
}

std::string_view JsonDocument::decode(const Node& node) const
{
    if (node.decoded == notDecoded) {
        if (decodedUsed_ == decoded_.size())
            decoded_.emplace_back();
        decodeInto(node, decoded_[decodedUsed_]);
        node.decoded = static_cast<std::uint32_t>(decodedUsed_++);
    }
    return decoded_[node.decoded];
}

bool JsonRef::is(JsonValue::Kind kind) const
{
    return doc_ && doc_->nodes_[index_].kind == kind;
}

JsonRef JsonRef::get(std::string_view key) const
{
    for (auto [name, value] : members())
        if (name == key)
            return value;
    return {};
}

JsonRef JsonRef::at(std::size_t i) const
{
    for (JsonRef item : items())
        if (i-- == 0)
            return item;
    return {};
}

std::string_view JsonRef::str() const
{
    if (!isString())
        return {};
    const auto& node = doc_->nodes_[index_];
    return node.escaped ? doc_->decode(node) : node.text;
}

std::int64_t JsonRef::intOr(std::int64_t fallback) const
{
    if (isNumber()) {
        const auto& node = doc_->nodes_[index_];
        return node.hasInt ? node.intVal : fallback;
    }
    if (isString()) {
        std::int64_t v = fallback;
        std::string_view s = str();
        std::from_chars(s.data(), s.data() + s.size(), v);
        return v;
    }
    return fallback;
}

double JsonRef::doubleOr(double fallback) const
{
    return isNumber() ? doc_->nodes_[index_].num : fallback;
}

bool JsonRef::boolOr(bool fallback) const
{
    return isBool() ? doc_->nodes_[index_].boolVal : fallback;
}

std::size_t JsonRef::size() const
{
    return isObject() || isArray() ? doc_->nodes_[index_].count : 0;
}

JsonRef::Items JsonRef::items() const
{
    Items range;
    if (isArray()) {
        range.doc_ = doc_;
        range.first_ = index_ + 1;
        range.last_ = doc_->nodes_[index_].end;
    }
    return range;
}

JsonRef::Items::Iterator& JsonRef::Items::Iterator::operator++()
{
    index = doc->nodes_[index].end;
    return *this;
}

JsonRef::Members JsonRef::members() const
{
    Members range;
    if (isObject()) {
        range.doc_ = doc_;
        range.first_ = index_ + 1;
        range.last_ = doc_->nodes_[index_].end;
    }
    return range;
}

JsonRef::Members::Member JsonRef::Members::Iterator::operator*() const
{
    return { JsonRef(doc, index).str(), JsonRef(doc, index + 1) };
}

JsonRef::Members::Iterator& JsonRef::Members::Iterator::operator++()
{
    index = doc->nodes_[index + 1].end;
    return *this;
}

JsonValue JsonRef::toValue() const
{
    JsonValue v;
    if (!doc_)
        return v;
    const auto& node = doc_->nodes_[index_];
    v.kind = node.kind;
    switch (node.kind) {
    case JsonValue::Kind::nullValue:
        break;
    case JsonValue::Kind::boolean:
        v.boolVal = node.boolVal;
        break;
    case JsonValue::Kind::number:
        v.numVal = node.num;
        v.numRaw = node.text;
        if (node.hasInt)
            v.intVal = node.intVal;
        break;
    case JsonValue::Kind::string:
        if (node.escaped)
            JsonDocument::decodeInto(node, v.strVal); // straight into the copy, not via decoded_
        else
            v.strVal = node.text;
        break;
    case JsonValue::Kind::array:
        v.arrVal.reserve(node.count);
        for (JsonRef item : items())
            v.arrVal.push_back(item.toValue());
        break;
    case JsonValue::Kind::object:
        v.objKeys.reserve(node.count);
        v.objVals.reserve(node.count);
        for (auto [key, value] : members()) {
            v.objKeys.emplace_back(key);
            v.objVals.push_back(value.toValue());
        }
        break;
    }
    return v;
}

std::expected<JsonValue, JsonParseError> parseJsonDetailed(std::string_view text)
{
    JsonDocument doc;
    auto root = doc.parse(text);
    if (!root)
        return std::unexpected(std::move(root.error()));
    return root->toValue();
}

std::optional<JsonValue> parseJson(std::string_view text)
{
    auto res = parseJsonDetailed(text);
    if (!res)
        return std::nullopt;
    return std::move(*res);
}

void JsonWriter::beginValue()
{
    if (open_.empty()) {
        if (done_)
            throw std::logic_error("JsonWriter: the document already has its value");
        return;
    }
    Frame& frame = open_.back();
    if (frame.isObject) {
        if (!frame.keyPending)
            throw std::logic_error("JsonWriter: a value in an object needs a key first");
        frame.keyPending = false;
    } else {
        if (frame.hasItems)
            text_ += ',';
        frame.hasItems = true;
    }
}

void JsonWriter::endValue()
{
    if (open_.empty())
        done_ = true;
}

void JsonWriter::begin(bool isObject)
{
    beginValue();
    open_.push_back(Frame{ isObject, false, false });
    text_ += isObject ? '{' : '[';
}

void JsonWriter::end(bool isObject)
{
    if (open_.empty() || open_.back().isObject != isObject)
        throw std::logic_error("JsonWriter: the end does not match what is open");
    if (open_.back().keyPending)
        throw std::logic_error("JsonWriter: a key is followed by its value");
    open_.pop_back();
    text_ += isObject ? '}' : ']';
    endValue();
}

void appendJsonString(std::string& out, std::string_view text)
{
    constexpr char hex[] = "0123456789abcdef";
    out += '"';
    std::size_t i = 0;
    while (true) {
        std::size_t end = jsonPlainRunEnd(text, i);
        out.append(text.data() + i, end - i);
        if (end == text.size())
            break;
        unsigned char c = static_cast<unsigned char>(text[end]);
        i = end + 1;
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default: // the other control bytes below 0x20
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    out += '"';
}

void JsonWriter::appendString(std::string_view text)
{
    appendJsonString(text_, text);
}

JsonWriter& JsonWriter::beginObject()
{
    begin(true);
    return *this;
}

JsonWriter& JsonWriter::endObject()
{
    end(true);
    return *this;
}

JsonWriter& JsonWriter::beginArray()
{
    begin(false);
    return *this;
}

JsonWriter& JsonWriter::endArray()
{
    end(false);
    return *this;
}

JsonWriter& JsonWriter::key(std::string_view name)
{
    if (open_.empty() || !open_.back().isObject)
        throw std::logic_error("JsonWriter: a key belongs in an object");
    Frame& frame = open_.back();
    if (frame.keyPending)
        throw std::logic_error("JsonWriter: a key is followed by its value");
    if (frame.hasItems)
        text_ += ',';
    frame.hasItems = true;
    frame.keyPending = true;
    appendString(name);
    text_ += ':';
    return *this;
}

JsonWriter& JsonWriter::string(std::string_view text)
{
    beginValue();
    appendString(text);
    endValue();
    return *this;
}

JsonWriter& JsonWriter::boolean(bool value)
{
    beginValue();
    text_ += value ? "true" : "false";
    endValue();
    return *this;
}

JsonWriter& JsonWriter::number(double value)
{
    if (!std::isfinite(value))
        throw std::logic_error("JsonWriter: a number must be finite");
    char digits[64];
    auto [end, error] = std::to_chars(digits, digits + sizeof(digits), value);
    if (error != std::errc())
        throw std::logic_error("JsonWriter: number conversion failed");
    return numberText(std::string_view(digits, end));
}

JsonWriter& JsonWriter::null()
{
    beginValue();
    text_ += "null";
    endValue();
    return *this;
}

JsonWriter& JsonWriter::numberText(std::string_view digits)
{
    beginValue();
    text_ += digits;
    endValue();
    return *this;
}

JsonWriter& JsonWriter::number(double value, int decimals)
{
    if (!std::isfinite(value))
        throw std::logic_error("JsonWriter: a number must be finite");
    int precision = decimals < 0 ? 6 : decimals;
    char buffer[512];
    auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed, precision);
    if (result.ec == std::errc())
        return numberText(std::string_view(buffer, result.ptr));
    if (result.ec != std::errc::value_too_large)
        throw std::logic_error("JsonWriter: number conversion failed");
    // Sign, decimal point, and up to max_exponent10 + 1 digits before the point.
    std::string digits(static_cast<std::size_t>(precision) + std::numeric_limits<double>::max_exponent10 + 4, '\0');
    result = std::to_chars(digits.data(), digits.data() + digits.size(), value, std::chars_format::fixed, precision);
    if (result.ec != std::errc())
        throw std::logic_error("JsonWriter: number conversion failed");
    return numberText(std::string_view(digits.data(), result.ptr));
}

const std::string& JsonWriter::text() const
{
    if (!open_.empty() || !done_)
        throw std::logic_error("JsonWriter: the document is not finished");
    return text_;
}

namespace
{
#ifdef _WIN32
std::wstring environmentVariable(const wchar_t* name);
#else
std::string environmentVariable(const char* name);
#endif
// The top help: an index of every command by subject, each row one line within 80 columns (a
// wrapped row breaks the two columns). A command's forms, outputs, exit codes and needs are in its
// own --help.
constexpr std::string_view usage =
    "usage: forge <command> [arguments]\n"
    "       forge <command> --help\n"
    "       forge help | --help | -h\n"
    "       forge help options\n"
    "       forge --version\n"
    "\n"
    "source:\n"
    "  format      format changed C/C++ lines, named files, or every tracked file\n"
    "  spell       check comment spelling on changed lines, named files, or all\n"
    "  claims      explain conditional claims in comments or plain text\n"
    "  similar     find code that resembles given lines, or every repeated region\n"
    "  keys        check annotated string arguments against a JSON Schema\n"
    "  tokens      print the tokens of a C/C++ file as forge reads them\n"
    "\n"
    "C/C++ analysis:\n"
    "  tidy        clang-tidy checks: performance, bugprone, analyzer\n"
    "  opt         LLVM optimization remarks: missed inlines and vectorization\n"
    "  layout      struct/class padding, safer field orders, and hazards\n"
    "  odr         cross-TU ODR and ABI layout drift\n"
    "  traits      moves that copy or are not noexcept; indeterminate fields\n"
    "  headers     unused direct #includes and heavy header blast radius\n"
    "  traps       noexcept-throw, slicing, dangling views, boundary narrowing\n"
    "  bounds      bound roundoff in scalar LLVM IR\n"
    "  cache       simulated cache misses, reuse and false sharing of a run\n"
    "  buildtime   compile time and template/header costs via -ftime-trace\n"
    "\n"
    "binaries:\n"
    "  inspect     PE/ELF needed libraries, exports and imports as JSON\n"
    "  bloat       PE+PDB/ELF64 size, template bloat, duplicate statics, diffs\n"
    "\n"
    "search and files:\n"
    "  grep        recursive text search: regex or fixed, .gitignore aware\n"
    "  seek        indexed fuzzy filename search (Windows)\n"
    "  du          disk usage: largest directories, files, extensions (Windows)\n"
    "  file        identify files by their bytes: binaries, archives, images, text\n"
    "  lines       print line ranges, --head, --tail, or --count\n"
    "\n"
    "data:\n"
    "  json        query, shape, format, validate, diff, and atomically edit JSON\n"
    "  table       query and aggregate JSONL/CSV/TSV: --where, --group-by, --top\n"
    "  sort        sort, unique and count lines: numeric, human, version, keys\n"
    "  clean       audit and clean AI training data: UTF-8, PII, dedup\n"
    "  pack        split JSONL by group and pack records into token windows\n"
    "  eval        compare paired JSONL evaluation runs with bootstrap CI and gate\n"
    "\n"
    "system:\n"
    "  ps          list, filter, manage, wait on, or watch processes (Windows)\n"
    "  locks       find processes locking files or build directories\n"
    "  hardware    CPU, RAM, storage, GPU, displays, network, power as JSON (Windows)\n"
    "  cpu         sample a child's stacks, or capture with WPR/xperf\n"
#ifdef _WIN32
    "  memory      profile an owned process (Windows)\n"
#endif
    "  watch       monitor long runs: process/GPU/Slurm, log metrics, alerts\n"
    "\n"
    "workflow:\n"
    "  plan        task DAGs: validate, waves, critical path, schedule, run\n"
    "  deps        source dependency graph, cycles, lock groups\n"
    "  impact      change blast radius and affected tests/targets\n"
    "  run         compile and run a cached C/C++23 script (.py via uv)\n"
    "  bench       benchmark two interleaved commands with a regression gate\n"
    "  shrink      minimize a failing text, JSONL, or binary input\n"
    "  shake       rerun a command across perturbed worktrees for nondeterminism\n"
    "  retro       retrospective and AI workflow cost from git and sessions\n"
    "  nudge       agent hook: point a pending tool call at forge commands\n"
    "\n"
    "Run `forge <command> --help` for its forms, options, output and exit codes.\n"
    "Run `forge help options` for the option names commands share and retired names.\n"
    "Help uses color on terminals only; NO_COLOR=1 or TERM=dumb disables it.\n"
    "AI: the Claude Code plugin in harness/ carries the forge-tools skill.\n"
    "More: https://github.com/poorHungryDoctor/Forge (docs: toolkit/README.md).\n";

// The help of `forge format`: its forms, the style it applies, what it needs, outputs, exit codes.
std::string formatUsage()
{
    std::string version(clangFormatVersion);
#ifdef _WIN32
    std::string needs = "It needs git, and clang-format " + version + " in\n%LOCALAPPDATA%\\toolchains\\llvm-" + version +
                        "\\bin, on PATH,\nin C:\\Program Files\\LLVM\\bin or under Visual Studio.\n";
#else
    std::string needs = "It needs git, and clang-format " + version + " in\n$XDG_CACHE_HOME/toolchains/llvm-" + version +
                        "/bin (or ~/.cache/...), or on PATH.\n";
#endif
    return "usage: forge format [--check]\n"
           "       forge format --all [--check]\n"
           "       forge format <path>... [--check]\n"
           "       forge format --changed [<path>...] [--check]\n"
           "\n"
           "With no arguments, format the lines that differ from HEAD, and untracked C/C++\n"
           "files whole.\n"
           "\n"
           "options:\n"
           "  --all        format every tracked C/C++ file in the repository\n"
           "  <path>...    format the named files whole\n"
           "  --changed    the default; with paths, format only their lines that differ\n"
           "               from HEAD (untracked files whole)\n"
           "  --check      list the files that would change without writing them; exit 1\n"
           "               if any\n"
           "\n"
           "clang-format " +
           version + " with the .clang-format at the top of the file's repository,\n"
                     "or forge's built-in style without one, then comment paragraphs reflowed to the\n"
                     "style's column limit, until a pass changes nothing (at most 3), on\n"
                     ".c .h .cc .cpp .hpp .cu files. ReflowComments: false (Never) in the style\n"
                     "turns the comment reflow off. Paragraphs that are not prose (aligned\n"
                     "columns, indented blocks, lists, code, URLs) are left as written.\n" +
           needs +
           "stdout: each file whose bytes changed.\n"
           "stderr: progress, errors and a summary.\n"
           "Exit 0 on success, 1 on any error; an error names the file and leaves it\n"
           "untouched.\n";
}

// The help of `forge spell`: its forms, the word lists, what it needs, outputs, exit codes.
constexpr std::string_view spellUsage =
    "usage: forge spell\n"
    "       forge spell --all\n"
    "       forge spell <path>...\n"
    "       forge spell --changed [<path>...]\n"
    "\n"
    "With no arguments, check comment spelling on the lines that differ from HEAD,\n"
    "and in untracked C/C++ files whole.\n"
    "\n"
    "options:\n"
    "  --all        check every tracked C/C++ file in the repository\n"
    "  <path>...    check the named files whole\n"
    "  --changed    the default; with paths, check only their lines that differ\n"
    "               from HEAD\n"
    "\n"
    "The words in comments are checked against SCOWL's English list (US, GB, CA and\n"
    "AU spellings), forge's own words and the code's identifiers, with English\n"
    "rules for possessives and for the inflections of words the list lacks.\n"
    "It needs git for the bare form and --all.\n"
    "stdout: <path>:<line>:<column>: <word> for each unknown word.\n"
    "stderr: errors and a summary.\n"
    "Exit 0 when every word is known, 1 on any unknown word or error.\n";
} // namespace

void say(Sink sink, std::string_view text)
{
    sink.write(sink.context, text);
}

void flushSink(Sink sink)
{
    if (sink.flush)
        sink.flush(sink.context);
}

bool terminalHelpColor(FILE* stream)
{
#ifdef _WIN32
    if (!environmentVariable(L"NO_COLOR").empty() || environmentVariable(L"TERM") == L"dumb")
        return false;
    HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stream)));
    DWORD mode = 0;
    if (GetConsoleMode(handle, &mode))
        return SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
    // Git Bash's mintty uses a named pipe for a native program's terminal.
    if (GetFileType(handle) != FILE_TYPE_PIPE)
        return false;
    alignas(FILE_NAME_INFO) char storage[4096]{};
    if (!GetFileInformationByHandleEx(handle, FileNameInfo, storage, sizeof(storage)))
        return false;
    auto* info = reinterpret_cast<FILE_NAME_INFO*>(storage);
    std::wstring_view name(info->FileName, info->FileNameLength / sizeof(wchar_t));
    return (name.find(L"msys-") != name.npos || name.find(L"cygwin-") != name.npos) &&
           name.find(L"-pty") != name.npos;
#else
    if (!environmentVariable("NO_COLOR").empty() || environmentVariable("TERM") == "dumb")
        return false;
    return isatty(fileno(stream)) != 0;
#endif
}

namespace {

struct RetiredOption {
    std::string_view command;
    std::string_view name;
    std::string_view message; // "<name> is now <message>" for an option, else "<name> is retired: <message>"
};

// Every option name forge has retired, by the command that had it. The one copy: retiredOption
// refuses from it and `forge help options` lists it.
constexpr RetiredOption retiredOptions[] = {
    { "grep", "--threads", "--jobs" },
    { "grep", "--limit", "--top" },
    { "seek", "--threads", "--jobs" },
    { "seek", "--limit", "--top" },
    { "du", "--threads", "--jobs" },
    { "deps", "--threads", "--jobs" },
    { "impact", "--threads", "--jobs" },
    { "impact", "--limit", "--top" },
    { "plan schedule", "--workers", "--jobs" },
    { "plan diff", "--workers", "--jobs" },
    { "plan whatif", "--workers", "--jobs" },
    { "plan critical", "--limit", "--top" },
    { "similar", "--limit", "--top" },
    { "json get", "--limit", "--top" },
    { "json diff", "--limit", "--top" },
    { "eval", "--limit", "--top" },
    { "buildtime", "--save", "--out" },
    { "ps", "--sample", "--sample-ms" },
    { "ps top", "--interval", "--interval-ms" },
    { "ps kill", "--timeout", "--timeout-ms" },
    { "ps wait", "--timeout", "--timeout-ms" },
    { "locks", "--timeout", "--timeout-ms" },
    { "watch", "--interval", "--interval-ms" },
    { "watch", "--stall-timeout", "--stall-timeout-ms, which takes milliseconds" },
    { "clean", "--report", "--json" },
    { "ps kill", "--yes", "--apply" },
    { "ps kill", "--dry-run", "previewing is now the default; --apply makes the change" },
    { "ps suspend", "--yes", "--apply" },
    { "ps suspend", "--dry-run", "previewing is now the default; --apply makes the change" },
    { "ps resume", "--yes", "--apply" },
    { "ps resume", "--dry-run", "previewing is now the default; --apply makes the change" },
    { "ps priority", "--yes", "--apply" },
    { "ps priority", "--dry-run", "previewing is now the default; --apply makes the change" },
    { "locks", "--yes", "--apply" },
    { "locks", "--dry-run", "previewing is now the default; --apply makes the change" },
    { "clean", "--dry-run", "previewing is now the default; --apply makes the change" },
    { "plan run", "--dry-run", "previewing is now the default; --apply makes the change" },
};

// What a retired name's refusal says after "forge <command>: ".
std::string retiredNotice(const RetiredOption& retired)
{
    return std::string(retired.name) + (retired.message.starts_with("--") ? " is now " : " is retired: ") +
           std::string(retired.message);
}

// The text of `forge help options`: the names every command shares, then each retired name with its
// replacement and, on the next line, the commands that had it, in the table's order.
std::string optionsHelp()
{
    std::string text = "usage: forge help options\n"
                       "\n"
                       "An option for one of these ideas has this name in every command:\n"
                       "  -j N, --jobs N   worker count\n"
                       "  --top N          the most results or rows to list\n"
                       "  --<name>-ms N    a duration in milliseconds\n"
                       "  --apply          make the change; without it the command only previews\n"
                       "\n"
                       "Retired names. Each exits 2 with one line that names its replacement:\n";
    std::vector<std::pair<std::string, std::string>> groups; // notice, the commands it applies to
    for (const RetiredOption& retired : retiredOptions) {
        std::string notice = retiredNotice(retired);
        auto known = std::find_if(groups.begin(), groups.end(), [&](const auto& group) { return group.first == notice; });
        if (known == groups.end())
            groups.emplace_back(std::move(notice), std::string(retired.command));
        else
            known->second += ", " + std::string(retired.command);
    }
    for (const auto& [notice, commands] : groups)
        text += "  " + notice + "\n      " + commands + "\n";
    return text;
}

} // namespace

std::optional<std::string> retiredOption(std::string_view command, std::string_view arg)
{
    std::string_view name = arg.substr(0, arg.find('='));
    for (const RetiredOption& retired : retiredOptions)
        if (retired.command == command && retired.name == name)
            return retiredNotice(retired);
    return std::nullopt;
}

std::optional<std::expected<std::size_t, std::string>> parseJobsOption(std::span<const std::string_view> args,
                                                                       std::size_t& index)
{
    std::string_view arg = args[index];
    std::string_view name = arg.substr(0, arg.find('='));
    if (name != "-j" && name != "--jobs")
        return std::nullopt;
    std::optional<std::string_view> raw;
    if (name == "--jobs" && name.size() < arg.size())
        raw = arg.substr(name.size() + 1);
    else if (arg == name && index + 1 < args.size())
        raw = args[++index];
    std::optional<std::uint64_t> jobs = raw ? parseUnsignedInt64(*raw) : std::nullopt;
    if (!jobs || *jobs == 0 || *jobs > std::numeric_limits<std::size_t>::max())
        return std::unexpected(std::string(name) + " requires a positive integer");
    return static_cast<std::size_t>(*jobs);
}

void sayHelp(Sink sink, std::string_view text)
{
    if (!sink.colorHelp) {
        say(sink, text);
        return;
    }
    std::vector<std::string_view> lines = splitLines(text);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        std::string_view line = lines[i];
        std::size_t begin = line.find_first_not_of(' ');
        std::size_t end = line.npos;
        if (begin == 0 && line.starts_with("--")) {
            end = line.find("  ");
        } else if (begin == 0) {
            // A heading is "label: " or a "label:" that ends the line; the colon of a drive or a
            // URL is not one.
            end = line.find(": ");
            if (end == line.npos && line.ends_with(':'))
                end = line.size() - 1;
            // A label is a few words; a comma or a full stop before the colon means prose.
            if (end != line.npos && line.substr(0, end).find_first_of(".,") != line.npos)
                end = line.npos;
        } else if (begin != line.npos && begin < 4) {
            end = line.find("  ", begin);
        }
        // The platform tag that closes a row is dimmed, so rows that are not portable stand apart.
        constexpr std::string_view tag = "(Windows)";
        std::string_view rest = line;
        if (begin != line.npos && end != line.npos && end > begin) {
            say(sink, line.substr(0, begin));
            say(sink, begin == 0 ? "\x1b[1;36m" : "\x1b[1;32m");
            say(sink, line.substr(begin, end - begin));
            say(sink, "\x1b[0m");
            rest = line.substr(end);
        }
        if (rest.ends_with(tag)) {
            say(sink, rest.substr(0, rest.size() - tag.size()));
            say(sink, "\x1b[2m");
            say(sink, tag);
            say(sink, "\x1b[0m");
        } else {
            say(sink, rest);
        }
        if (i + 1 < lines.size() || text.ends_with('\n'))
            say(sink, "\n");
    }
}

std::string_view trim(std::string_view text)
{
    constexpr std::string_view blanks = " \t\r\n";
    std::size_t begin = text.find_first_not_of(blanks);
    if (begin == std::string_view::npos)
        return std::string_view();
    std::size_t end = text.find_last_not_of(blanks);
    return text.substr(begin, end - begin + 1);
}

std::vector<std::string_view> splitLines(std::string_view text)
{
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t newline = text.find('\n', start);
        if (newline == std::string_view::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, newline - start));
        start = newline + 1;
    }
    return lines;
}

std::string slashes(std::string path)
{
    for (char& c : path)
        if (c == '\\')
            c = '/';
    return path;
}

// Whether path's extension is one of the six `forge format` handles (design "Command line").
bool hasFormatExtension(std::string_view path)
{
    constexpr std::string_view extensions[] = {".c", ".h", ".cc", ".cpp", ".hpp", ".cu"};
    for (std::string_view extension : extensions)
        if (path.ends_with(extension))
            return true;
    return false;
}

namespace
{
std::expected<std::vector<FormatTarget>, std::string> listChangedTargetsForPaths(std::string_view command,
                                                                                 std::span<const std::string> paths);

// The files a command's arguments select (design "Command line"), or the exit code to return now:
// with no arguments (or --changed alone), the files that differ from HEAD plus every untracked
// C/C++ file (0 when there are none); with --all, every tracked C/C++ file whole; with paths, the
// named files whole (or diff-scoped to HEAD when --changed is also given); with --help or -h among
// them, the help and 0. command: "format" or "spell", for messages. rest: the arguments after the
// command.
std::expected<std::vector<FormatTarget>, int> selectTargets(std::string_view command, std::span<const std::string_view> rest,
                                                            Sink out, Sink err, bool* check = nullptr)
{
    std::string name = "forge " + std::string(command) + ": ";
    bool all = false;
    bool changed = false;
    std::vector<std::string> paths;
    for (std::string_view arg : rest)
    {
        if (arg == "--help" || arg == "-h")
        {
            sayHelp(out, command == "format" ? formatUsage() : std::string(spellUsage));
            return std::unexpected(0);
        }
        if (arg == "--all")
            all = true;
        else if (arg == "--changed")
            changed = true;
        else if (arg == "--check" && check)
            *check = true;
        else
            paths.push_back(std::string(arg));
    }
    if (all && !paths.empty())
    {
        say(err, name + "give --all or file paths, not both\n");
        return std::unexpected(1);
    }
    if (all && changed) {
        say(err, name + "give --all or --changed, not both\n");
        return std::unexpected(1);
    }

    std::vector<FormatTarget> targets;
    if (all)
    {
        auto tracked = listTrackedFiles(".");
        if (!tracked)
        {
            say(err, name + tracked.error() + "\n");
            return std::unexpected(1);
        }
        targets = std::move(*tracked);
    }
    else if (!paths.empty())
    {
        for (const std::string& path : paths)
        {
            if (!hasFormatExtension(path))
            {
                say(err, name + "not a C or C++ file: " + path + "\n");
                return std::unexpected(1);
            }
        }
        if (changed) {
            auto scoped = listChangedTargetsForPaths(command, paths);
            if (!scoped) {
                say(err, name + scoped.error() + "\n");
                return std::unexpected(1);
            }
            targets = std::move(*scoped);
        } else {
            // A path takes the style of its own repository, looked up once per directory; spell has
            // no use for a style, so it skips the lookup and its git call.
            std::vector<std::pair<std::string, std::string>> styles; // directory, style
            for (const std::string& path : paths) {
                FormatTarget target{ path, std::string() };
                if (command == "format") {
                    std::size_t slash = path.find_last_of("/\\");
                    std::string directory = slash == std::string::npos ? std::string(".") : path.substr(0, slash);
                    auto known = std::find_if(styles.begin(), styles.end(),
                                              [&](const auto& entry) { return entry.first == directory; });
                    if (known == styles.end()) {
                        auto style = styleForDirectory(directory);
                        if (!style) {
                            say(err, name + style.error() + "\n");
                            return std::unexpected(1);
                        }
                        styles.emplace_back(directory, std::move(*style));
                        known = styles.end() - 1;
                    }
                    target.style = known->second;
                }
                targets.push_back(std::move(target));
            }
        }
    }
    else
    {
        auto changedTargets = listChangedFiles(".");
        if (!changedTargets) {
            say(err, name + changedTargets.error() + "\n");
            return std::unexpected(1);
        }
        if (changedTargets->empty()) {
            say(err, name + "no C/C++ file differs from HEAD\n");
            return std::unexpected(0);
        }
        targets = std::move(*changedTargets);
    }
    return targets;
}

// Implements `forge format` (design "Command line"). rest: the arguments after "format".
int runFormat(std::span<const std::string_view> rest, Sink out, Sink err)
{
    bool check = false;
    auto targets = selectTargets("format", rest, out, err, &check);
    if (!targets)
        return targets.error();

    auto candidates = findToolCandidates("clang-format");
    auto clangFormat = selectTool("clang-format", candidates);
    if (!clangFormat)
    {
        say(err, "forge format: " + clangFormat.error() + "\n");
        return 1;
    }

    unsigned hardware = std::thread::hardware_concurrency();
    int workers = std::max(1, std::min(static_cast<int>(hardware == 0 ? 1u : hardware), static_cast<int>(targets->size())));
    say(err, "forge format: " + std::to_string(targets->size()) + " files, " + std::to_string(workers) + " workers\n");

    return formatFiles(*clangFormat, *targets, workers, out, err, check);
}

// Implements `forge spell` (toolkit/README.md "forge spell"), on the same files format would take.
// rest: the arguments after "spell".
int runSpell(std::span<const std::string_view> rest, Sink out, Sink err)
{
    auto targets = selectTargets("spell", rest, out, err);
    if (!targets)
        return targets.error();
    return spellFiles(*targets, out, err);
}

} // namespace

bool processEndsAfterRun = false;

int run(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (args.empty())
    {
        sayHelp(err, usage);
        return 1;
    }
    if (args[0] == "help" && args.size() > 1) {
        if (args.size() != 2 || args[1] != "options") {
            say(err, "forge help: the only topic is `options`; a command's help is `forge <command> --help`\n");
            return 1;
        }
        sayHelp(out, optionsHelp());
        return 0;
    }
    if (args[0] == "--help" || args[0] == "-h" || args[0] == "help")
    {
        sayHelp(out, usage);
        return 0;
    }
    if (args[0] == "--version")
    {
        if (args.size() != 1)
        {
            say(err, "forge --version: no arguments expected\n");
            return 1;
        }
        say(out, "forge ");
        say(out, forgeVersion);
        say(out, "\n");
        return 0;
    }
    if (args[0] == "format")
        return runFormat(args.subspan(1), out, err);
    if (args[0] == "spell")
        return runSpell(args.subspan(1), out, err);
    if (args[0] == "claims")
        return claimsCommand(args.subspan(1), out, err);
    if (args[0] == "inspect")
        return inspectCommand(args.subspan(1), out, err);
    if (args[0] == "memory")
        return memoryCommand(args.subspan(1), out, err);
    if (args[0] == "cpu")
        return cpuCommand(args.subspan(1), out, err);
    if (args[0] == "retro")
        return retroCommand(args.subspan(1), out, err);
    if (args[0] == "nudge")
        return nudgeCommand(args.subspan(1), out, err);
    if (args[0] == "seek")
        return seekCommand(args.subspan(1), out, err);
    if (args[0] == "ps")
        return psCommand(args.subspan(1), out, err);
    if (args[0] == "locks")
        return locksCommand(args.subspan(1), out, err);
    if (args[0] == "json")
        return jsonCommand(args.subspan(1), out, err);
    if (args[0] == "plan")
        return planCommand(args.subspan(1), out, err);
    if (args[0] == "deps")
        return depsCommand(args.subspan(1), out, err);
    if (args[0] == "impact")
        return impactCommand(args.subspan(1), out, err);
    if (args[0] == "du")
        return duCommand(args.subspan(1), out, err);
    if (args[0] == "table")
        return tableCommand(args.subspan(1), out, err);
    if (args[0] == "sort")
        return sortCommand(args.subspan(1), out, err);
    if (args[0] == "clean")
        return cleanCommand(args.subspan(1), out, err);
    if (args[0] == "pack")
        return packCommand(args.subspan(1), out, err);
    if (args[0] == "eval")
        return evalCommand(args.subspan(1), out, err);
    if (args[0] == "shrink")
        return shrinkCommand(args.subspan(1), out, err);
    if (args[0] == "shake")
        return shakeCommand(args.subspan(1), out, err);
    if (args[0] == "watch")
        return watchCommand(args.subspan(1), out, err);
    if (args[0] == "bench")
        return benchCommand(args.subspan(1), out, err);
    if (args[0] == "grep")
        return grepCommand(args.subspan(1), out, err);
    if (args[0] == "keys")
        return keysCommand(args.subspan(1), out, err);
    if (args[0] == "similar")
        return similarCommand(args.subspan(1), out, err);
    if (args[0] == "tokens")
        return tokensCommand(args.subspan(1), out, err);
    if (args[0] == "tidy")
        return tidyCommand(args.subspan(1), out, err);
    if (args[0] == "opt")
        return optCommand(args.subspan(1), out, err);
    if (args[0] == "layout")
        return layoutCommand(args.subspan(1), out, err);
    if (args[0] == "bloat")
        return bloatCommand(args.subspan(1), out, err);
    if (args[0] == "buildtime")
        return buildtimeCommand(args.subspan(1), out, err);
    if (args[0] == "traits")
        return traitsCommand(args.subspan(1), out, err);
    if (args[0] == "odr")
        return odrCommand(args.subspan(1), out, err);
    if (args[0] == "run")
        return runCommand(args.subspan(1), out, err);
    if (args[0] == "lines")
        return linesCommand(args.subspan(1), out, err);
    if (args[0] == "file")
        return fileCommand(args.subspan(1), out, err);
    if (args[0] == "headers")
        return headersCommand(args.subspan(1), out, err);
    if (args[0] == "traps")
        return trapsCommand(args.subspan(1), out, err);
    if (args[0] == "bounds")
        return boundsCommand(args.subspan(1), out, err);
    if (args[0] == "cache")
        return cacheCommand(args.subspan(1), out, err);
    if (args[0] == "hardware")
        return hardwareCommand(args.subspan(1), out, err);
    say(err, "forge: unknown command '");
    say(err, args[0]);
    say(err, "'\n");
    sayHelp(err, usage);
    return 1;
}

#ifdef _WIN32
std::string delayLoadFailureMessage(bool loadFailed, const char* dll, const char* function, unsigned long ordinal,
                                    unsigned long error)
{
    std::string name = function ? std::string(function) : "#" + std::to_string(ordinal);
    if (loadFailed)
        return "forge: cannot load " + std::string(dll) + " for " + name + ": Windows error " + std::to_string(error) + "\n";
    return "forge: " + std::string(dll) + " has no " + name + ": Windows error " + std::to_string(error) + "\n";
}

// build.sh delay-loads every DLL but kernel32 and ntdll, so each loads at its first call rather than
// at startup (README "Build"). A DLL that then fails to load, or lacks the function called, would
// otherwise end the process with an unhandled exception (0xC06D007E or 0xC06D007F) and no message.
// This prints delayLoadFailureMessage and exits 1. notification: dliFailLoadLib or dliFailGetProc;
// info: the DLL, the import and the error.
static FARPROC WINAPI delayLoadFailed(unsigned notification, PDelayLoadInfo info)
{
    std::string message = delayLoadFailureMessage(notification == dliFailLoadLib, info->szDll,
                                                  info->dlp.fImportByName ? info->dlp.szProcName : nullptr,
                                                  info->dlp.dwOrdinal, info->dwLastError);
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), message.data(), static_cast<DWORD>(message.size()), &written, nullptr);
    ExitProcess(1);
}
extern "C" const PfnDliHook __pfnDliFailureHook2 = delayLoadFailed;

static std::optional<std::string> convertUtf16(std::wstring_view text, DWORD flags)
{
    if (text.empty())
        return std::string();
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return std::nullopt;
    }
    int size = WideCharToMultiByte(CP_UTF8, flags, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size == 0)
        return std::nullopt;
    std::string result(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, flags, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr) == 0)
        return std::nullopt;
    return result;
}

std::string utf16ToUtf8(std::wstring_view text)
{
    return convertUtf16(text, 0).value_or(std::string());
}

std::optional<std::string> utf16ToUtf8Strict(std::wstring_view text)
{
    return convertUtf16(text, WC_ERR_INVALID_CHARS);
}

std::string formatGuidLower(const GUID& guid)
{
    char text[37];
    std::snprintf(text, sizeof(text), "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  guid.Data1, guid.Data2, guid.Data3, guid.Data4[0], guid.Data4[1], guid.Data4[2],
                  guid.Data4[3], guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);
    return text;
}

// Exposed via forge.h (like utf16ToUtf8) rather than kept file-local: the tests' own Windows-only
// path fixtures need it too, and one conversion function should serve both.
std::wstring utf8ToUtf16(std::string_view text)
{
    if (text.empty())
        return std::wstring();
    int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

void closeNativeHandle(void* handle) noexcept
{
    CloseHandle(handle);
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002 // Windows 10 1803; older SDKs lack the name
#endif

Handle createFineTimer()
{
    Handle timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
    if (!timer)
        timer.reset(CreateWaitableTimerW(nullptr, FALSE, nullptr));
    return timer;
}

std::string luidText(std::uint32_t high, std::uint32_t low)
{
    char text[17];
    std::snprintf(text, sizeof(text), "%08x%08x", static_cast<unsigned int>(high), static_cast<unsigned int>(low));
    return text;
}

DxgiAdapters readDxgi()
{
    DxgiAdapters result;
    HMODULE library = LoadLibraryW(L"dxgi.dll");
    if (!library)
        result.status = "dxgi.dll unavailable";
    else {
        using Factory = HRESULT(WINAPI*)(REFIID, void**);
        auto create = reinterpret_cast<Factory>(GetProcAddress(library, "CreateDXGIFactory1"));
        IDXGIFactory1* factory = nullptr;
        if (!create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
            result.status = "DXGI factory unavailable";
        else {
            for (UINT index = 0;; ++index) {
                IDXGIAdapter1* adapter = nullptr;
                HRESULT hr = factory->EnumAdapters1(index, &adapter);
                if (hr == DXGI_ERROR_NOT_FOUND) break;
                if (FAILED(hr)) {
                    result.status = "DXGI enumeration failed";
                    break;
                }
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                    std::string luid = luidText(static_cast<std::uint32_t>(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart);
                    result.luids.emplace_back(luid, index);
                    static_assert(DXGI_ADAPTER_FLAG_SOFTWARE == 2, "dxgiAdapterIsSoftware spells the flag out");
                    DxgiAdapter row{ index, true, utf16ToUtf8(desc.Description),
                                     dxgiAdapterIsSoftware(desc.Flags, desc.VendorId, desc.DeviceId), desc.VendorId,
                                     desc.DeviceId, desc.DedicatedVideoMemory, desc.SharedSystemMemory,
                                     std::nullopt, std::nullopt, std::nullopt, std::nullopt, luid };
                    IDXGIAdapter3* adapter3 = nullptr;
                    if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3) {
                        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
                        if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) {
                            row.localMemoryBudgetBytes = local.Budget;
                            row.localMemoryUsageBytes = local.CurrentUsage;
                        }
                        if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal))) {
                            row.nonLocalMemoryBudgetBytes = nonLocal.Budget;
                            row.nonLocalMemoryUsageBytes = nonLocal.CurrentUsage;
                        }
                        adapter3->Release();
                    }
                    result.rows.push_back(std::move(row));
                } else {
                    result.status = "Some DXGI adapter descriptions unavailable";
                    result.rows.push_back(DxgiAdapter{ index, false, {}, false, 0, 0, 0, 0, std::nullopt, std::nullopt, std::nullopt, std::nullopt, {} });
                }
                adapter->Release();
            }
            factory->Release();
        }
        FreeLibrary(library);
    }
    return result;
}

#endif

namespace
{
#ifdef _WIN32
// Whether argument must be wrapped in quotes to survive CreateProcessW's command line: empty, or
// holding a space, tab or double quote.
bool needsQuoting(std::wstring_view argument)
{
    return argument.empty() || argument.find_first_of(L" \t\"") != std::wstring_view::npos;
}

// Appends argument to commandLine, quoted by the rules the MSVC runtime uses to split a command
// line back into argv, so the child's argv equals argument byte for byte: quoted when
// needsQuoting; otherwise copied verbatim.
void appendArgument(std::wstring& commandLine, std::wstring_view argument)
{
    if (!needsQuoting(argument))
    {
        commandLine += argument;
        return;
    }
    commandLine += quoteWindowsArg(argument);
}

// The full CreateProcessW command line for program followed by arguments, each quoted by
// appendArgument. program: already UTF-16. arguments: UTF-8, converted here.
std::wstring buildCommandLine(std::wstring_view program, std::span<const std::string> arguments)
{
    std::wstring commandLine;
    appendArgument(commandLine, program);
    for (const std::string& argument : arguments)
    {
        commandLine += L' ';
        appendArgument(commandLine, utf8ToUtf16(argument));
    }
    return commandLine;
}

// One anonymous pipe's parent-side and child-side handles.
struct PipeEnds
{
    HANDLE parent;
    HANDLE child;
};

// Creates an anonymous pipe whose parent-side handle is not inheritable, so only the child's end
// passes to the process CreateProcessW starts. childReadsFromPipe: true for stdin (the child
// reads, the parent writes), false for stdout and stderr. Returns the ends, or the Windows error.
std::expected<PipeEnds, DWORD> makePipe(bool childReadsFromPipe)
{
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &inheritable, 0))
        return std::unexpected(GetLastError());
    HANDLE child = childReadsFromPipe ? readEnd : writeEnd;
    HANDLE parent = childReadsFromPipe ? writeEnd : readEnd;
    SetHandleInformation(parent, HANDLE_FLAG_INHERIT, 0);
    return PipeEnds{parent, child};
}

// Closes both ends of a pipe that will not be used. pipe: its two handles.
void closePipe(const PipeEnds& pipe)
{
    CloseHandle(pipe.parent);
    CloseHandle(pipe.child);
}

// The error for a process that could not be started. program: its path. code: the Windows error.
std::string startError(std::string_view program, DWORD code)
{
    return "cannot start " + std::string(program) + ": Windows error " + std::to_string(code);
}

// forge's environment with envOverrides' (NAME, VALUE) pairs layered on, a name matching
// case-insensitively as Windows names do, as the sorted block CreateProcessW takes with
// CREATE_UNICODE_ENVIRONMENT.
std::wstring environmentBlock(std::span<const std::pair<std::string, std::string>> envOverrides)
{
    std::vector<std::wstring> entries;
    if (LPWCH rawEnv = GetEnvironmentStringsW()) {
        const wchar_t* cur = rawEnv;
        while (*cur != L'\0') {
            std::size_t len = std::wcslen(cur);
            entries.emplace_back(cur, len);
            cur += len + 1;
        }
        FreeEnvironmentStringsW(rawEnv);
    }
    auto keyEqualsCi = [](std::wstring_view entry, std::wstring_view key) {
        if (entry.size() <= key.size() || entry[key.size()] != L'=')
            return false;
        for (std::size_t i = 0; i < key.size(); ++i) {
            if (std::towlower(entry[i]) != std::towlower(key[i]))
                return false;
        }
        return true;
    };
    for (const auto& [k, v] : envOverrides) {
        std::wstring wk = utf8ToUtf16(k);
        std::wstring wEntry = wk + L"=" + utf8ToUtf16(v);
        bool replaced = false;
        for (std::wstring& existing : entries) {
            if (!existing.empty() && existing[0] != L'=' && keyEqualsCi(existing, wk)) {
                existing = wEntry;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            entries.push_back(std::move(wEntry));
    }
    std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
        std::size_t eqA = a.find(L'=', 1);
        std::size_t eqB = b.find(L'=', 1);
        std::wstring_view ka = eqA == std::wstring::npos ? std::wstring_view(a) : std::wstring_view(a).substr(0, eqA);
        std::wstring_view kb = eqB == std::wstring::npos ? std::wstring_view(b) : std::wstring_view(b).substr(0, eqB);
        const std::size_t minLen = std::min(ka.size(), kb.size());
        for (std::size_t i = 0; i < minLen; ++i) {
            wchar_t ca = static_cast<wchar_t>(std::towlower(ka[i]));
            wchar_t cb = static_cast<wchar_t>(std::towlower(kb[i]));
            if (ca != cb)
                return ca < cb;
        }
        return ka.size() < kb.size();
    });
    std::wstring envBlock;
    for (const std::wstring& e : entries) {
        envBlock += e;
        envBlock.push_back(L'\0');
    }
    envBlock.push_back(L'\0');
    return envBlock;
}

// Reads handle to end of file, appending every byte read to out. Runs on its own thread for
// stdout and stderr so a child that fills one pipe before reading its stdin cannot deadlock the
// parent.
void readAll(HANDLE handle, std::string& out)
{
    char buffer[65536];
    DWORD bytesRead = 0;
    while (ReadFile(handle, buffer, sizeof(buffer), &bytesRead, nullptr) && bytesRead > 0)
        out.append(buffer, bytesRead);
}

// Writes all of input to handle, then closes it so the child sees end of file on its stdin. Runs
// on the calling thread while readAll runs on the output pipes. A write failure (the child exited
// without reading all of stdin) just stops the loop; it is not an error here.
void writeAllThenClose(HANDLE handle, std::string_view input)
{
    const char* data = input.data();
    std::size_t remaining = input.size();
    while (remaining > 0)
    {
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(handle, data, chunk, &written, nullptr))
            break;
        data += written;
        remaining -= written;
    }
    CloseHandle(handle);
}
#else
// The error for a process that could not be started. program: its path. code: errno from the failed
// posix_spawnp (its return value, not the global errno).
std::string startError(std::string_view program, int code)
{
    return "cannot start " + std::string(program) + ": " + std::strerror(code);
}

// forge's environment with NAME=VALUE overrides layered on, as the NULL-terminated block exec
// takes. Without overrides block() is environ itself.
class ChildEnvironment
{
public:
    explicit ChildEnvironment(std::span<const std::pair<std::string, std::string>> envOverrides)
    {
        if (envOverrides.empty())
            return;
        if (environ) {
            for (char** p = environ; *p != nullptr; ++p)
                owned.emplace_back(*p);
        }
        for (const auto& [key, val] : envOverrides) {
            std::string entry = key + "=" + val;
            bool replaced = false;
            for (std::string& existing : owned) {
                if (existing.size() > key.size() && existing.starts_with(key) && existing[key.size()] == '=') {
                    existing = entry;
                    replaced = true;
                    break;
                }
            }
            if (!replaced)
                owned.push_back(std::move(entry));
        }
        pointers.reserve(owned.size() + 1);
        for (std::string& s : owned)
            pointers.push_back(s.data());
        pointers.push_back(nullptr);
    }
    char** block() { return pointers.empty() ? environ : pointers.data(); }

private:
    std::vector<std::string> owned;
    std::vector<char*> pointers;
};

// posix_spawnp takes mutable argv pointers but does not write to the argument strings.
std::expected<pid_t, int> spawnProgram(std::string_view program, std::span<const std::string> arguments,
                                       const posix_spawn_file_actions_t& actions,
                                       std::span<const std::pair<std::string, std::string>> envOverrides = {},
                                       const posix_spawnattr_t* attributes = nullptr)
{
    const std::string programOwned(program);
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 2);
    argv.push_back(const_cast<char*>(programOwned.c_str()));
    for (const auto& argument : arguments)
        argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);

    ChildEnvironment environment(envOverrides);

    pid_t pid = 0;
    if (int error = posix_spawnp(&pid, programOwned.c_str(), &actions, attributes, argv.data(), environment.block()))
        return std::unexpected(error);
    return pid;
}

// The supervisor's PDEATHSIG handler: SIGKILL its whole process group (the task and every
// descendant that stayed in it, and the supervisor itself). Async-signal-safe.
void killOwnGroup(int)
{
    kill(0, SIGKILL);
}

// Starts program like spawnProgram, but under a supervisor so that the death of forge, even by
// SIGKILL, kills the program and its descendants. The forked child (the supervisor) leads a new
// process group, asks the kernel for PR_SET_PDEATHSIG SIGTERM, whose handler SIGKILLs the group,
// then forks and execs the program inside the group and exits with its status. PDEATHSIG alone
// would kill only the direct child: it is not inherited, and a SIGKILLed forge runs no handler. The
// caveat of PDEATHSIG: it fires when the thread that forked exits, not the process; callers keep
// that thread alive until the child is reaped. A program that exits normally leaves descendants it
// started running, as on Windows.
// workingDirectory: empty keeps forge's. in, out, err: descriptors that become the child's 0, 1 and
// 2. An exec failure comes back as its errno through a close-on-exec pipe, as posix_spawnp reports
// it. Returns the supervisor's pid, which is also the group id.
std::expected<pid_t, int> forkProgram(std::string_view program, std::span<const std::string> arguments,
                                      std::string_view workingDirectory, int in, int out, int err,
                                      std::span<const std::pair<std::string, std::string>> envOverrides)
{
    const std::string programOwned(program);
    const std::string cwdOwned(workingDirectory);
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 2);
    argv.push_back(const_cast<char*>(programOwned.c_str()));
    for (const auto& argument : arguments)
        argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);
    ChildEnvironment environment(envOverrides);
    char** const childEnv = environment.block();

    int failure[2];
    if (pipe2(failure, O_CLOEXEC) != 0)
        return std::unexpected(errno);
    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (pid < 0) {
        const int code = errno;
        close(failure[0]);
        close(failure[1]);
        return std::unexpected(code);
    }
    if (pid == 0) {
        // The supervisor. Only async-signal-safe calls (and execvp, which glibc implements without
        // allocating) until exec: forge is multithreaded.
        int code = 0;
        setpgid(0, 0);
        struct sigaction action{};
        action.sa_handler = killOwnGroup;
        sigemptyset(&action.sa_mask);
        pid_t task = -1;
        if (sigaction(SIGTERM, &action, nullptr) != 0 || prctl(PR_SET_PDEATHSIG, SIGTERM) != 0)
            code = errno;
        else if (getppid() != parent)
            code = ESRCH; // forge died before the prctl took effect
        else if ((task = fork()) < 0)
            code = errno;
        else if (task == 0) {
            // The task: stays in the supervisor's group. exec resets the SIGTERM handler.
            if (!cwdOwned.empty() && chdir(cwdOwned.c_str()) != 0)
                code = errno;
            else if (dup2(in, 0) < 0 || dup2(out, 1) < 0 || dup2(err, 2) < 0)
                code = errno;
            else {
                environ = childEnv;
                execvp(programOwned.c_str(), argv.data());
                code = errno;
            }
            (void)!write(failure[1], &code, sizeof(code));
            _exit(127);
        }
        if (code != 0) {
            (void)!write(failure[1], &code, sizeof(code));
            _exit(127);
        }
        // forge reads end of file once the task has exec'd and this copy is closed.
        close(failure[1]);
        int status = 0;
        while (waitpid(task, &status, 0) < 0 && errno == EINTR) {
        }
        if (WIFSIGNALED(status)) {
            // Die of the same signal, so forge sees what the task did.
            std::signal(WTERMSIG(status), SIG_DFL);
            kill(getpid(), WTERMSIG(status));
            _exit(128 + WTERMSIG(status));
        }
        _exit(WIFEXITED(status) ? WEXITSTATUS(status) : 127);
    }
    close(failure[1]);
    int code = 0;
    ssize_t got;
    while ((got = read(failure[0], &code, sizeof(code))) < 0 && errno == EINTR) {
    }
    close(failure[0]);
    if (got == static_cast<ssize_t>(sizeof(code))) {
        int status = 0;
        waitpid(pid, &status, 0);
        return std::unexpected(code);
    }
    return pid;
}

// Process groups of children started with killWithParent, for killGroupsOnSignal. 0: free slot;
// -1: reserved while the child starts; otherwise a group id.
constexpr std::size_t killGroupSlots = 64;
std::atomic<pid_t> killGroups[killGroupSlots];

// SIGTERM, SIGHUP and SIGINT handler: SIGKILL every registered group, then die of the signal as
// forge would have without a handler. Async-signal-safe: atomics, kill, signal and raise only.
void killGroupsOnSignal(int signalNumber)
{
    for (std::atomic<pid_t>& slot : killGroups) {
        const pid_t group = slot.load();
        if (group > 1)
            kill(-group, SIGKILL);
    }
    std::signal(signalNumber, SIG_DFL);
    raise(signalNumber);
}

// Reserves a killGroups slot (installing the handlers on first use); -1 when all are taken.
int reserveKillGroup()
{
    static std::once_flag installed;
    std::call_once(installed, [] {
        struct sigaction action{};
        action.sa_handler = killGroupsOnSignal;
        sigemptyset(&action.sa_mask);
        for (int signalNumber : { SIGTERM, SIGHUP, SIGINT })
            sigaction(signalNumber, &action, nullptr);
    });
    for (std::size_t i = 0; i < killGroupSlots; ++i) {
        pid_t free = 0;
        if (killGroups[i].compare_exchange_strong(free, -1))
            return static_cast<int>(i);
    }
    return -1;
}

// Reads fd to end of file, appending every byte read to out. Runs on its own thread for stdout and
// stderr so a child that fills one pipe before reading its stdin cannot deadlock the parent.
void readAll(int fd, std::string& out)
{
    char buffer[65536];
    ssize_t bytesRead;
    while ((bytesRead = read(fd, buffer, sizeof(buffer))) > 0)
        out.append(buffer, static_cast<std::size_t>(bytesRead));
}

// Writes all of input to fd, then closes it so the child sees end of file on its stdin. Runs on the
// calling thread while readAll runs on the output pipes. A write failure (the child exited without
// reading all of stdin, so write fails with errno set instead of raising SIGPIPE) just stops the
// loop; it is not an error here.
void writeAllThenClose(int fd, std::string_view input)
{
    const char* data = input.data();
    std::size_t remaining = input.size();
    while (remaining > 0)
    {
        ssize_t written = write(fd, data, remaining);
        if (written < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        data += written;
        remaining -= static_cast<std::size_t>(written);
    }
    close(fd);
}
#endif
} // namespace

void appendUtf8(std::string& out, std::uint32_t cp)
{
    if (cp <= 0x7F)
        out.push_back(static_cast<char>(cp));
    else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::optional<std::uint64_t> parseUnsignedInt64(std::string_view text)
{
    if (text.empty())
        return std::nullopt;
    for (char c : text)
        if (c < '0' || c > '9')
            return std::nullopt;
    std::uint64_t value = 0;
    auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || ptr != text.data() + text.size())
        return std::nullopt;
    return value;
}

std::string pathToUtf8(const std::filesystem::path& path)
{
    std::u8string text = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

#ifdef _WIN32
std::wstring quoteWindowsArg(std::wstring_view argument)
{
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (wchar_t ch : argument) {
        if (ch == L'\\') {
            ++slashes;
        } else {
            result.append(slashes * (ch == L'"' ? 2 : 1), L'\\');
            if (ch == L'"')
                result += L'\\';
            result += ch;
            slashes = 0;
        }
    }
    result.append(slashes * 2, L'\\');
    result += L'"';
    return result;
}
#endif

std::expected<LoadedCliInput, std::pair<int, std::string>> loadCliInput(std::string_view toolPrefix,
                                                                        std::optional<std::string_view> fileArg,
                                                                        const JsonIo& io)
{
    LoadedCliInput in;
    if (!fileArg || *fileArg == "-") {
        if (!fileArg && io.stdinIsTty && io.stdinIsTty()) {
            return std::unexpected(std::make_pair(
                2, std::string(toolPrefix) + ": no input file and stdin is a terminal; pass a file path or pipe JSON on stdin\n"));
        }
        in.sourceName = "<stdin>";
        in.fromStdin = true;
        auto data = io.readStdin();
        if (!data)
            return std::unexpected(std::make_pair(1, std::string(toolPrefix) + ": " + data.error() + "\n"));
        in.owned = std::move(*data);
        return in;
    }
    in.sourceName = std::string(*fileArg);
    auto m = mapFile(*fileArg);
    if (!m)
        return std::unexpected(std::make_pair(1, std::string(toolPrefix) + ": " + m.error() + "\n"));
    in.mapped = std::move(*m);
    return in;
}

std::expected<ProcessResult, std::string>
runProcess(std::string_view program, std::span<const std::string> arguments, std::string_view input,
           std::string_view workingDirectory,
           std::span<const std::pair<std::string, std::string>> envOverrides, const ProcessControl& control)
{
    if (control.timeoutMs && (*control.timeoutMs == 0 || *control.timeoutMs > 4294967294u))
        return std::unexpected("timeout for " + std::string(program) + " must be 1..4294967294 ms");
    const bool capture = control.outputPath.empty();
#ifdef _WIN32
    // Pipes are created one at a time so a failure reports its own error and closes only what
    // exists. Redirecting output instead takes one inheritable file handle for both stdout and
    // stderr.
    auto stdinPipe = makePipe(true);
    if (!stdinPipe)
        return std::unexpected(startError(program, stdinPipe.error()));
    PipeEnds stdoutPipe{ nullptr, nullptr };
    PipeEnds stderrPipe{ nullptr, nullptr };
    Handle outputFile;
    if (capture) {
        auto outPipe = makePipe(false);
        if (!outPipe) {
            closePipe(*stdinPipe);
            return std::unexpected(startError(program, outPipe.error()));
        }
        auto errPipe = makePipe(false);
        if (!errPipe) {
            closePipe(*stdinPipe);
            closePipe(*outPipe);
            return std::unexpected(startError(program, errPipe.error()));
        }
        stdoutPipe = *outPipe;
        stderrPipe = *errPipe;
    } else {
        SECURITY_ATTRIBUTES inheritable{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
        outputFile.reset(CreateFileW(utf8ToUtf16(control.outputPath).c_str(), GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inheritable, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!outputFile) {
            DWORD code = GetLastError();
            closePipe(*stdinPipe);
            return std::unexpected("cannot open " + std::string(control.outputPath) + ": Windows error " +
                                   std::to_string(code));
        }
    }
    HANDLE childOut = capture ? stdoutPipe.child : outputFile.value;
    HANDLE childErr = capture ? stderrPipe.child : outputFile.value;

    std::wstring commandLine = buildCommandLine(utf8ToUtf16(program), arguments);
    std::wstring cwd = workingDirectory.empty() ? std::wstring() : utf8ToUtf16(workingDirectory);

    std::wstring envBlock;
    DWORD creationFlags = CREATE_NO_WINDOW;
    if (!envOverrides.empty()) {
        envBlock = environmentBlock(envOverrides);
        creationFlags |= CREATE_UNICODE_ENVIRONMENT;
    }

    // Only the child's three standard handles pass to it (PROC_THREAD_ATTRIBUTE_HANDLE_LIST). With
    // plain bInheritHandles it would inherit every inheritable handle forge holds at that moment,
    // including the pipe ends and log file of a child another thread is starting, and would then
    // hold that other child's output open past its exit.
    HANDLE inherited[3] = { stdinPipe->child, childOut, childErr };
    const std::size_t inheritedCount = childOut == childErr ? 2 : 3;
    SIZE_T attributeSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
    std::vector<unsigned char> attributeBuffer(attributeSize);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
    const bool attributesInitialized = InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize) != 0;
    const bool attributesReady =
        attributesInitialized && UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                           inheritedCount * sizeof(HANDLE), nullptr, nullptr) != 0;

    // A timeout or killWithParent puts the child in a Job Object before it runs (created suspended,
    // resumed once assigned), so its descendants join the job and TerminateJobObject kills the
    // whole tree. killWithParent also sets KILL_ON_JOB_CLOSE: forge holds the only handle, so the
    // kernel kills the tree when forge exits or is terminated. A forge already inside a job (CI, a
    // terminal) nests it: supported from Windows 8, and no breakaway is needed for a child job.
    Handle job;
    const bool needsJob = control.timeoutMs || control.killWithParent;
    DWORD jobError = 0;
    if (needsJob) {
        job.reset(CreateJobObjectW(nullptr, nullptr));
        if (job && control.killWithParent) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
                jobError = GetLastError();
                job.reset();
            }
        }
        creationFlags |= CREATE_SUSPENDED;
    }

    STARTUPINFOEXW startupInfo{};
    startupInfo.StartupInfo.cb = sizeof(startupInfo);
    startupInfo.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startupInfo.StartupInfo.hStdInput = stdinPipe->child;
    startupInfo.StartupInfo.hStdOutput = childOut;
    startupInfo.StartupInfo.hStdError = childErr;
    startupInfo.lpAttributeList = attributes;
    PROCESS_INFORMATION processInfo{};

    BOOL started = FALSE;
    DWORD startCode = 0;
    if (!attributesReady || (needsJob && !job)) {
        startCode = jobError ? jobError : GetLastError();
    } else {
        started = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE,
                                 creationFlags | EXTENDED_STARTUPINFO_PRESENT, envBlock.empty() ? nullptr : envBlock.data(),
                                 cwd.empty() ? nullptr : cwd.c_str(), &startupInfo.StartupInfo, &processInfo);
        startCode = started ? 0 : GetLastError();
    }
    if (attributesInitialized)
        DeleteProcThreadAttributeList(attributes);

    // The child's ends are only needed by the child; close them in the parent right after the
    // call so the parent's read of stdout/stderr can see end of file once the child exits.
    CloseHandle(stdinPipe->child);
    if (capture) {
        CloseHandle(stdoutPipe.child);
        CloseHandle(stderrPipe.child);
    }
    outputFile.reset();

    auto closeParentEnds = [&] {
        if (capture) {
            CloseHandle(stdoutPipe.parent);
            CloseHandle(stderrPipe.parent);
        }
    };
    if (!started)
    {
        CloseHandle(stdinPipe->parent);
        closeParentEnds();
        return std::unexpected(startError(program, startCode));
    }
    if (job) {
        if (!AssignProcessToJobObject(job.value, processInfo.hProcess)) {
            DWORD code = GetLastError();
            TerminateProcess(processInfo.hProcess, 1);
            WaitForSingleObject(processInfo.hProcess, INFINITE);
            CloseHandle(stdinPipe->parent);
            closeParentEnds();
            CloseHandle(processInfo.hProcess);
            CloseHandle(processInfo.hThread);
            return std::unexpected("cannot put " + std::string(program) + " in a job object: Windows error " +
                                   std::to_string(code));
        }
        ResumeThread(processInfo.hThread);
    }

    ProcessResult result{};
    std::thread outThread;
    std::thread errThread;
    if (capture) {
        outThread = std::thread([&] { readAll(stdoutPipe.parent, result.out); });
        errThread = std::thread([&] { readAll(stderrPipe.parent, result.err); });
    }
    // On its own thread, so the timed wait below starts even while a child that never reads its
    // stdin blocks this write.
    std::thread inThread([&] { writeAllThenClose(stdinPipe->parent, input); });

    DWORD waitMs = control.timeoutMs ? static_cast<DWORD>(*control.timeoutMs) : INFINITE;
    if (WaitForSingleObject(processInfo.hProcess, waitMs) == WAIT_TIMEOUT) {
        result.timedOut = true;
        TerminateJobObject(job.value, 1);
        WaitForSingleObject(processInfo.hProcess, INFINITE);
    }
    if (job && control.killWithParent && !result.timedOut) {
        // The child exited on its own: drop the kill-on-close limit so a descendant it left running
        // is not killed when this call returns.
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION none{};
        SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &none, sizeof(none));
    }
    inThread.join();
    if (capture) {
        outThread.join();
        errThread.join();
    }

    DWORD exitCode = 0;
    GetExitCodeProcess(processInfo.hProcess, &exitCode);
    result.exitCode = static_cast<int>(exitCode);

    closeParentEnds();
    CloseHandle(processInfo.hProcess);
    CloseHandle(processInfo.hThread);
    return result;
#else
    // Pipes are created one at a time so a failure reports its own error and closes only what
    // exists. Each is [readEnd, writeEnd]; O_CLOEXEC so the parent's ends do not leak into
    // unrelated children spawned from another thread between here and posix_spawn_file_actions
    // taking the ones this child needs. Redirecting output instead opens the file here, also
    // O_CLOEXEC, so an open failure is named as such rather than as a failure to start.
    int stdinFds[2];
    int stdoutFds[2] = { -1, -1 };
    int stderrFds[2] = { -1, -1 };
    int outputFd = -1;
    if (pipe2(stdinFds, O_CLOEXEC) != 0)
        return std::unexpected(startError(program, errno));
    if (capture) {
        if (pipe2(stdoutFds, O_CLOEXEC) != 0) {
            close(stdinFds[0]);
            close(stdinFds[1]);
            return std::unexpected(startError(program, errno));
        }
        if (pipe2(stderrFds, O_CLOEXEC) != 0) {
            close(stdinFds[0]);
            close(stdinFds[1]);
            close(stdoutFds[0]);
            close(stdoutFds[1]);
            return std::unexpected(startError(program, errno));
        }
    } else {
        std::string outputOwned(control.outputPath);
        outputFd = open(outputOwned.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (outputFd < 0) {
            int code = errno;
            close(stdinFds[0]);
            close(stdinFds[1]);
            return std::unexpected("cannot open " + outputOwned + ": " + std::strerror(code));
        }
    }

    // dup2 in the child clears O_CLOEXEC on 0/1/2, so the child's own stdin/stdout/stderr survive
    // its exec; the pipe ends that stay above fd 2 keep it and close automatically on exec.
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    std::string cwdOwned(workingDirectory);
    if (!cwdOwned.empty())
        posix_spawn_file_actions_addchdir_np(&actions, cwdOwned.c_str());
    posix_spawn_file_actions_adddup2(&actions, stdinFds[0], 0);
    posix_spawn_file_actions_adddup2(&actions, capture ? stdoutFds[1] : outputFd, 1);
    posix_spawn_file_actions_adddup2(&actions, capture ? stderrFds[1] : outputFd, 2);

    // A timeout or killWithParent gives the child a process group of its own, so one kill(-pid)
    // reaches it and every descendant that has not left the group. killWithParent starts it by
    // forkProgram and registers the group for killGroupsOnSignal.
    int killSlot = -1;
    if (control.killWithParent && (killSlot = reserveKillGroup()) < 0) {
        close(stdinFds[0]);
        close(stdinFds[1]);
        if (capture) {
            close(stdoutFds[0]);
            close(stdoutFds[1]);
            close(stderrFds[0]);
            close(stderrFds[1]);
        } else {
            close(outputFd);
        }
        posix_spawn_file_actions_destroy(&actions);
        return std::unexpected("cannot start " + std::string(program) + ": more than " +
                               std::to_string(killGroupSlots) + " kill-with-parent children at once");
    }
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    if (control.timeoutMs) {
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attributes, 0);
    }

    auto started = control.killWithParent
                       ? forkProgram(program, arguments, workingDirectory, stdinFds[0], capture ? stdoutFds[1] : outputFd,
                                     capture ? stderrFds[1] : outputFd, envOverrides)
                       : spawnProgram(program, arguments, actions, envOverrides, &attributes);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);

    // The child's ends are only needed by the child; close them in the parent right after the call
    // so the parent's read of stdout/stderr can see end of file once the child exits.
    close(stdinFds[0]);
    if (capture) {
        close(stdoutFds[1]);
        close(stderrFds[1]);
    } else {
        close(outputFd);
    }

    if (!started) {
        if (killSlot >= 0)
            killGroups[killSlot].store(0);
        close(stdinFds[1]);
        if (capture) {
            close(stdoutFds[0]);
            close(stderrFds[0]);
        }
        return std::unexpected(startError(program, started.error()));
    }
    const pid_t pid = *started;
    if (killSlot >= 0)
        killGroups[killSlot].store(pid);

    ProcessResult result{};
    std::thread outThread;
    std::thread errThread;
    if (capture) {
        outThread = std::thread([&] { readAll(stdoutFds[0], result.out); });
        errThread = std::thread([&] { readAll(stderrFds[0], result.err); });
    }
    // On its own thread, so the timed wait below starts even while a child that never reads its
    // stdin blocks this write.
    std::thread inThread([&] { writeAllThenClose(stdinFds[1], input); });

    if (control.timeoutMs) {
        // waitid with WNOWAIT leaves the exited child a zombie, so its pid, which is also its
        // process group id, cannot be reused before the kill below; waitpid reaps it afterwards.
        std::mutex mutex;
        std::condition_variable exitedChanged;
        bool exited = false;
        std::thread waiter([&] {
            siginfo_t info{};
            while (waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT) != 0 && errno == EINTR) {
            }
            {
                std::lock_guard lock(mutex);
                exited = true;
            }
            exitedChanged.notify_one();
        });
        {
            std::unique_lock lock(mutex);
            if (!exitedChanged.wait_for(lock, std::chrono::milliseconds(*control.timeoutMs), [&] { return exited; })) {
                result.timedOut = true;
                kill(-pid, SIGKILL);
            }
        }
        waiter.join();
    }
    inThread.join();
    if (capture) {
        outThread.join();
        errThread.join();
        close(stdoutFds[0]);
        close(stderrFds[0]);
    }

    if (killSlot >= 0)
        killGroups[killSlot].store(0);
    int status = 0;
    waitpid(pid, &status, 0);
    // The shell's convention for a signalled child (design "Processes"), since ProcessResult has no
    // separate field for "killed by a signal": callers only compare exitCode to 0.
    result.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return result;
#endif
}

std::expected<int, std::string> runProcessQuiet(std::string_view program, std::span<const std::string> arguments)
{
#ifdef _WIN32
    SECURITY_ATTRIBUTES inheritable{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    Handle nullDevice(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!nullDevice)
        return std::unexpected("cannot open NUL: Windows error " + std::to_string(GetLastError()));

    std::wstring commandLine = buildCommandLine(utf8ToUtf16(program), arguments);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = startup.hStdOutput = startup.hStdError = nullDevice.value;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &startup, &process))
        return std::unexpected(startError(program, GetLastError()));
    Handle child(process.hProcess);
    Handle thread(process.hThread);
    DWORD code = 0;
    if (WaitForSingleObject(child.value, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess(child.value, &code))
        return std::unexpected("cannot wait for " + std::string(program) + ": Windows error " + std::to_string(GetLastError()));
    return static_cast<int>(code);
#else
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error != 0)
        return std::unexpected(startError(program, error));
    error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (error == 0)
        error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    if (error == 0)
        error = posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
    auto started = error == 0 ? spawnProgram(program, arguments, actions) : std::unexpected(error);
    posix_spawn_file_actions_destroy(&actions);
    if (!started)
        return std::unexpected(startError(program, started.error()));

    int status = 0;
    pid_t waited = 0;
    do {
        waited = waitpid(*started, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0)
        return std::unexpected("cannot wait for " + std::string(program) + ": " + std::strerror(errno));
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}


#ifdef _WIN32
namespace {
// Handles Ctrl+C and Ctrl+Break for forge while a child that shares its console runs: the child
// gets the same event and decides, and forge then reports its exit code. A handler rather than
// SetConsoleCtrlHandler(nullptr, TRUE), whose ignore flag the child would inherit.
BOOL WINAPI ignoreConsoleBreak(DWORD event)
{
    return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT;
}
} // namespace
#endif

#ifdef _WIN32
std::expected<std::wstring, std::string> programModulePath(std::string_view program)
{
    std::wstring module = utf8ToUtf16(program);
    if (program.find_first_of("\\/") != std::string_view::npos) {
        std::error_code error;
        const std::filesystem::path full = std::filesystem::absolute(std::filesystem::path(module), error);
        if (error)
            return std::unexpected("cannot start " + std::string(program) + ": " + error.message());
        module = full.wstring();
    }
    return module;
}
#endif

std::expected<int, std::string> runProcessInherited(std::string_view program, std::span<const std::string> arguments,
                                                    std::span<const std::pair<std::string, std::string>> envOverrides,
                                                    bool outputToStderr)
{
    std::fflush(stdout);
    std::fflush(stderr);
#ifdef _WIN32
    auto resolved = programModulePath(program);
    if (!resolved)
        return std::unexpected(resolved.error());
    std::wstring module = *resolved;
    // Without STARTF_USESTDHANDLES a console child takes the parent's standard handles, whether
    // they are the console, a file or a pipe. With it the child gets the handles named, which must
    // be inheritable: inheritable copies of forge's own.
    std::wstring commandLine = buildCommandLine(module, arguments);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    auto inheritableCopy = [](DWORD which) {
        HANDLE own = GetStdHandle(which);
        HANDLE copy = nullptr;
        if (own != nullptr && own != INVALID_HANDLE_VALUE)
            DuplicateHandle(GetCurrentProcess(), own, GetCurrentProcess(), &copy, 0, TRUE, DUPLICATE_SAME_ACCESS);
        return Handle(copy);
    };
    Handle childInput, childError;
    if (outputToStderr) {
        childInput = inheritableCopy(STD_INPUT_HANDLE);
        childError = inheritableCopy(STD_ERROR_HANDLE);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = childInput.value;
        startup.hStdOutput = childError.value;
        startup.hStdError = childError.value;
    }
    std::wstring envBlock = envOverrides.empty() ? std::wstring() : environmentBlock(envOverrides);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE, envOverrides.empty() ? 0 : CREATE_UNICODE_ENVIRONMENT,
                        envOverrides.empty() ? nullptr : envBlock.data(), nullptr, &startup, &process))
        return std::unexpected(startError(program, GetLastError()));
    childInput.reset();
    childError.reset();
    Handle child(process.hProcess);
    Handle thread(process.hThread);
    SetConsoleCtrlHandler(ignoreConsoleBreak, TRUE);
    DWORD code = 0;
    const bool waited = WaitForSingleObject(child.value, INFINITE) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value, &code);
    const DWORD error = GetLastError();
    SetConsoleCtrlHandler(ignoreConsoleBreak, FALSE);
    if (!waited)
        return std::unexpected("cannot wait for " + std::string(program) + ": Windows error " + std::to_string(error));
    return static_cast<int>(code);
#else
    // As system(3) does: the parent ignores SIGINT and SIGQUIT while it waits, and the child starts
    // with them, and SIGPIPE (which forge's main ignores), at their defaults.
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGINT);
    sigaddset(&defaults, SIGQUIT);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setsigdefault(&attributes, &defaults);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    if (outputToStderr)
        posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO);
    struct sigaction ignore{};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    struct sigaction oldInterrupt{};
    struct sigaction oldQuit{};
    sigaction(SIGINT, &ignore, &oldInterrupt);
    sigaction(SIGQUIT, &ignore, &oldQuit);
    auto started = spawnProgram(program, arguments, actions, envOverrides, &attributes);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    int status = 0;
    pid_t waited = 0;
    if (started) {
        do {
            waited = waitpid(*started, &status, 0);
        } while (waited < 0 && errno == EINTR);
    }
    const int waitError = errno;
    sigaction(SIGINT, &oldInterrupt, nullptr);
    sigaction(SIGQUIT, &oldQuit, nullptr);
    if (!started)
        return std::unexpected(startError(program, started.error()));
    if (waited < 0)
        return std::unexpected("cannot wait for " + std::string(program) + ": " + std::strerror(waitError));
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

std::string parseToolVersion(std::string_view output)
{
    constexpr std::string_view marker = "version ";
    std::size_t at = output.find(marker);
    if (at == std::string_view::npos)
        return std::string();

    auto scanDigits = [&](std::size_t from)
    {
        std::size_t p = from;
        while (p < output.size() && output[p] >= '0' && output[p] <= '9')
            ++p;
        return p;
    };
    std::size_t start = at + marker.size();
    std::size_t afterMajor = scanDigits(start);
    if (afterMajor == start || afterMajor >= output.size() || output[afterMajor] != '.')
        return std::string();
    std::size_t afterMinor = scanDigits(afterMajor + 1);
    if (afterMinor == afterMajor + 1 || afterMinor >= output.size() || output[afterMinor] != '.')
        return std::string();
    std::size_t afterPatch = scanDigits(afterMinor + 1);
    if (afterPatch == afterMinor + 1)
        return std::string();
    return std::string(output.substr(start, afterPatch - start));
}

namespace
{
#ifdef _WIN32
// The value of the environment variable name, or empty when it is unset.
std::wstring environmentVariable(const wchar_t* name)
{
    DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0)
        return std::wstring();
    std::wstring value(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    value.resize(written);
    return value;
}

// The directories on PATH, in order, each as given (not normalised).
std::vector<std::wstring> pathDirectories()
{
    std::vector<std::wstring> dirs;
    std::wstring path = environmentVariable(L"PATH");

    std::size_t start = 0;
    while (start <= path.size())
    {
        std::size_t sep = path.find(L';', start);
        std::size_t len = sep == std::wstring::npos ? path.size() - start : sep - start;
        if (len > 0)
            dirs.push_back(path.substr(start, len));
        if (sep == std::wstring::npos)
            break;
        start = sep + 1;
    }
    return dirs;
}

// Whether dir holds tool.exe (a file, not a directory). tool: the executable's name without .exe.
bool hasTool(std::wstring_view dir, std::wstring_view tool)
{
    std::wstring candidate = std::wstring(dir) + L"\\" + std::wstring(tool) + L".exe";
    DWORD attributes = GetFileAttributesW(candidate.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

// The immediate subdirectory names of dir (not full paths), excluding "." and "..".
std::vector<std::wstring> subdirectories(const std::wstring& dir)
{
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW((dir + L"\\*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE)
        return names;
    do
    {
        std::wstring name = data.cFileName;
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && name != L"." && name != L"..")
            names.push_back(std::move(name));
    } while (FindNextFileW(handle, &data));
    FindClose(handle);
    return names;
}

// Every tool.exe under root\<year>\<edition>\VC\Tools\Llvm\x64\bin, sorted by descending full path:
// newest year first, since a year sorts as a 4-digit string.
std::vector<std::wstring> vsToolPaths(const std::wstring& root, const std::wstring& tool)
{
    std::vector<std::wstring> found;
    for (const std::wstring& year : subdirectories(root))
    {
        std::wstring yearDir = root + L"\\" + year;
        for (const std::wstring& edition : subdirectories(yearDir))
        {
            std::wstring candidate = yearDir + L"\\" + edition + L"\\VC\\Tools\\Llvm\\x64\\bin";
            if (hasTool(candidate, tool))
                found.push_back(candidate + L"\\" + tool + L".exe");
        }
    }
    std::sort(found.begin(), found.end(), [](const std::wstring& a, const std::wstring& b) { return a > b; });
    return found;
}
#else
// The value of the environment variable name, or empty when it is unset.
std::string environmentVariable(const char* name)
{
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

// The directories on PATH, in order, each as given (not normalised).
std::vector<std::string> pathDirectories()
{
    std::vector<std::string> dirs;
    std::string path = environmentVariable("PATH");

    std::size_t start = 0;
    while (start <= path.size())
    {
        std::size_t sep = path.find(':', start);
        std::size_t len = sep == std::string::npos ? path.size() - start : sep - start;
        if (len > 0)
            dirs.push_back(path.substr(start, len));
        if (sep == std::string::npos)
            break;
        start = sep + 1;
    }
    return dirs;
}

// Whether dir holds tool as a regular, executable file. tool: the executable's name.
bool hasTool(std::string_view dir, std::string_view tool)
{
    std::string candidate = std::string(dir) + "/" + std::string(tool);
    struct stat info{};
    if (stat(candidate.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
        return false;
    return access(candidate.c_str(), X_OK) == 0;
}
#endif
} // namespace

std::string environmentValue(std::string_view name)
{
#ifdef _WIN32
    return utf16ToUtf8(environmentVariable(utf8ToUtf16(name).c_str()));
#else
    return environmentVariable(std::string(name).c_str());
#endif
}

StartingEnvironment& startingEnvironment()
{
    static StartingEnvironment start{ environmentValue("INCLUDE"), environmentValue("EXTERNAL_INCLUDE"), environmentValue("VCToolsInstallDir"),
                                      environmentValue("VCINSTALLDIR") };
    return start;
}

std::string toolchainDirectory(std::string_view cacheRoot)
{
    if (cacheRoot.empty())
        return std::string();
#ifdef _WIN32
    return std::string(cacheRoot) + "\\toolchains\\llvm-" + std::string(clangFormatVersion) + "\\bin";
#else
    return std::string(cacheRoot) + "/toolchains/llvm-" + std::string(clangFormatVersion) + "/bin";
#endif
}

#ifdef _WIN32
std::string toolchainCacheRoot()
{
    return utf16ToUtf8(environmentVariable(L"LOCALAPPDATA"));
}

MsvcSysroot msvcSysroot(std::string_view cacheRoot)
{
    if (cacheRoot.empty())
        return {};
    const std::string root = std::string(cacheRoot) + "\\toolchains\\msvc-" + std::string(msvcToolsVersion);
    const std::string vc = root + "\\VC\\Tools\\MSVC\\" + std::string(msvcToolsVersion);
    const std::string kitInclude = root + "\\Windows Kits\\10\\Include\\" + std::string(windowsSdkVersion);
    const std::string kitLib = root + "\\Windows Kits\\10\\Lib\\" + std::string(windowsSdkVersion);
    return { root, vc + "\\include;" + kitInclude + "\\ucrt;" + kitInclude + "\\um;" + kitInclude + "\\shared;" + kitInclude + "\\winrt",
             vc + "\\lib\\x64;" + kitLib + "\\ucrt\\x64;" + kitLib + "\\um\\x64" };
}

std::string& forgeExecutable()
{
    static std::string path = [] {
        std::wstring wide(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, wide.data(), static_cast<DWORD>(wide.size()));
        if (length == 0 || length >= wide.size())
            return std::string();
        wide.resize(length);
        return utf16ToUtf8(wide);
    }();
    return path;
}

void adoptFetchedMsvc()
{
    if (!environmentVariable(L"INCLUDE").empty())
        return;
    const MsvcSysroot sysroot = msvcSysroot(toolchainCacheRoot());
    const DWORD attributes = sysroot.root.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(utf8ToUtf16(sysroot.root).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        return;
    SetEnvironmentVariableW(L"INCLUDE", utf8ToUtf16(sysroot.include).c_str());
    if (environmentVariable(L"LIB").empty())
        SetEnvironmentVariableW(L"LIB", utf8ToUtf16(sysroot.lib).c_str());
}

std::vector<ToolCandidate> findToolCandidates(std::string_view tool)
{
    std::wstring wideTool = utf8ToUtf16(tool);
    std::vector<std::wstring> paths;
    std::vector<std::wstring> seenLowered;
    auto addIfNew = [&](std::wstring path)
    {
        std::wstring lowered = path;
        for (wchar_t& c : lowered)
            c = static_cast<wchar_t>(std::towlower(c));
        if (std::find(seenLowered.begin(), seenLowered.end(), lowered) != seenLowered.end())
            return;
        seenLowered.push_back(lowered);
        paths.push_back(std::move(path));
    };

    std::wstring toolchain = utf8ToUtf16(toolchainDirectory(toolchainCacheRoot()));
    if (!toolchain.empty() && hasTool(toolchain, wideTool))
        addIfNew(toolchain + L"\\" + wideTool + L".exe");

    for (const std::wstring& dir : pathDirectories())
        if (hasTool(dir, wideTool))
            addIfNew(dir + L"\\" + wideTool + L".exe");

    if (hasTool(L"C:\\Program Files\\LLVM\\bin", wideTool))
        addIfNew(L"C:\\Program Files\\LLVM\\bin\\" + wideTool + L".exe");

    for (const wchar_t* root : {L"C:\\Program Files\\Microsoft Visual Studio", L"C:\\Program Files (x86)\\Microsoft Visual Studio"})
        for (std::wstring& candidate : vsToolPaths(root, wideTool))
            addIfNew(std::move(candidate));

    std::vector<ToolCandidate> candidates;
    std::vector<std::string> versionFlag{"--version"};
    for (const std::wstring& path : paths)
    {
        std::string narrowPath = utf16ToUtf8(path);
        std::string version;
        if (auto result = runProcess(narrowPath, versionFlag, ""))
            version = parseToolVersion(result->out);
        candidates.push_back(ToolCandidate{std::move(narrowPath), std::move(version)});
    }
    return candidates;
}
#else
// $XDG_CACHE_HOME, or else $HOME/.cache (the XDG base directory specification's fallback when the
// variable is unset or empty).
std::string toolchainCacheRoot()
{
    std::string xdg = environmentVariable("XDG_CACHE_HOME");
    if (!xdg.empty())
        return xdg;
    std::string home = environmentVariable("HOME");
    return home.empty() ? std::string() : home + "/.cache";
}

std::vector<ToolCandidate> findToolCandidates(std::string_view tool)
{
    std::vector<std::string> paths;
    auto addIfNew = [&](std::string path)
    {
        if (std::find(paths.begin(), paths.end(), path) == paths.end())
            paths.push_back(std::move(path));
    };

    std::string toolchain = toolchainDirectory(toolchainCacheRoot());
    if (!toolchain.empty() && hasTool(toolchain, tool))
        addIfNew(toolchain + "/" + std::string(tool));

    for (const std::string& dir : pathDirectories())
        if (hasTool(dir, tool))
            addIfNew(dir + "/" + std::string(tool));

    std::vector<ToolCandidate> candidates;
    std::vector<std::string> versionFlag{"--version"};
    for (const std::string& path : paths)
    {
        std::string version;
        if (auto result = runProcess(path, versionFlag, ""))
            version = parseToolVersion(result->out);
        candidates.push_back(ToolCandidate{path, std::move(version)});
    }
    return candidates;
}
#endif

std::expected<std::string, std::string> selectTool(std::string_view tool, std::span<const ToolCandidate> candidates)
{
    for (const ToolCandidate& candidate : candidates)
        if (candidate.version == clangFormatVersion)
            return candidate.path;

    std::string error = std::string(tool) + " " + std::string(clangFormatVersion) + " not found";
    if (candidates.empty())
    {
#ifdef _WIN32
        error += "; none in %LOCALAPPDATA%\\toolchains\\llvm-" + std::string(clangFormatVersion) +
                 "\\bin, on PATH, in C:\\Program Files\\LLVM\\bin, or under Visual Studio's VC\\Tools\\Llvm";
#else
        error += "; none in $XDG_CACHE_HOME/toolchains/llvm-" + std::string(clangFormatVersion) +
                 "/bin (or ~/.cache/...), on PATH";
#endif
        return std::unexpected(error);
    }
    error += "; found: ";
    for (std::size_t i = 0; i < candidates.size(); ++i)
    {
        if (i != 0)
            error += ", ";
        error += candidates[i].path + " (" + (candidates[i].version.empty() ? "unknown" : candidates[i].version) + ")";
    }
    return std::unexpected(error);
}

namespace
{
// Splits git's -z output at NUL, its separator between every entry, the last included.
// text: outlives the returned views.
std::vector<std::string_view> splitNulSeparated(std::string_view text)
{
    std::vector<std::string_view> parts;
    for (std::size_t start = 0, nul; (nul = text.find('\0', start)) != std::string_view::npos; start = nul + 1)
        parts.push_back(text.substr(start, nul - start));
    return parts;
}

// `git -C directory rev-parse --show-toplevel` (design "Files and HEAD versions"), whatever its exit
// code, or the error starting git. directory: UTF-8.
std::expected<ProcessResult, std::string> runTopLevel(std::string_view directory)
{
    std::vector<std::string> args = {"-C", std::string(directory), "rev-parse", "--show-toplevel"};
    return runProcess("git", args, "");
}

// The repository root containing directory, or a named error. directory: a directory inside the
// repository, UTF-8.
std::expected<std::string, std::string> repoRoot(std::string_view directory)
{
    auto result = runTopLevel(directory);
    if (!result)
        return std::unexpected(result.error());
    if (result->exitCode != 0)
        return std::unexpected("git failed in " + std::string(directory) + ": " + std::string(trim(result->err)));
    return std::string(trim(result->out));
}

// Runs `git -C root <args...>`, requiring it to start and exit 0. root: the repository root, also
// named in the error. input: the bytes for git's stdin. Returns stdout, or a named error.
std::expected<std::string, std::string> runGitInRoot(const std::string& root, std::vector<std::string> args,
                                                     std::string_view input = "")
{
    std::vector<std::string> full = {"-C", root};
    full.insert(full.end(), args.begin(), args.end());
    auto result = runProcess("git", full, input);
    if (!result)
        return std::unexpected(result.error());
    if (result->exitCode != 0)
        return std::unexpected("git failed in " + root + ": " + std::string(trim(result->err)));
    return result->out;
}
} // namespace

std::string styleForRoot(std::string_view root)
{
    std::string path = std::string(root) + "/.clang-format";
#ifdef _WIN32
    DWORD attributes = GetFileAttributesW(utf8ToUtf16(path).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY))
        return std::string(formatStyle);
#else
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
        return std::string(formatStyle);
#endif
    return "file:" + path;
}

std::expected<std::string, std::string> styleForDirectory(std::string_view directory)
{
    auto result = runTopLevel(directory);
    if (!result)
        return std::unexpected(result.error());
    if (result->exitCode != 0)
        return std::string(formatStyle); // not inside a repository
    return styleForRoot(trim(result->out));
}

std::expected<std::vector<FormatTarget>, std::string> listTrackedFiles(std::string_view directory, bool (*wanted)(std::string_view))
{
    auto root = repoRoot(directory);
    if (!root)
        return std::unexpected(root.error());

    auto listing = runGitInRoot(*root, {"ls-files", "-z"});
    if (!listing)
        return std::unexpected(listing.error());

    std::string style = styleForRoot(*root);
    std::vector<FormatTarget> targets;
    for (std::string_view entry : splitNulSeparated(*listing))
        if (wanted(entry))
            targets.push_back(FormatTarget{*root + "/" + std::string(entry), std::string(), style});
    return targets;
}

namespace {
struct DiffEntry {
    char status;
    std::string path;
    std::optional<std::string> oldPath;
};

std::string pathKey(std::string_view path)
{
#ifdef _WIN32
    return lowered(path);
#else
    return std::string(path);
#endif
}

// `git diff --name-status -z -M HEAD` does not report a conflicted path as "U": it differs from
// HEAD like any other modification (verified with git 2.29.2). Unmerged is a property of the index,
// so `--diff-filter=U` against the index (no HEAD argument) finds those paths instead.
std::expected<WordSet, std::string> readUnmergedKeys(const std::string& root)
{
    auto listing = runGitInRoot(root, { "diff", "--name-only", "--diff-filter=U", "-z" });
    if (!listing)
        return std::unexpected(listing.error());
    WordSet unmergedKeys;
    for (std::string_view token : splitNulSeparated(*listing))
        unmergedKeys.insert(pathKey(token));
    return unmergedKeys;
}

std::expected<std::vector<DiffEntry>, std::string> readDiffEntries(const std::string& root)
{
    auto diffListing = runGitInRoot(root, { "diff", "--name-status", "-z", "-M", "HEAD" });
    if (!diffListing)
        return std::unexpected(diffListing.error());

    std::vector<DiffEntry> entries;
    std::vector<std::string_view> tokens = splitNulSeparated(*diffListing);
    for (std::size_t i = 0; i < tokens.size();) {
        std::string_view status = tokens[i++];
        bool isRename = status.starts_with('R');
        if (status.empty() || i + (isRename ? 2 : 1) > tokens.size())
            return std::unexpected("git diff --name-status gave an entry without its paths in " + root);
        std::optional<std::string> oldPath;
        if (isRename)
            oldPath = std::string(tokens[i++]);
        entries.push_back(DiffEntry{ status[0], std::string(tokens[i++]), std::move(oldPath) });
    }
    return entries;
}

// One `cat-file --batch` process reads every HEAD version needed (design "Files and HEAD
// versions"): its request order fixes the response order, so responses pair back to requests
// positionally without needing to parse the oid it also reports.
std::expected<std::vector<std::string>, std::string> readHeadBlobs(const std::string& root,
                                                                   std::span<const std::string> requests)
{
    std::vector<std::string> heads(requests.size());
    if (requests.empty())
        return heads;

    std::string batchInput;
    for (const std::string& path : requests) {
        if (path.find('\n') != std::string::npos)
            return std::unexpected(path + ": path contains a newline; cat-file --batch cannot look it up");
        batchInput += "HEAD:" + path + "\n";
    }
    auto batch = runGitInRoot(root, { "cat-file", "--batch" }, batchInput);
    if (!batch)
        return std::unexpected(batch.error());

    std::string_view out = *batch;
    std::size_t pos = 0;
    for (std::size_t r = 0; r < requests.size(); ++r) {
        std::size_t lineEnd = out.find('\n', pos);
        if (lineEnd == std::string_view::npos)
            return std::unexpected(requests[r] + ": cat-file --batch gave no header for HEAD:" + requests[r]);
        std::string_view header = out.substr(pos, lineEnd - pos);
        pos = lineEnd + 1;
        if (header.ends_with(" missing"))
            return std::unexpected(requests[r] + ": HEAD:" + requests[r] + " is missing");

        std::size_t firstSpace = header.find(' ');
        std::size_t secondSpace =
            firstSpace == std::string_view::npos ? std::string_view::npos : header.find(' ', firstSpace + 1);
        if (firstSpace == std::string_view::npos || secondSpace == std::string_view::npos)
            return std::unexpected(requests[r] + ": cat-file --batch gave an unrecognised header");
        std::string_view type = header.substr(firstSpace + 1, secondSpace - firstSpace - 1);
        if (type != "blob")
            return std::unexpected(requests[r] + ": HEAD version is a " + std::string(type) + ", not a blob");

        std::size_t size = 0;
        for (char c : header.substr(secondSpace + 1)) {
            if (c < '0' || c > '9')
                return std::unexpected(requests[r] + ": cat-file --batch gave a malformed size");
            size = size * 10 + static_cast<std::size_t>(c - '0');
        }
        if (pos + size >= out.size() || out[pos + size] != '\n')
            return std::unexpected(requests[r] + ": cat-file --batch gave fewer bytes than its header promised");
        heads[r] = std::string(out.substr(pos, size));
        pos += size + 1;
    }
    return heads;
}

std::expected<std::vector<FormatTarget>, std::string> listChangedTargetsForPaths(std::string_view command,
                                                                                 std::span<const std::string> paths)
{
    struct PathItem {
        std::size_t index;
        std::string relPath;
    };
    struct RepoGroup {
        std::string root;
        std::string canonRoot;
        std::vector<PathItem> items;
    };

    std::unordered_map<std::string, std::string> dirToRoot;
    std::unordered_map<std::string, std::size_t> rootToGroup;
    std::vector<RepoGroup> groups;

    for (std::size_t i = 0; i < paths.size(); ++i) {
        const std::string& path = paths[i];
        std::error_code ec;
        std::filesystem::path absPath = std::filesystem::absolute(pathFromUtf8(path), ec);
        if (ec)
            return std::unexpected(path + ": " + ec.message());
        absPath = absPath.lexically_normal();
        std::filesystem::path parentPath = absPath.parent_path();
        std::string directory = parentPath.empty() ? std::string(".") : pathToUtf8(parentPath);

        auto rootIt = dirToRoot.find(directory);
        if (rootIt == dirToRoot.end()) {
            auto found = repoRoot(directory);
            if (!found)
                return std::unexpected(found.error());
            rootIt = dirToRoot.emplace(directory, std::move(*found)).first;
        }
        const std::string& root = rootIt->second;

        auto [groupIt, inserted] = rootToGroup.emplace(root, groups.size());
        if (inserted) {
            auto canonRootPath = std::filesystem::weakly_canonical(pathFromUtf8(root), ec);
            std::string canonRoot = ec ? root : pathToUtf8(canonRootPath);
            groups.push_back(RepoGroup{ root, std::move(canonRoot), {} });
        }
        RepoGroup& group = groups[groupIt->second];

        auto canonParent = std::filesystem::weakly_canonical(parentPath, ec);
        std::filesystem::path settled = (ec ? parentPath : canonParent) / absPath.filename();
        auto rel = underRoot(pathToUtf8(settled), group.canonRoot);
        if (!rel) {
            std::string message = path;
            message += ": path is outside repository ";
            message += root;
            return std::unexpected(std::move(message));
        }
        group.items.push_back(PathItem{ i, std::move(*rel) });
    }

    std::vector<FormatTarget> targets(paths.size());
    for (const RepoGroup& group : groups) {
        std::string style = command == "format" ? styleForRoot(group.root) : std::string();

        auto unmergedKeys = readUnmergedKeys(group.root);
        if (!unmergedKeys)
            return std::unexpected(unmergedKeys.error());
        for (const PathItem& item : group.items)
            if (unmergedKeys->contains(pathKey(item.relPath)))
                return std::unexpected(item.relPath + ": unresolved merge conflict; resolve it first");

        auto entries = readDiffEntries(group.root);
        if (!entries)
            return std::unexpected(entries.error());
        std::unordered_map<std::string, const DiffEntry*> diffMap;
        for (const DiffEntry& entry : *entries)
            diffMap.emplace(pathKey(entry.path), &entry);

        bool needTracked = false;
        for (const PathItem& item : group.items) {
            if (!diffMap.contains(pathKey(item.relPath))) {
                needTracked = true;
                break;
            }
        }

        std::unordered_map<std::string, std::string> trackedMap;
        if (needTracked) {
            auto listing = runGitInRoot(group.root, { "ls-files", "-z" });
            if (!listing)
                return std::unexpected(listing.error());
            for (std::string_view entry : splitNulSeparated(*listing))
                trackedMap.emplace(pathKey(entry), std::string(entry));
        }

        std::vector<std::string> requests;
        std::vector<std::pair<std::size_t, std::size_t>> requestOwners; // target index, request index
        for (const PathItem& item : group.items) {
            std::string key = pathKey(item.relPath);
            std::optional<std::string> headPath;
            if (auto it = diffMap.find(key); it != diffMap.end()) {
                const DiffEntry* entry = it->second;
                if (entry->status == 'R')
                    headPath = entry->oldPath;
                else if (entry->status != 'A' && entry->status != 'D')
                    headPath = entry->path;
            } else if (auto trackedIt = trackedMap.find(key); trackedIt != trackedMap.end()) {
                headPath = trackedIt->second;
            }

            if (headPath) {
                requestOwners.emplace_back(item.index, requests.size());
                requests.push_back(std::move(*headPath));
            }
            targets[item.index] = FormatTarget{ paths[item.index], std::string(), style };
        }

        auto heads = readHeadBlobs(group.root, requests);
        if (!heads)
            return std::unexpected(heads.error());
        for (const auto& [targetIndex, requestIndex] : requestOwners)
            targets[targetIndex].base = std::move((*heads)[requestIndex]);
    }
    return targets;
}
} // namespace

std::expected<std::vector<FormatTarget>, std::string> listChangedFiles(std::string_view directory, bool (*wanted)(std::string_view))
{
    auto root = repoRoot(directory);
    if (!root)
        return std::unexpected(root.error());
    std::string style = styleForRoot(*root);

    auto unmergedKeys = readUnmergedKeys(*root);
    if (!unmergedKeys)
        return std::unexpected(unmergedKeys.error());

    auto entries = readDiffEntries(*root);
    if (!entries)
        return std::unexpected(entries.error());

    // One entry per changed file: path is the target's final path; headPath is what to ask
    // `cat-file` for, or nullopt for an added file, which has no HEAD version.
    struct Pending
    {
        std::string path;
        std::optional<std::string> headPath;
    };
    std::vector<Pending> pending;

    for (DiffEntry& entry : *entries) {
        if (!wanted(entry.path))
            continue;
        if (unmergedKeys->contains(pathKey(entry.path)))
            return std::unexpected(entry.path + ": unresolved merge conflict; resolve it first");

        if (entry.status == 'D')
            continue;
        if (entry.status == 'A')
            pending.push_back(Pending{ std::move(entry.path), std::nullopt });
        else if (entry.status == 'R')
            pending.push_back(Pending{ std::move(entry.path), std::move(entry.oldPath) });
        else
        {
            std::optional<std::string> headPath = entry.path; // path's own HEAD version, same path
            pending.push_back(Pending{ std::move(entry.path), std::move(headPath) });
        }
    }

    auto untrackedListing = runGitInRoot(*root, {"ls-files", "-z", "--others", "--exclude-standard"});
    if (!untrackedListing)
        return std::unexpected(untrackedListing.error());
    std::vector<std::string> untracked;
    for (std::string_view entry : splitNulSeparated(*untrackedListing))
        if (wanted(entry))
            untracked.push_back(std::string(entry));

    std::vector<std::string> requests;
    for (const Pending& item : pending)
        if (item.headPath)
            requests.push_back(*item.headPath);

    auto heads = readHeadBlobs(*root, requests);
    if (!heads)
        return std::unexpected(heads.error());

    std::vector<FormatTarget> targets;
    targets.reserve(pending.size() + untracked.size());
    std::size_t nextHead = 0;
    for (Pending& item : pending)
    {
        std::string base = item.headPath ? std::move((*heads)[nextHead++]) : std::string();
        targets.push_back(FormatTarget{*root + "/" + std::move(item.path), std::move(base), style});
    }
    for (std::string& path : untracked)
        targets.push_back(FormatTarget{*root + "/" + std::move(path), std::string(), style});
    return targets;
}

namespace
{
#ifdef _WIN32
// Writes all of bytes to handle in <=1 MiB chunks. Returns true on success, false (with
// GetLastError set by the failing WriteFile) otherwise.
bool writeAll(HANDLE handle, std::string_view bytes)
{
    const char* data = bytes.data();
    std::size_t remaining = bytes.size();
    while (remaining > 0)
    {
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(handle, data, chunk, &written, nullptr))
            return false;
        data += written;
        remaining -= written;
    }
    return true;
}
#else
// Writes all of bytes to fd. Returns true on success, false (with errno set by the failing write)
// otherwise.
bool writeAll(int fd, std::string_view bytes)
{
    const char* data = bytes.data();
    std::size_t remaining = bytes.size();
    while (remaining > 0)
    {
        ssize_t written = write(fd, data, remaining);
        if (written < 0)
        {
            if (errno == EINTR)
                continue;
            return false;
        }
        data += written;
        remaining -= static_cast<std::size_t>(written);
    }
    return true;
}
#endif
} // namespace

std::expected<std::string, std::string> readFile(std::string_view path)
{
#ifdef _WIN32
    std::wstring widePath = utf8ToUtf16(path);
    HANDLE handle = CreateFileW(widePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return std::unexpected("cannot read " + std::string(path) + ": Windows error " + std::to_string(GetLastError()));

    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(handle, &size) != 0;
    std::string contents;
    if (ok)
    {
        // resize_and_overwrite: the bytes are read straight into the string, never zero-filled
        // first (a zero-filling resize was a pass over every byte of every file before the read
        // wrote them).
        contents.resize_and_overwrite(static_cast<std::size_t>(size.QuadPart), [&](char* data, std::size_t length) {
            std::size_t totalRead = 0;
            while (ok && totalRead < length) {
                DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(length - totalRead, 1u << 30));
                DWORD bytesRead = 0;
                ok = ReadFile(handle, data + totalRead, chunk, &bytesRead, nullptr) != 0 && bytesRead > 0;
                totalRead += bytesRead;
            }
            return totalRead;
        });
    }
    DWORD error = ok ? 0 : GetLastError();
    CloseHandle(handle);
    if (!ok)
        return std::unexpected("cannot read " + std::string(path) + ": Windows error " + std::to_string(error));
    return contents;
#else
    std::string pathOwned(path);
    int fd = open(pathOwned.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return std::unexpected("cannot read " + pathOwned + ": " + std::strerror(errno));

    struct stat info{};
    bool ok = fstat(fd, &info) == 0;
    std::string contents;
    std::size_t totalRead = 0;
    if (ok)
    {
        // st_size is only a first guess: /proc files report 0 and a growing file can outrun it, so
        // read until read() returns 0 (forge watch read /proc/<pid>/stat as empty and called live
        // processes dead).
        contents.resize(static_cast<std::size_t>(info.st_size) + 1);
        while (true) {
            if (totalRead == contents.size())
                contents.resize(std::max<std::size_t>(contents.size() * 2, 4096));
            ssize_t n = read(fd, contents.data() + totalRead, contents.size() - totalRead);
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                ok = false;
                break;
            }
            if (n == 0)
                break;
            totalRead += static_cast<std::size_t>(n);
        }
    }
    int error = ok ? 0 : errno;
    close(fd);
    if (!ok)
        return std::unexpected("cannot read " + pathOwned + ": " + std::strerror(error));
    contents.resize(totalRead);
    return contents;
#endif
}

MappedFile::MappedFile(MappedFile&& other) noexcept : data_(other.data_), size_(other.size_)
{
    other.data_ = nullptr;
    other.size_ = 0;
}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept
{
    if (this != &other)
    {
        unmap();
        data_ = other.data_;
        size_ = other.size_;
        other.data_ = nullptr;
        other.size_ = 0;
    }
    return *this;
}

MappedFile::~MappedFile()
{
    unmap();
}

void MappedFile::unmap() noexcept
{
    if (data_ == nullptr)
        return;
#ifdef _WIN32
    UnmapViewOfFile(data_);
#else
    munmap(data_, size_);
#endif
    data_ = nullptr;
}

std::expected<MappedFile, std::string> mapFile(std::string_view path)
{
#ifdef _WIN32
    std::wstring widePath = utf8ToUtf16(path);
    HANDLE file = CreateFileW(widePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return std::unexpected("cannot read " + std::string(path) + ": Windows error " + std::to_string(GetLastError()));

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size))
    {
        DWORD error = GetLastError();
        CloseHandle(file);
        return std::unexpected("cannot read " + std::string(path) + ": Windows error " + std::to_string(error));
    }
    MappedFile mapped;
    if (size.QuadPart == 0) // Windows refuses a zero-length mapping
    {
        CloseHandle(file);
        return mapped;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping == nullptr)
    {
        DWORD error = GetLastError();
        CloseHandle(file);
        return std::unexpected("cannot read " + std::string(path) + ": Windows error " + std::to_string(error));
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    DWORD error = view == nullptr ? GetLastError() : 0;
    CloseHandle(mapping); // the view keeps the mapping alive
    CloseHandle(file);
    if (view == nullptr)
        return std::unexpected("cannot read " + std::string(path) + ": Windows error " + std::to_string(error));
    mapped.data_ = view;
    mapped.size_ = static_cast<std::size_t>(size.QuadPart);
    return mapped;
#else
    std::string pathOwned(path);
    int fd = open(pathOwned.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return std::unexpected("cannot read " + pathOwned + ": " + std::strerror(errno));

    struct stat info{};
    if (fstat(fd, &info) != 0)
    {
        int error = errno;
        close(fd);
        return std::unexpected("cannot read " + pathOwned + ": " + std::strerror(error));
    }
    MappedFile mapped;
    if (info.st_size == 0) // nothing to map; bytes() is already an empty view
    {
        close(fd);
        return mapped;
    }
    void* view = mmap(nullptr, static_cast<std::size_t>(info.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    int error = view == MAP_FAILED ? errno : 0;
    close(fd);
    if (view == MAP_FAILED)
        return std::unexpected("cannot read " + pathOwned + ": " + std::strerror(error));
    mapped.data_ = view;
    mapped.size_ = static_cast<std::size_t>(info.st_size);
    return mapped;
#endif
}

FileStatMeta statFileMeta(std::string_view path)
{
    FileStatMeta meta;
#ifdef _WIN32
    std::filesystem::path fsPath = pathFromUtf8(path);
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (!GetFileAttributesExW(fsPath.c_str(), GetFileExInfoStandard, &attr) ||
        (attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        return meta;
    meta.exists = true;
    meta.size = (static_cast<std::uint64_t>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
    meta.mtimeTicks = static_cast<std::int64_t>(
        (static_cast<std::uint64_t>(attr.ftLastWriteTime.dwHighDateTime) << 32) | attr.ftLastWriteTime.dwLowDateTime);
    return meta;
#else
    std::error_code ec;
    std::filesystem::path fsPath = pathFromUtf8(path);
    if (!std::filesystem::is_regular_file(fsPath, ec) || ec)
        return meta;
    auto sz = std::filesystem::file_size(fsPath, ec);
    if (ec)
        return meta;
    auto mt = std::filesystem::last_write_time(fsPath, ec);
    if (ec)
        return meta;
    meta.exists = true;
    meta.size = sz;
    meta.mtimeTicks = static_cast<std::int64_t>(mt.time_since_epoch().count());
    return meta;
#endif
}

std::int64_t currentFileTimeTicks()
{
#ifdef _WIN32
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
#else
    timespec now{};
    clock_gettime(CLOCK_REALTIME_COARSE, &now);
    const std::chrono::sys_time<std::chrono::nanoseconds> system{ std::chrono::seconds(now.tv_sec) +
                                                                  std::chrono::nanoseconds(now.tv_nsec) };
    using FileClock = std::filesystem::file_time_type::clock;
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<FileClock::duration>(FileClock::from_sys(system).time_since_epoch()).count());
#endif
}

std::expected<std::vector<std::string>, std::string> parseDependencyFile(std::string_view text)
{
    std::vector<std::string> prerequisites;
    std::unordered_set<std::string> named;
    std::vector<std::string> tokens; // the current rule's
    std::string current;
    bool inToken = false;
    bool sawRule = false;
    std::size_t line = 1;
    std::size_t ruleLine = 1;
    auto endToken = [&] {
        if (inToken)
            tokens.push_back(std::move(current));
        current.clear();
        inToken = false;
    };
    auto endRule = [&]() -> std::expected<void, std::string> {
        endToken();
        if (tokens.empty())
            return {};
        std::size_t separator = 0;
        while (separator < tokens.size() && !tokens[separator].ends_with(':'))
            ++separator;
        if (separator == tokens.size())
            return std::unexpected("line " + std::to_string(ruleLine) + ": no ':' ends a token after the targets");
        sawRule = true;
        for (std::size_t i = separator + 1; i < tokens.size(); ++i) {
            if (named.insert(tokens[i]).second)
                prerequisites.push_back(std::move(tokens[i]));
        }
        tokens.clear();
        return {};
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\\') {
            std::size_t end = i;
            while (end < text.size() && text[end] == '\\')
                ++end;
            const std::size_t count = end - i;
            const char next = end < text.size() ? text[end] : '\0';
            const bool newline = next == '\n' || (next == '\r' && end + 1 < text.size() && text[end + 1] == '\n');
            if (next == ' ') {
                current.append(count / 2, '\\');
                inToken = inToken || count >= 2;
                if (count % 2 == 1) {
                    current += ' ';
                    inToken = true;
                    i = end;
                } else {
                    i = end - 1; // the space ends the name on the next pass
                }
            } else if (next == '#') {
                current.append(count - 1, '\\');
                current += '#';
                inToken = true;
                i = end;
            } else if (newline) {
                // A continuation: the name ends and the rule goes on.
                current.append(count - 1, '\\');
                inToken = inToken || count >= 2;
                endToken();
                i = next == '\r' ? end + 1 : end;
                ++line;
            } else {
                current.append(count, '\\');
                inToken = true;
                i = end - 1;
            }
        } else if (c == '$' && i + 1 < text.size() && text[i + 1] == '$') {
            current += '$';
            inToken = true;
            ++i;
        } else if (c == '\n') {
            if (auto ended = endRule(); !ended)
                return std::unexpected(ended.error());
            ruleLine = ++line;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            endToken();
        } else {
            current += c;
            inToken = true;
        }
    }
    if (auto ended = endRule(); !ended)
        return std::unexpected(ended.error());
    if (!sawRule)
        return std::unexpected("no rule: no target followed by ':'");
    return prerequisites;
}

std::string uniqueSuffix()
{
    // Seeded with 128 random bits: one random_device value has 32, and two threads seeded alike
    // (chance 2^-32 for each pair) would pick the same names.
    static thread_local std::mt19937_64 generator = [] {
        std::random_device device;
        std::seed_seq seed{ device(), device(), device(), device() };
        return std::mt19937_64(seed);
    }();
    char buffer[17];
    std::snprintf(buffer, sizeof buffer, "%016llx", static_cast<unsigned long long>(generator()));
    return buffer;
}

#ifdef _WIN32
// What is left of the process's `replaceHoldBound`, in steady_clock ticks; atomic, as format's
// workers replace files at once and each takes its own waiting from it.
static std::atomic<std::chrono::steady_clock::rep> replaceHoldLeft{
    std::chrono::duration_cast<std::chrono::steady_clock::duration>(replaceHoldBound).count()
};

void resetReplaceHoldBudget()
{
    replaceHoldLeft = std::chrono::duration_cast<std::chrono::steady_clock::duration>(replaceHoldBound).count();
}

// What each code leaves on disk, as the `ReplaceFileW` documentation gives it with no backup name
// (learn.microsoft.com, "ReplaceFileW function (winbase.h)", Return value), decides what is done:
// - 1176 `ERROR_UNABLE_TO_MOVE_REPLACEMENT`: "The replacement file could not be renamed. If
//   lpBackupFileName was specified, the replaced and replacement files retain their original file
//   names. Otherwise, the replaced file no longer exists and the replacement file exists under its
//   original name." The target is gone and temp holds the only copy of the new contents, so temp is
//   moved onto the target, and kept if that fails.
// - 1177 `ERROR_UNABLE_TO_MOVE_REPLACEMENT_2`: "The replacement file could not be moved. The
//   replacement file still exists under its original name; however, it has inherited the file
//   streams and attributes from the file it is replacing. The file to be replaced still exists with
//   a different name. If lpBackupFileName is specified, it will be the name of the replaced file."
//   The target's name is free and temp is the finished replacement, as after 1176, so the same move
//   ends the replace. With no backup name the documentation gives no name for the old file, so it
//   is left where `ReplaceFileW` put it.
// - Any other code: "If any other error is returned, such as ERROR_INVALID_PARAMETER, the replaced
//   and replacement files will retain their original file names." The target is untouched, so temp
//   can go.
// Of those other codes, a hold by another process is waited out: 32 `ERROR_SHARING_VIOLATION`, which
// a holder that opened the target without FILE_SHARE_DELETE gave in a probe (a 1,609 ms hold made
// on purpose), and 1175 `ERROR_UNABLE_TO_REMOVE_REPLACED`, which failed `forge plan run` twice in
// the field and was not reproduced (`replaceHoldBound`). And 5 `ERROR_ACCESS_DENIED` unless the
// target is read-only, which fails at once: a probe on a 16-core `Ryzen AI MAX+ PRO 395` (Windows 11,
// NTFS) gave 5 for a target another handle had set to delete on close (`FileDispositionInfo`),
// and `GetFileAttributesW` failed on it with 5 too. Once that handle closed the target was gone,
// and `ReplaceFileW` gave 2 `ERROR_FILE_NOT_FOUND`, which fails at once as any other code: the
// file was deleted by its holder, not by the replace. A target mapped into memory (a view kept, its
// handles closed, read-only or read-write) gave no error there: the replace succeeded, so nothing
// is waited for it.
// The wait comes from the process's budget, so that a lasting hold costs the whole process
// `replaceHoldBound` once, not each file; once it is spent a hold fails at once.
std::optional<std::expected<void, std::string>> settleReplaceFailure(unsigned long error, const std::wstring& target,
                                                                     const std::wstring& temp, ReplaceHoldWait& wait)
{
    if (error == ERROR_UNABLE_TO_MOVE_REPLACEMENT || error == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2) {
        if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING))
            return std::expected<void, std::string>{};
        const DWORD moveError = GetLastError();
        return std::unexpected("cannot write " + utf16ToUtf8(target) + ": Windows error " + std::to_string(error) +
                               ", which left no file there, and moving the new contents there failed: Windows error " +
                               std::to_string(moveError) + "; they are kept in " + utf16ToUtf8(temp));
    }
    bool held = error == ERROR_SHARING_VIOLATION || error == ERROR_UNABLE_TO_REMOVE_REPLACED;
    if (error == ERROR_ACCESS_DENIED) {
        const DWORD attributes = GetFileAttributesW(target.c_str()); // fails, with 5, on a delete-pending file
        held = attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_READONLY) == 0;
    }
    if (!held) {
        DeleteFileW(temp.c_str());
        return std::unexpected("cannot write " + utf16ToUtf8(target) + ": Windows error " + std::to_string(error));
    }
    const auto now = std::chrono::steady_clock::now();
    const auto spent = (now - wait.charged).count();
    wait.charged = now;
    if (replaceHoldLeft.fetch_sub(spent, std::memory_order_relaxed) - spent <= 0) {
        DeleteFileW(temp.c_str());
        return std::unexpected("cannot write " + utf16ToUtf8(target) + ": Windows error " + std::to_string(error) +
                               ", the file still held by another process after " +
                               std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - wait.start).count()) +
                               " ms, and the process's " + std::to_string(replaceHoldBound.count()) +
                               " ms budget for waiting on held files ran out");
    }
    if (!wait.timer)
        wait.timer = createFineTimer();
    LARGE_INTEGER due{};
    due.QuadPart = -10000LL * replaceHoldStep.count(); // relative, in 100 ns units
    if (!wait.timer || !SetWaitableTimer(wait.timer.value, &due, 0, nullptr, nullptr, FALSE) ||
        WaitForSingleObject(wait.timer.value, INFINITE) != WAIT_OBJECT_0) {
        const DWORD timerError = GetLastError();
        DeleteFileW(temp.c_str());
        return std::unexpected("cannot write " + utf16ToUtf8(target) + ": Windows error " + std::to_string(error) +
                               ", and no timer to wait for a retry: Windows error " + std::to_string(timerError));
    }
    return std::nullopt;
}
#endif

std::expected<void, std::string> replaceFileContents(std::string_view path, std::string_view bytes)
{
    // A name that cannot collide with another writer's, so no coordination with other forge runs is
    // needed; random rather than a process id, which a later process can reuse while a killed run's
    // temporary file is still there.
#ifdef _WIN32
    std::string tempPath = std::string(path) + ".forge-" + uniqueSuffix() + ".tmp";
    std::wstring wideTemp = utf8ToUtf16(tempPath);

    HANDLE handle = CreateFileW(wideTemp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return std::unexpected("cannot write " + std::string(path) + ": Windows error " + std::to_string(GetLastError()));

    bool ok = writeAll(handle, bytes);
    if (ok)
        ok = FlushFileBuffers(handle) != 0;
    DWORD error = ok ? 0 : GetLastError();
    CloseHandle(handle);

    if (!ok)
    {
        DeleteFileW(wideTemp.c_str());
        return std::unexpected("cannot write " + std::string(path) + ": Windows error " + std::to_string(error));
    }
    const std::wstring wideTarget = utf8ToUtf16(path);
    ReplaceHoldWait wait;
    while (!ReplaceFileW(wideTarget.c_str(), wideTemp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr))
        if (auto settled = settleReplaceFailure(GetLastError(), wideTarget, wideTemp, wait))
            return *std::move(settled);
    return {};
#else
    std::string pathOwned(path);
    struct stat original{};
    if (stat(pathOwned.c_str(), &original) != 0)
        return std::unexpected("cannot write " + pathOwned + ": " + std::strerror(errno));

    std::string tempPath = pathOwned + ".forge-" + uniqueSuffix() + ".tmp";
    int fd = open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return std::unexpected("cannot write " + pathOwned + ": " + std::strerror(errno));

    // fchmod to the original file's mode: rename (unlike ReplaceFileW) keeps the replacement file's
    // own mode, not the target's, so without this a file's permissions would drift to 0600 on every
    // format.
    bool ok = writeAll(fd, bytes);
    if (ok)
        ok = fchmod(fd, original.st_mode & 07777) == 0;
    if (ok)
        ok = fsync(fd) == 0;
    int error = ok ? 0 : errno;
    close(fd);

    if (ok)
    {
        ok = rename(tempPath.c_str(), pathOwned.c_str()) == 0;
        if (!ok)
            error = errno;
    }
    if (!ok)
    {
        unlink(tempPath.c_str());
        return std::unexpected("cannot write " + pathOwned + ": " + std::strerror(error));
    }
    return {};
#endif
}

std::expected<void, std::string> writeFileAtomically(std::string_view path, std::string_view bytes)
{
    std::ofstream initial(pathFromUtf8(path), std::ios::binary | std::ios::app);
    initial.close();
    if (!initial)
        return std::unexpected("cannot create " + std::string(path));
    return replaceFileContents(path, bytes);
}

std::expected<TempDirectory, std::string> createTempDirectory(std::string_view prefix)
{
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec)
        return std::unexpected("cannot locate temporary directory: " + ec.message());
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto path = base / (std::string(prefix) + "-" + std::to_string(stamp) + "-" + std::to_string(attempt));
        if (std::filesystem::create_directory(path, ec))
            return TempDirectory{ std::move(path) };
        if (ec)
            return std::unexpected("cannot create temporary directory: " + ec.message());
    }
    return std::unexpected("cannot reserve a unique temporary directory");
}

std::expected<void, std::string> replaceFileContentsIfUnchanged(std::string_view path, std::string_view expected,
                                                                std::string_view bytes)
{
    auto current = readFile(path);
    if (!current)
        return std::unexpected(current.error());
    if (*current != expected)
        return std::unexpected(std::string(path) + " changed on disk after it was read; not written");
    return replaceFileContents(path, bytes);
}

// --- graph algorithms ---

std::vector<std::vector<std::size_t>> stronglyConnectedComponents(const std::vector<std::vector<std::size_t>>& adj)
{
    const std::size_t n = adj.size();
    constexpr std::size_t unvisited = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> disc(n, unvisited), low(n, 0);
    std::vector<bool> onStack(n, false);
    std::vector<std::size_t> tarjanStack;
    tarjanStack.reserve(n);
    std::size_t timer = 0;

    struct Frame {
        std::size_t u;
        std::size_t nextEdge;
    };
    std::vector<Frame> callStack;
    callStack.reserve(n);

    std::vector<std::vector<std::size_t>> components;
    for (std::size_t root = 0; root < n; ++root) {
        if (disc[root] != unvisited)
            continue;
        disc[root] = low[root] = timer++;
        tarjanStack.push_back(root);
        onStack[root] = true;
        callStack.push_back({ root, 0 });

        while (!callStack.empty()) {
            Frame& f = callStack.back();
            std::size_t u = f.u;
            if (f.nextEdge < adj[u].size()) {
                std::size_t v = adj[u][f.nextEdge++];
                if (disc[v] == unvisited) {
                    disc[v] = low[v] = timer++;
                    tarjanStack.push_back(v);
                    onStack[v] = true;
                    callStack.push_back({ v, 0 });
                } else if (onStack[v]) {
                    low[u] = std::min(low[u], disc[v]);
                }
            } else {
                callStack.pop_back();
                if (!callStack.empty()) {
                    std::size_t p = callStack.back().u;
                    low[p] = std::min(low[p], low[u]);
                }
                if (low[u] == disc[u]) {
                    std::vector<std::size_t> comp;
                    while (true) {
                        std::size_t w = tarjanStack.back();
                        tarjanStack.pop_back();
                        onStack[w] = false;
                        comp.push_back(w);
                        if (w == u)
                            break;
                    }
                    std::sort(comp.begin(), comp.end());
                    components.push_back(std::move(comp));
                }
            }
        }
    }
    return components;
}

Dinic::Dinic(std::size_t nodes) : n(nodes), adj(nodes), level(nodes, -1), ptr(nodes, 0) {}

void Dinic::addEdge(std::size_t u, std::size_t v, i128 cap, bool unlimited)
{
    std::size_t a = adj[u].size();
    std::size_t b = adj[v].size();
    adj[u].push_back({ v, b, unlimited ? 0 : cap, unlimited });
    adj[v].push_back({ u, a, 0, false });
}

bool Dinic::hasUnlimitedPath(std::size_t s, std::size_t t) const
{
    std::vector<bool> vis(n, false);
    std::queue<std::size_t> q;
    vis[s] = true;
    q.push(s);
    while (!q.empty()) {
        std::size_t u = q.front();
        q.pop();
        if (u == t)
            return true;
        for (const Arc& e : adj[u]) {
            if (e.unlimited && !vis[e.to]) {
                vis[e.to] = true;
                q.push(e.to);
            }
        }
    }
    return false;
}

bool Dinic::bfs(std::size_t s, std::size_t t)
{
    std::fill(level.begin(), level.end(), -1);
    std::queue<std::size_t> q;
    level[s] = 0;
    q.push(s);
    while (!q.empty()) {
        std::size_t u = q.front();
        q.pop();
        for (const Arc& e : adj[u]) {
            if ((e.unlimited || e.cap > 0) && level[e.to] == -1) {
                level[e.to] = level[u] + 1;
                q.push(e.to);
            }
        }
    }
    return level[t] != -1;
}

// Iterative blocking-flow augmentation (avoids call-stack overflow on deep 10k+ chains).
i128 Dinic::pushFlow(std::size_t s, std::size_t t)
{
    struct Frame {
        std::size_t u;
        std::size_t edgeIdx;
        i128 pushed;
        bool pushedUnlimited;
    };
    std::vector<Frame> st;
    st.push_back({ s, 0, 0, true });
    while (!st.empty()) {
        std::size_t u = st.back().u;
        if (u == t) {
            i128 tr = st.back().pushed;
            for (std::size_t k = 1; k < st.size(); ++k) {
                std::size_t p = st[k - 1].u;
                Arc& e = adj[p][st[k].edgeIdx];
                if (!e.unlimited)
                    e.cap -= tr;
                adj[e.to][e.rev].cap += tr;
            }
            return tr;
        }
        bool advanced = false;
        while (ptr[u] < adj[u].size()) {
            std::size_t cid = ptr[u];
            Arc& e = adj[u][cid];
            if (level[e.to] != level[u] + 1 || (!e.unlimited && e.cap <= 0)) {
                ++ptr[u];
                continue;
            }
            bool nextUnlimited = st.back().pushedUnlimited && e.unlimited;
            i128 nextCap = st.back().pushed;
            if (!e.unlimited)
                nextCap = st.back().pushedUnlimited ? e.cap : std::min(st.back().pushed, e.cap);
            st.push_back({ e.to, cid, nextCap, nextUnlimited });
            advanced = true;
            break;
        }
        if (!advanced) {
            st.pop_back();
            if (!st.empty())
                ++ptr[st.back().u];
        }
    }
    return 0;
}

i128 Dinic::maxFlow(std::size_t s, std::size_t t)
{
    i128 flow = 0;
    while (bfs(s, t)) {
        std::fill(ptr.begin(), ptr.end(), 0);
        while (true) {
            i128 pushed = pushFlow(s, t);
            if (pushed == 0)
                break;
            flow += pushed;
        }
    }
    return flow;
}

std::vector<bool> Dinic::residualReachable(std::size_t s) const
{
    std::vector<bool> vis(n, false);
    std::queue<std::size_t> q;
    vis[s] = true;
    q.push(s);
    while (!q.empty()) {
        std::size_t u = q.front();
        q.pop();
        for (const Arc& e : adj[u]) {
            if ((e.unlimited || e.cap > 0) && !vis[e.to]) {
                vis[e.to] = true;
                q.push(e.to);
            }
        }
    }
    return vis;
}

std::vector<std::size_t> topologicalOrder(const std::vector<std::vector<std::size_t>>& succs, std::span<const std::size_t> rank)
{
    const std::size_t n = succs.size();
    if (rank.size() != n)
        throw std::invalid_argument("topologicalOrder: one rank per node is required");
    std::vector<std::size_t> indegree(n, 0);
    for (const auto& next : succs)
        for (std::size_t v : next)
            ++indegree[v];
    using Key = std::pair<std::size_t, std::size_t>; // rank, node
    std::priority_queue<Key, std::vector<Key>, std::greater<Key>> ready;
    for (std::size_t v = 0; v < n; ++v)
        if (indegree[v] == 0)
            ready.push({ rank[v], v });
    std::vector<std::size_t> order;
    order.reserve(n);
    while (!ready.empty()) {
        const std::size_t u = ready.top().second;
        ready.pop();
        order.push_back(u);
        for (std::size_t v : succs[u])
            if (--indegree[v] == 0)
                ready.push({ rank[v], v });
    }
    if (order.size() != n)
        throw std::invalid_argument("topologicalOrder: the graph has a cycle");
    return order;
}

std::vector<std::size_t> immediateDominators(const std::vector<std::vector<std::size_t>>& succs, std::size_t root)
{
    const std::size_t n = succs.size();
    if (root >= n)
        throw std::out_of_range("immediateDominators: root is not a node of the graph");

    // Iterative depth-first search from the root: `order` is the finishing order, `number` each
    // node's place in it.
    std::vector<std::size_t> order;
    std::vector<std::size_t> number(n, dominatorUnreachable);
    std::vector<bool> seen(n, false);
    std::vector<std::pair<std::size_t, std::size_t>> stack{ { root, 0 } }; // node, next edge
    seen[root] = true;
    while (!stack.empty()) {
        auto& [u, next] = stack.back();
        if (next < succs[u].size()) {
            std::size_t v = succs[u][next++];
            if (!seen[v]) {
                seen[v] = true;
                stack.push_back({ v, 0 });
            }
        } else {
            number[u] = order.size();
            order.push_back(u);
            stack.pop_back();
        }
    }

    // Predecessors among the reached nodes (an unreached node never constrains a reached one).
    std::vector<std::vector<std::size_t>> preds(n);
    for (std::size_t u : order) {
        for (std::size_t v : succs[u])
            preds[v].push_back(u);
    }

    std::vector<std::size_t> idom(n, dominatorUnreachable);
    idom[root] = root;
    auto intersect = [&](std::size_t a, std::size_t b) {
        while (a != b) {
            while (number[a] < number[b])
                a = idom[a];
            while (number[b] < number[a])
                b = idom[b];
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t i = order.size() - 1; i-- > 0;) { // reverse finishing order, skipping the root
            std::size_t v = order[i];
            std::size_t best = dominatorUnreachable;
            for (std::size_t p : preds[v]) {
                if (idom[p] != dominatorUnreachable)
                    best = best == dominatorUnreachable ? p : intersect(p, best);
            }
            if (idom[v] != best) {
                idom[v] = best;
                changed = true;
            }
        }
    }
    return idom;
}

// --- forge-machine-1 files (`forge hardware measure` writes, `forge opt --machine` reads) ---

std::string machineModelJson(const MachineModel& model)
{
    JsonWriter json;
    json.beginObject().key("schema").string("forge-machine-1");
    json.key("cpu").beginObject().key("name").string(model.cpuName).key("logical").integer(model.logical).endObject();
    json.key("clock").beginObject().key("cyclesPerSecond").number(model.cyclesPerSecond, 0);
    json.key("method").string(model.clockMethod).endObject();
    json.key("ops").beginObject();
    for (const MachineOp& op : model.ops)
        json.key(op.name).beginObject().key("latency").number(op.latency, 3).key("perCycle").number(op.perCycle, 3).endObject();
    json.endObject();
    if (model.issuePerCycle)
        json.key("issue").beginObject().key("perCycle").number(*model.issuePerCycle, 3).endObject();
    for (const MachineCache& cache : model.caches)
        if (cache.latencyCycles) {
            json.key("load").beginObject().key("latencyCycles").number(*cache.latencyCycles, 3).endObject();
            break;
        }
    json.key("caches").beginArray();
    for (const MachineCache& cache : model.caches) {
        json.beginObject().key("level").integer(cache.level).key("kind").string(cache.kind);
        json.key("bytes").integer(cache.bytes).key("lineBytes").integer(cache.lineBytes);
        if (cache.chaseBytes) json.key("chaseBytes").integer(*cache.chaseBytes);
        if (cache.latencyCycles) json.key("latencyCycles").number(*cache.latencyCycles, 3);
        if (cache.readBytesPerCycle) json.key("readBytesPerCycle").number(*cache.readBytesPerCycle, 3);
        if (cache.writeBytesPerCycle) json.key("writeBytesPerCycle").number(*cache.writeBytesPerCycle, 3);
        json.endObject();
    }
    json.endArray();
    if (model.memoryUnmeasured.empty()) {
        json.key("memory").beginObject().key("latencyNs").number(model.memoryLatencyNs, 3);
        json.key("readGBs").number(model.memoryReadGBs, 3).endObject();
    } else {
        json.key("unmeasured").beginObject().key("memory").string(model.memoryUnmeasured).endObject();
    }
    json.key("coreToCore").beginObject().key("logical").beginArray();
    for (unsigned cpu : model.coreLogical)
        json.integer(cpu);
    json.endArray().key("oneWayNs").beginArray();
    for (const std::vector<double>& row : model.coreNs) {
        json.beginArray();
        for (double ns : row)
            json.number(ns, 3);
        json.endArray();
    }
    json.endArray().endObject().endObject();
    return json.text();
}

std::expected<MachineModel, std::string> readMachineModel(std::string_view text)
{
    using Kind = JsonValue::Kind;
    auto json = parseJson(text);
    const JsonValue* schema = json ? json->get("schema") : nullptr;
    if (schema == nullptr || schema->strOr() != "forge-machine-1")
        return std::unexpected(std::string("not a forge-machine-1 file: its \"schema\" is not \"forge-machine-1\""));
    // error: the first value of the wrong kind or out of range, by its path in the file.
    std::string error;
    auto fail = [&](const std::string& path, const std::string& what) {
        if (error.empty())
            error = path + " " + what;
    };
    auto at = [](const JsonValue* object, std::string_view key) { return object != nullptr ? object->get(key) : nullptr; };
    // value when it is of kind (or absent), else nullptr and an error.
    auto ofKind = [&](const JsonValue* value, const std::string& path, Kind kind, std::string_view name) -> const JsonValue* {
        if (value == nullptr || value->kind == kind)
            return value;
        fail(path, "is not " + std::string(name));
        return nullptr;
    };
    auto number = [&](const JsonValue* value, const std::string& path) -> std::optional<double> {
        if ((value = ofKind(value, path, Kind::number, "a number")) == nullptr)
            return std::nullopt;
        if (value->numVal < 0)
            fail(path, "is negative");
        return value->numVal;
    };
    // The parser also gives a fractional number an intVal, truncated; numVal tells them apart.
    auto whole = [&](const JsonValue* value, const std::string& path, std::uint64_t most) -> std::uint64_t {
        if ((value = ofKind(value, path, Kind::number, "a number")) == nullptr)
            return 0;
        if (!value->intVal || *value->intVal < 0 || static_cast<std::uint64_t>(*value->intVal) > most ||
            value->numVal != static_cast<double>(*value->intVal)) {
            fail(path, "is not a whole number from 0 to " + std::to_string(most));
            return 0;
        }
        return static_cast<std::uint64_t>(*value->intVal);
    };
    auto string = [&](const JsonValue* value, const std::string& path) {
        value = ofKind(value, path, Kind::string, "a string");
        return value != nullptr ? value->strVal : std::string();
    };
    constexpr std::uint64_t unsignedMost = std::numeric_limits<unsigned>::max();

    MachineModel model;
    const JsonValue* cpu = ofKind(at(&*json, "cpu"), "cpu", Kind::object, "an object");
    model.cpuName = string(at(cpu, "name"), "cpu.name");
    model.logical = static_cast<unsigned>(whole(at(cpu, "logical"), "cpu.logical", unsignedMost));
    const JsonValue* clock = ofKind(at(&*json, "clock"), "clock", Kind::object, "an object");
    model.cyclesPerSecond = number(at(clock, "cyclesPerSecond"), "clock.cyclesPerSecond").value_or(0.0);
    model.clockMethod = string(at(clock, "method"), "clock.method");
    if (const JsonValue* ops = ofKind(at(&*json, "ops"), "ops", Kind::object, "an object"))
        for (std::size_t i = 0; i < ops->objKeys.size(); ++i) {
            const std::string path = "ops." + ops->objKeys[i];
            const JsonValue* op = ofKind(&ops->objVals[i], path, Kind::object, "an object");
            MachineOp measured{ ops->objKeys[i], number(at(op, "latency"), path + ".latency").value_or(0.0),
                                number(at(op, "perCycle"), path + ".perCycle").value_or(0.0), 0.0 };
            if (measured.latency <= 0 || measured.perCycle <= 0)
                fail(path, "needs a positive latency and perCycle");
            model.ops.push_back(std::move(measured));
        }
    const JsonValue* issue = ofKind(at(&*json, "issue"), "issue", Kind::object, "an object");
    model.issuePerCycle = number(at(issue, "perCycle"), "issue.perCycle");
    if (const JsonValue* caches = ofKind(at(&*json, "caches"), "caches", Kind::array, "an array"))
        for (std::size_t i = 0; i < caches->arrVal.size(); ++i) {
            const std::string path = "caches[" + std::to_string(i) + "]";
            const JsonValue* entry = ofKind(&caches->arrVal[i], path, Kind::object, "an object");
            MachineCache cache;
            cache.level = static_cast<unsigned>(whole(at(entry, "level"), path + ".level", unsignedMost));
            cache.kind = string(at(entry, "kind"), path + ".kind");
            cache.bytes = whole(at(entry, "bytes"), path + ".bytes", std::numeric_limits<std::int64_t>::max());
            cache.lineBytes = static_cast<unsigned>(whole(at(entry, "lineBytes"), path + ".lineBytes", unsignedMost));
            if (const JsonValue* chase = at(entry, "chaseBytes"))
                cache.chaseBytes = whole(chase, path + ".chaseBytes", std::numeric_limits<std::int64_t>::max());
            cache.latencyCycles = number(at(entry, "latencyCycles"), path + ".latencyCycles");
            cache.readBytesPerCycle = number(at(entry, "readBytesPerCycle"), path + ".readBytesPerCycle");
            cache.writeBytesPerCycle = number(at(entry, "writeBytesPerCycle"), path + ".writeBytesPerCycle");
            model.caches.push_back(std::move(cache));
        }
    const JsonValue* memory = ofKind(at(&*json, "memory"), "memory", Kind::object, "an object");
    model.memoryLatencyNs = number(at(memory, "latencyNs"), "memory.latencyNs").value_or(0.0);
    model.memoryReadGBs = number(at(memory, "readGBs"), "memory.readGBs").value_or(0.0);
    const JsonValue* unmeasured = ofKind(at(&*json, "unmeasured"), "unmeasured", Kind::object, "an object");
    model.memoryUnmeasured = string(at(unmeasured, "memory"), "unmeasured.memory");
    const JsonValue* cores = ofKind(at(&*json, "coreToCore"), "coreToCore", Kind::object, "an object");
    if (const JsonValue* logical = ofKind(at(cores, "logical"), "coreToCore.logical", Kind::array, "an array"))
        for (std::size_t i = 0; i < logical->arrVal.size(); ++i)
            model.coreLogical.push_back(static_cast<unsigned>(whole(&logical->arrVal[i], "coreToCore.logical[" + std::to_string(i) + "]", unsignedMost)));
    if (const JsonValue* rows = ofKind(at(cores, "oneWayNs"), "coreToCore.oneWayNs", Kind::array, "an array"))
        for (std::size_t i = 0; i < rows->arrVal.size(); ++i) {
            const std::string path = "coreToCore.oneWayNs[" + std::to_string(i) + "]";
            std::vector<double>& row = model.coreNs.emplace_back();
            if (const JsonValue* entries = ofKind(&rows->arrVal[i], path, Kind::array, "an array"))
                for (std::size_t j = 0; j < entries->arrVal.size(); ++j)
                    row.push_back(number(&entries->arrVal[j], path + "[" + std::to_string(j) + "]").value_or(0.0));
            if (row.size() != model.coreLogical.size())
                fail(path, "does not hold one entry per processor of coreToCore.logical");
        }
    if (model.coreNs.size() != model.coreLogical.size())
        fail("coreToCore.oneWayNs", "does not hold one row per processor of coreToCore.logical");
    if (!error.empty())
        return std::unexpected(error);
    return model;
}

#ifndef FORGE_TESTS
namespace
{
// Writes text to the C stream passed as context.
void writeStream(void* context, std::string_view text)
{
    std::fwrite(text.data(), 1, text.size(), static_cast<FILE*>(context));
}

void flushStream(void* context)
{
    std::fflush(static_cast<FILE*>(context));
}
} // namespace

#ifdef _WIN32
// wmain rather than main: Windows passes arguments as UTF-16, and narrow argv loses non-ANSI paths.
int wmain(int argc, wchar_t** argv)
{
    // Binary mode: stdout carries file paths for other tools, so "\n" must not become "\r\n".
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    startingEnvironment();
    adoptFetchedMsvc();
    if (argc >= 2 && (std::wstring_view(argv[1]) == L"claims" || std::wstring_view(argv[1]) == L"json" || std::wstring_view(argv[1]) == L"plan" || std::wstring_view(argv[1]) == L"deps" || std::wstring_view(argv[1]) == L"impact" || std::wstring_view(argv[1]) == L"sort" || std::wstring_view(argv[1]) == L"table" || std::wstring_view(argv[1]) == L"grep" || std::wstring_view(argv[1]) == L"pack" || std::wstring_view(argv[1]) == L"eval" || std::wstring_view(argv[1]) == L"lines"))
        _setmode(_fileno(stdin), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    if (argc >= 2 && std::wstring_view(argv[1]) == L"memory")
        return runMemory(argc - 1, argv + 1);
    std::vector<std::string> owned;
    for (int i = 1; i < argc; ++i)
        owned.push_back(utf16ToUtf8(argv[i]));
    std::vector<std::string_view> args(owned.begin(), owned.end());
    processEndsAfterRun = true;
    return run(args, Sink{ stdout, writeStream, terminalHelpColor(stdout), flushStream },
               Sink{ stderr, writeStream, terminalHelpColor(stderr) });
}
#else
// Linux argv is already UTF-8 bytes, so no conversion is needed here as wmain's is on Windows.
int main(int argc, char** argv)
{
    // runProcess writes a child's stdin; a child that exits before reading all of it would
    // otherwise kill forge with SIGPIPE instead of letting that write fail with errno set, for
    // writeAllThenClose to handle.
    std::signal(SIGPIPE, SIG_IGN);
    startingEnvironment();
    std::vector<std::string_view> args(argv + 1, argv + argc);
    processEndsAfterRun = true;
    return run(args, Sink{ stdout, writeStream, terminalHelpColor(stdout), flushStream },
               Sink{ stderr, writeStream, terminalHelpColor(stderr) });
}
#endif
#endif
