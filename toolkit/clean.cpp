// forge clean: fast, deterministic, zero-dependency streaming AI training data auditor and cleaner.
#include "forge.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <regex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

enum class InputFormat {
    autoDetect,
    jsonl,
    text,
    csv
};

enum class PiiMode {
    off,
    redact,
    drop
};

enum class DedupMode {
    exact,
    minhash,
    none
};

struct CleanOptions {
    bool help = false;
    bool apply = false; // write --out <file> and --quarantine; without it they are previewed
    bool quiet = false;
    bool report = false;
    bool fixUtf8 = false;
    bool normalizeWs = false;
    InputFormat format = InputFormat::autoDetect;
    std::optional<std::string> textField;
    std::vector<std::string> requireFields;
    std::size_t minChars = 1;
    std::size_t maxChars = 0;
    std::size_t minWords = 0;
    std::optional<double> maxSymbolRatio;
    std::optional<double> maxRepRatio;
    std::vector<std::regex> dropRegexes;
    PiiMode pii = PiiMode::off;
    DedupMode dedup = DedupMode::exact;
    double nearDedupThreshold = 0.85;
    std::optional<std::string> evalPath;
    double evalThreshold = 0.85;
    std::optional<std::string> outPath;
    std::optional<std::string> quarantinePath;
    std::vector<std::string> inputs;
};

std::string_view cleanUsage()
{
    return "usage: forge clean [options] [file...]\n"
           "\n"
           "Stream, audit, filter, redact, and deduplicate AI training data.\n"
           "\n"
           "options:\n"
           "  --format <jsonl|text|csv>   Input format (default: auto-detect or jsonl)\n"
           "  --text-field <name>         JSONL field or CSV column for text\n"
           "  --require-field <name>      Drop JSONL rows missing/null/empty field\n"
           "                              (repeatable)\n"
           "  --fix-utf8                  Replace invalid UTF-8 bytes with U+FFFD\n"
           "                              instead of dropping\n"
           "  --normalize-ws              Collapse runs of spaces/tabs, CRLF->LF, trim ends\n"
           "  --min-chars <n>             Minimum text length in bytes (default: 1)\n"
           "  --max-chars <n>             Maximum text length in bytes (0 = unlimited)\n"
           "  --min-words <n>             Minimum whitespace-delimited word count\n"
           "                              (default: 0)\n"
           "  --max-symbol-ratio <0..1>   Drop rows exceeding non-alnum/non-space\n"
           "                              ASCII ratio\n"
           "  --max-rep-ratio <0..1>      Drop rows exceeding 4-word shingle or line\n"
           "                              repetition ratio\n"
           "  --drop-regex <pattern>      Drop rows matching ECMAScript regex (repeatable)\n"
           "  --pii <off|redact|drop>     Email, IPv4, and secret prefix hygiene\n"
           "                              (default: off)\n"
           "  --dedup <exact|minhash|none>\n"
           "                              Deduplication mode (default: exact)\n"
           "  --near-dedup <0..1>         MinHash LSH Jaccard threshold\n"
           "                              (implies --dedup minhash)\n"
           "  --eval <path>               Eval dataset path for train/eval\n"
           "                              contamination check\n"
           "  --eval-threshold <0..1>     Jaccard threshold for --eval (default: 0.85)\n"
           "  --out <path>                Write surviving records to path ('-' for stdout)\n"
           "  --quarantine <path>         Write dropped records as JSONL to path\n"
           "  --apply                     Write --out and --quarantine files; without\n"
           "                              it the full pipeline runs and the report\n"
           "                              shows what they would hold (--out - always\n"
           "                              streams)\n"
           "  --json                      Print compact JSON audit report\n"
           "  --quiet                     Suppress JSON audit report\n"
           "  -h, --help                  Show this help\n";
}

bool parseDouble01(std::string_view text, double& out)
{
    if (text.empty())
        return false;
    double v = 0.0;
    auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc() || ptr != text.data() + text.size())
        return false;
    if (!std::isfinite(v) || v < 0.0 || v > 1.0)
        return false;
    out = v;
    return true;
}

bool parseSize(std::string_view text, std::size_t& out)
{
    auto parsed = parseUnsignedInt64(text);
    if (!parsed)
        return false;
    out = static_cast<std::size_t>(*parsed);
    return true;
}

std::expected<CleanOptions, std::string> parseCleanArgs(std::span<const std::string_view> args)
{
    CleanOptions opts;
    bool sawEndOfFlags = false;

    auto takeValue = [&](std::size_t& i, std::string_view flag, std::string_view inlineVal, bool hasInline)
        -> std::expected<std::string_view, std::string> {
        if (hasInline)
            return inlineVal;
        if (i + 1 >= args.size())
            return std::unexpected(std::string("forge clean: missing value for ") + std::string(flag));
        return args[++i];
    };

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (!sawEndOfFlags && arg == "--") {
            sawEndOfFlags = true;
            continue;
        }
        if (!sawEndOfFlags && (arg == "-h" || arg == "--help")) {
            opts.help = true;
            return opts;
        }
        if (!sawEndOfFlags && arg.size() > 1 && arg[0] == '-') {
            std::string_view flag = arg;
            std::string_view inlineVal;
            bool hasInline = false;
            if (auto eq = arg.find('='); eq != std::string_view::npos) {
                flag = arg.substr(0, eq);
                inlineVal = arg.substr(eq + 1);
                hasInline = true;
            }

            if (flag == "--apply") {
                if (hasInline)
                    return std::unexpected("forge clean: --apply takes no value");
                opts.apply = true;
            } else if (flag == "--quiet") {
                if (hasInline)
                    return std::unexpected("forge clean: --quiet takes no value");
                opts.quiet = true;
            } else if (flag == "--json") {
                if (hasInline)
                    return std::unexpected("forge clean: --json takes no value");
                opts.report = true;
            } else if (flag == "--fix-utf8") {
                if (hasInline)
                    return std::unexpected("forge clean: --fix-utf8 takes no value");
                opts.fixUtf8 = true;
            } else if (flag == "--normalize-ws") {
                if (hasInline)
                    return std::unexpected("forge clean: --normalize-ws takes no value");
                opts.normalizeWs = true;
            } else if (flag == "--format") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (*val == "jsonl")
                    opts.format = InputFormat::jsonl;
                else if (*val == "text")
                    opts.format = InputFormat::text;
                else if (*val == "csv")
                    opts.format = InputFormat::csv;
                else
                    return std::unexpected("forge clean: invalid --format '" + std::string(*val) + "' (expected jsonl, text, or csv)");
            } else if (flag == "--text-field") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (val->empty())
                    return std::unexpected("forge clean: --text-field must not be empty");
                opts.textField = std::string(*val);
            } else if (flag == "--require-field") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (val->empty())
                    return std::unexpected("forge clean: --require-field must not be empty");
                opts.requireFields.emplace_back(*val);
            } else if (flag == "--min-chars") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (!parseSize(*val, opts.minChars))
                    return std::unexpected("forge clean: invalid --min-chars '" + std::string(*val) + "'");
            } else if (flag == "--max-chars") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (!parseSize(*val, opts.maxChars))
                    return std::unexpected("forge clean: invalid --max-chars '" + std::string(*val) + "'");
            } else if (flag == "--min-words") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (!parseSize(*val, opts.minWords))
                    return std::unexpected("forge clean: invalid --min-words '" + std::string(*val) + "'");
            } else if (flag == "--max-symbol-ratio") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                double r = 0.0;
                if (!parseDouble01(*val, r))
                    return std::unexpected("forge clean: invalid --max-symbol-ratio '" + std::string(*val) + "'");
                opts.maxSymbolRatio = r;
            } else if (flag == "--max-rep-ratio") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                double r = 0.0;
                if (!parseDouble01(*val, r))
                    return std::unexpected("forge clean: invalid --max-rep-ratio '" + std::string(*val) + "'");
                opts.maxRepRatio = r;
            } else if (flag == "--drop-regex") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                try {
                    opts.dropRegexes.emplace_back(val->begin(), val->end(), std::regex::ECMAScript);
                } catch (const std::regex_error& e) {
                    return std::unexpected("forge clean: invalid --drop-regex '" + std::string(*val) + "': " + e.what());
                }
            } else if (flag == "--pii") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (*val == "off")
                    opts.pii = PiiMode::off;
                else if (*val == "redact")
                    opts.pii = PiiMode::redact;
                else if (*val == "drop")
                    opts.pii = PiiMode::drop;
                else
                    return std::unexpected("forge clean: invalid --pii '" + std::string(*val) + "' (expected off, redact, or drop)");
            } else if (flag == "--dedup") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (*val == "exact")
                    opts.dedup = DedupMode::exact;
                else if (*val == "minhash")
                    opts.dedup = DedupMode::minhash;
                else if (*val == "none")
                    opts.dedup = DedupMode::none;
                else
                    return std::unexpected("forge clean: invalid --dedup '" + std::string(*val) + "' (expected exact, minhash, or none)");
            } else if (flag == "--near-dedup") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                double t = 0.0;
                if (!parseDouble01(*val, t))
                    return std::unexpected("forge clean: invalid --near-dedup '" + std::string(*val) + "'");
                opts.nearDedupThreshold = t;
                opts.dedup = DedupMode::minhash;
            } else if (flag == "--eval") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (val->empty())
                    return std::unexpected("forge clean: --eval path must not be empty");
                opts.evalPath = std::string(*val);
            } else if (flag == "--eval-threshold") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                double t = 0.0;
                if (!parseDouble01(*val, t))
                    return std::unexpected("forge clean: invalid --eval-threshold '" + std::string(*val) + "'");
                opts.evalThreshold = t;
            } else if (flag == "--out") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (val->empty())
                    return std::unexpected("forge clean: --out path must not be empty");
                opts.outPath = std::string(*val);
            } else if (flag == "--quarantine") {
                auto val = takeValue(i, flag, inlineVal, hasInline);
                if (!val)
                    return std::unexpected(val.error());
                if (val->empty())
                    return std::unexpected("forge clean: --quarantine path must not be empty");
                opts.quarantinePath = std::string(*val);
            } else if (auto retired = retiredOption("clean", flag)) {
                return std::unexpected("forge clean: " + *retired);
            } else {
                return std::unexpected("forge clean: unknown option '" + std::string(arg) + "'");
            }
        } else {
            opts.inputs.emplace_back(arg);
        }
    }

    if (opts.inputs.empty())
        opts.inputs.emplace_back("-");

    return opts;
}

InputFormat detectFormatForPath(std::string_view path)
{
    if (path == "-")
        return InputFormat::jsonl;
    std::string lower = lowered(path);
    if (lower.ends_with(".txt") || lower.ends_with(".text"))
        return InputFormat::text;
    if (lower.ends_with(".csv"))
        return InputFormat::csv;
    return InputFormat::jsonl;
}

InputFormat resolveFormat(InputFormat explicitFormat, std::span<const std::string> inputs)
{
    if (explicitFormat != InputFormat::autoDetect)
        return explicitFormat;
    std::optional<InputFormat> detected;
    for (const auto& path : inputs) {
        if (path == "-")
            continue;
        InputFormat f = detectFormatForPath(path);
        if (!detected)
            detected = f;
        else if (*detected != f)
            return InputFormat::jsonl;
    }
    return detected.value_or(InputFormat::jsonl);
}

} // namespace

std::string sanitizeUtf8(std::string_view bytes)
{
    std::string out;
    out.reserve(bytes.size());
    std::size_t i = 0;
    const std::size_t n = bytes.size();
    while (i < n) {
        unsigned char b0 = static_cast<unsigned char>(bytes[i]);
        if (b0 <= 0x7F) {
            out.push_back(static_cast<char>(b0));
            ++i;
        } else if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 < n) {
                unsigned char b1 = static_cast<unsigned char>(bytes[i + 1]);
                if (b1 >= 0x80 && b1 <= 0xBF) {
                    out.append(bytes.substr(i, 2));
                    i += 2;
                    continue;
                }
            }
            appendUtf8(out, 0xFFFD);
            ++i;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 < n) {
                unsigned char b1 = static_cast<unsigned char>(bytes[i + 1]);
                unsigned char b2 = static_cast<unsigned char>(bytes[i + 2]);
                bool ok1 = (b0 == 0xE0)   ? (b1 >= 0xA0 && b1 <= 0xBF)
                           : (b0 == 0xED) ? (b1 >= 0x80 && b1 <= 0x9F)
                                          : (b1 >= 0x80 && b1 <= 0xBF);
                if (ok1 && b2 >= 0x80 && b2 <= 0xBF) {
                    out.append(bytes.substr(i, 3));
                    i += 3;
                    continue;
                }
            }
            appendUtf8(out, 0xFFFD);
            ++i;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 < n) {
                unsigned char b1 = static_cast<unsigned char>(bytes[i + 1]);
                unsigned char b2 = static_cast<unsigned char>(bytes[i + 2]);
                unsigned char b3 = static_cast<unsigned char>(bytes[i + 3]);
                bool ok1 = (b0 == 0xF0)   ? (b1 >= 0x90 && b1 <= 0xBF)
                           : (b0 == 0xF4) ? (b1 >= 0x80 && b1 <= 0x8F)
                                          : (b1 >= 0x80 && b1 <= 0xBF);
                if (ok1 && b2 >= 0x80 && b2 <= 0xBF && b3 >= 0x80 && b3 <= 0xBF) {
                    out.append(bytes.substr(i, 4));
                    i += 4;
                    continue;
                }
            }
            appendUtf8(out, 0xFFFD);
            ++i;
        } else {
            appendUtf8(out, 0xFFFD);
            ++i;
        }
    }
    return out;
}

namespace {

std::string normalizeWhitespace(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    bool inSpace = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n')
                ++i;
            inSpace = false;
            out.push_back('\n');
        } else if (c == '\n') {
            inSpace = false;
            out.push_back('\n');
        } else if (c == ' ' || c == '\t') {
            if (!inSpace) {
                out.push_back(' ');
                inSpace = true;
            }
        } else {
            inSpace = false;
            out.push_back(c);
        }
    }
    std::string_view trimmed = trim(out);
    if (trimmed.size() == out.size())
        return out;
    return std::string(trimmed);
}

std::size_t countWords(std::string_view text)
{
    std::size_t words = 0;
    bool inWord = false;
    for (unsigned char c : text) {
        bool space = (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f');
        if (space) {
            inWord = false;
        } else if (!inWord) {
            inWord = true;
            ++words;
        }
    }
    return words;
}

double symbolRatio(std::string_view text)
{
    if (text.empty())
        return 0.0;
    std::size_t symbols = 0;
    for (unsigned char c : text) {
        if (c < 0x80 && !std::isalnum(c) && !std::isspace(c))
            ++symbols;
    }
    return static_cast<double>(symbols) / static_cast<double>(text.size());
}

double repetitionRatio(std::string_view text)
{
    // 1. 4-word shingle repetition
    std::vector<std::uint64_t> wordHashes;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])))
            ++i;
        std::size_t start = i;
        while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])))
            ++i;
        if (i > start) {
            std::uint64_t h = 14695981039346656037ull;
            for (std::size_t j = start; j < i; ++j) {
                unsigned char c = static_cast<unsigned char>(text[j]);
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<unsigned char>(c - 'A' + 'a');
                h ^= c;
                h *= 1099511628211ull;
            }
            wordHashes.push_back(splitmix64(h));
        }
    }

    double shingleRep = 0.0;
    if (wordHashes.size() >= 4) {
        std::size_t total = wordHashes.size() - 3;
        std::unordered_set<std::uint64_t> unique;
        unique.reserve(total);
        for (std::size_t k = 0; k < total; ++k) {
            std::uint64_t h = wordHashes[k];
            h = splitmix64(h ^ (wordHashes[k + 1] + 0x9e3779b97f4a7c15ull));
            h = splitmix64(h ^ (wordHashes[k + 2] + 0xbf58476d1ce4e5b9ull));
            h = splitmix64(h ^ (wordHashes[k + 3] + 0x94d049bb133111ebull));
            unique.insert(h);
        }
        shingleRep = static_cast<double>(total - unique.size()) / static_cast<double>(total);
    }

    // 2. Repeated non-empty lines
    std::vector<std::uint64_t> lineHashes;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos)
            nl = text.size();
        std::string_view line = trim(text.substr(pos, nl - pos));
        if (!line.empty())
            lineHashes.push_back(fnv1a64(line));
        pos = nl + 1;
    }

    double lineRep = 0.0;
    if (lineHashes.size() >= 2) {
        std::unordered_set<std::uint64_t> uniqueLines(lineHashes.begin(), lineHashes.end());
        lineRep = static_cast<double>(lineHashes.size() - uniqueLines.size()) / static_cast<double>(lineHashes.size());
    }

    return std::max(shingleRep, lineRep);
}

// --- Linear-time PII & Secret Scanners ---

bool isAsciiAlpha(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isAsciiDigit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

bool isAsciiAlnum(unsigned char c)
{
    return isAsciiAlpha(c) || isAsciiDigit(c);
}

bool isWordBoundaryChar(unsigned char c)
{
    return isAsciiAlnum(c) || c == '_';
}

bool isEmailLocalChar(unsigned char c)
{
    return isAsciiAlnum(c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-';
}

bool isEmailDomainChar(unsigned char c)
{
    return isAsciiAlnum(c) || c == '.' || c == '-';
}

struct PiiSpan {
    std::size_t start;
    std::size_t end;
    const char* replacement;
    const char* kind;
};

std::optional<std::size_t> matchSecretAt(std::string_view text, std::size_t pos)
{
    auto atBoundaryBefore = [&](std::size_t p) {
        return p == 0 || !isWordBoundaryChar(static_cast<unsigned char>(text[p - 1]));
    };

    if (text.substr(pos).starts_with("-----BEGIN ")) {
        std::size_t endMarker = text.find("-----END ", pos + 11);
        if (endMarker != std::string_view::npos) {
            std::size_t closeDashes = text.find("-----", endMarker + 9);
            if (closeDashes != std::string_view::npos)
                return closeDashes + 5;
            return text.size();
        }
        std::size_t nl = text.find('\n', pos);
        return nl == std::string_view::npos ? text.size() : nl;
    }

    if (!atBoundaryBefore(pos))
        return std::nullopt;

    if (text.substr(pos).starts_with("AKIA")) {
        std::size_t p = pos + 4;
        while (p < text.size()) {
            unsigned char c = static_cast<unsigned char>(text[p]);
            if ((c >= 'A' && c <= 'Z') || isAsciiDigit(c))
                ++p;
            else
                break;
        }
        if (p - (pos + 4) >= 8)
            return p;
        return std::nullopt;
    }

    for (std::string_view prefix : { std::string_view("sk-"), std::string_view("ghp_"), std::string_view("gho_"),
                                     std::string_view("xoxb-") }) {
        if (text.substr(pos).starts_with(prefix)) {
            std::size_t p = pos + prefix.size();
            while (p < text.size()) {
                unsigned char c = static_cast<unsigned char>(text[p]);
                if (isAsciiAlnum(c) || c == '_' || c == '-')
                    ++p;
                else
                    break;
            }
            if (p - (pos + prefix.size()) >= 6)
                return p;
            return std::nullopt;
        }
    }

    return std::nullopt;
}

std::optional<PiiSpan> matchEmailAt(std::string_view text, std::size_t atPos)
{
    if (atPos == 0 || atPos + 3 >= text.size())
        return std::nullopt;

    std::size_t start = atPos;
    while (start > 0 && isEmailLocalChar(static_cast<unsigned char>(text[start - 1])))
        --start;

    if (start == atPos)
        return std::nullopt;
    if (start > 0 && isWordBoundaryChar(static_cast<unsigned char>(text[start - 1])))
        return std::nullopt;
    if (text[start] == '.' || text[atPos - 1] == '.')
        return std::nullopt;

    std::size_t end = atPos + 1;
    std::size_t lastDot = std::string_view::npos;
    while (end < text.size() && isEmailDomainChar(static_cast<unsigned char>(text[end]))) {
        if (text[end] == '.')
            lastDot = end;
        ++end;
    }

    if (lastDot == std::string_view::npos || lastDot == atPos + 1 || lastDot + 1 >= end)
        return std::nullopt;
    if (text[atPos + 1] == '-' || text[end - 1] == '.' || text[end - 1] == '-')
        return std::nullopt;
    if (end < text.size() && isWordBoundaryChar(static_cast<unsigned char>(text[end])))
        return std::nullopt;

    std::size_t tldLen = end - (lastDot + 1);
    if (tldLen < 2 || tldLen > 16)
        return std::nullopt;
    for (std::size_t k = lastDot + 1; k < end; ++k) {
        if (!isAsciiAlpha(static_cast<unsigned char>(text[k])))
            return std::nullopt;
    }

    return PiiSpan{ start, end, "[EMAIL]", "email" };
}

std::optional<std::size_t> matchIpv4At(std::string_view text, std::size_t pos)
{
    if (pos > 0) {
        unsigned char prev = static_cast<unsigned char>(text[pos - 1]);
        if (isWordBoundaryChar(prev) || prev == '.')
            return std::nullopt;
    }

    std::size_t p = pos;
    for (int oct = 0; oct < 4; ++oct) {
        if (oct > 0) {
            if (p >= text.size() || text[p] != '.')
                return std::nullopt;
            ++p;
        }
        if (p >= text.size() || !isAsciiDigit(static_cast<unsigned char>(text[p])))
            return std::nullopt;
        std::size_t dStart = p;
        unsigned val = 0;
        while (p < text.size() && isAsciiDigit(static_cast<unsigned char>(text[p]))) {
            val = val * 10 + static_cast<unsigned>(text[p] - '0');
            ++p;
            if (p - dStart > 3)
                return std::nullopt;
        }
        if (p - dStart > 1 && text[dStart] == '0')
            return std::nullopt;
        if (val > 255)
            return std::nullopt;
    }

    if (p < text.size()) {
        unsigned char next = static_cast<unsigned char>(text[p]);
        if (isWordBoundaryChar(next) || next == '.')
            return std::nullopt;
    }

    return p;
}

std::vector<PiiSpan> scanPii(std::string_view text)
{
    std::vector<PiiSpan> spans;
    std::size_t i = 0;
    while (i < text.size()) {
        char c = text[i];
        if (c == '-' || c == 'A' || c == 's' || c == 'g' || c == 'x') {
            if (auto end = matchSecretAt(text, i)) {
                spans.push_back(PiiSpan{ i, *end, "[SECRET]", "secret" });
                i = *end;
                continue;
            }
        }
        if (c == '@') {
            if (auto span = matchEmailAt(text, i)) {
                if (spans.empty() || span->start >= spans.back().end) {
                    spans.push_back(*span);
                    i = span->end;
                    continue;
                }
            }
        }
        if (isAsciiDigit(static_cast<unsigned char>(c))) {
            if (auto end = matchIpv4At(text, i)) {
                spans.push_back(PiiSpan{ i, *end, "[IP]", "ip" });
                i = *end;
                continue;
            }
        }
        ++i;
    }
    return spans;
}

std::string applyPiiRedactions(std::string_view text, std::span<const PiiSpan> spans)
{
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    for (const auto& s : spans) {
        if (s.start > pos)
            out.append(text.substr(pos, s.start - pos));
        out.append(s.replacement);
        pos = s.end;
    }
    if (pos < text.size())
        out.append(text.substr(pos));
    return out;
}

// --- Dedup & MinHash LSH ---

std::string normalizeForDedup(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    bool inSpace = true; // trims leading space
    for (unsigned char c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
            if (!inSpace) {
                out.push_back(' ');
                inSpace = true;
            }
        } else {
            inSpace = false;
            if (c >= 'A' && c <= 'Z')
                out.push_back(static_cast<char>(c - 'A' + 'a'));
            else
                out.push_back(static_cast<char>(c));
        }
    }
    if (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

constexpr std::size_t kMinHashHashes = 64;
constexpr std::size_t kLshBands = 16;
constexpr std::size_t kLshRows = 4;

std::array<std::uint64_t, kMinHashHashes> makeMinHashSeeds()
{
    std::array<std::uint64_t, kMinHashHashes> seeds{};
    for (std::size_t i = 0; i < kMinHashHashes; ++i)
        seeds[i] = splitmix64(0x243f6a8885a308d3ull + static_cast<std::uint64_t>(i) * 0x9e3779b97f4a7c15ull);
    return seeds;
}

std::vector<std::uint64_t> buildShingles(std::string_view norm)
{
    std::vector<std::uint64_t> shingles;
    if (norm.size() < 5) {
        shingles.push_back(fnv1a64(norm));
        return shingles;
    }
    std::size_t count = norm.size() - 4;
    shingles.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        shingles.push_back(fnv1a64(norm.substr(i, 5)));
    std::sort(shingles.begin(), shingles.end());
    shingles.erase(std::unique(shingles.begin(), shingles.end()), shingles.end());
    return shingles;
}

std::array<std::uint64_t, kMinHashHashes> computeMinHash(std::span<const std::uint64_t> shingles,
                                                         const std::array<std::uint64_t, kMinHashHashes>& seeds)
{
    std::array<std::uint64_t, kMinHashHashes> sig;
    sig.fill(std::numeric_limits<std::uint64_t>::max());
    for (std::uint64_t s : shingles) {
        for (std::size_t k = 0; k < kMinHashHashes; ++k) {
            std::uint64_t v = splitmix64(s ^ seeds[k]);
            if (v < sig[k])
                sig[k] = v;
        }
    }
    return sig;
}

double exactJaccard(std::span<const std::uint64_t> a, std::span<const std::uint64_t> b)
{
    if (a.empty() && b.empty())
        return 1.0;
    std::size_t i = 0;
    std::size_t j = 0;
    std::size_t inter = 0;
    while (i < a.size() && j < b.size()) {
        if (a[i] == b[j]) {
            ++inter;
            ++i;
            ++j;
        } else if (a[i] < b[j]) {
            ++i;
        } else {
            ++j;
        }
    }
    std::size_t uni = a.size() + b.size() - inter;
    return uni == 0 ? 1.0 : static_cast<double>(inter) / static_cast<double>(uni);
}

struct MinHashEntry {
    std::uint64_t line = 0;
    std::vector<std::uint64_t> shingles;
};

class MinHashIndex
{
public:
    MinHashIndex() : seeds_(makeMinHashSeeds()) {}

    std::optional<std::pair<std::uint64_t, double>> query(std::span<const std::uint64_t> shingles,
                                                          const std::array<std::uint64_t, kMinHashHashes>& sig,
                                                          double threshold) const
    {
        std::vector<std::size_t> candidates;
        for (std::size_t b = 0; b < kLshBands; ++b) {
            std::uint64_t bh = bandHash(sig, b);
            auto it = buckets_[b].find(bh);
            if (it != buckets_[b].end()) {
                for (std::size_t idx : it->second)
                    candidates.push_back(idx);
            }
        }
        if (candidates.empty())
            return std::nullopt;
        std::sort(candidates.begin(), candidates.end());
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

        for (std::size_t idx : candidates) {
            double sim = exactJaccard(shingles, entries_[idx].shingles);
            if (sim >= threshold)
                return std::pair<std::uint64_t, double>{ entries_[idx].line, sim };
        }
        return std::nullopt;
    }

    void add(std::uint64_t line, std::vector<std::uint64_t> shingles,
             const std::array<std::uint64_t, kMinHashHashes>& sig)
    {
        std::size_t idx = entries_.size();
        entries_.push_back(MinHashEntry{ line, std::move(shingles) });
        for (std::size_t b = 0; b < kLshBands; ++b) {
            std::uint64_t bh = bandHash(sig, b);
            buckets_[b][bh].push_back(idx);
        }
    }

    const std::array<std::uint64_t, kMinHashHashes>& seeds() const { return seeds_; }

private:
    static std::uint64_t bandHash(const std::array<std::uint64_t, kMinHashHashes>& sig, std::size_t band)
    {
        std::uint64_t h = 14695981039346656037ull ^ band;
        for (std::size_t r = 0; r < kLshRows; ++r)
            h = splitmix64(h ^ sig[band * kLshRows + r]);
        return h;
    }

    std::array<std::uint64_t, kMinHashHashes> seeds_;
    std::vector<MinHashEntry> entries_;
    std::array<std::unordered_map<std::uint64_t, std::vector<std::size_t>>, kLshBands> buckets_;
};

// --- CSV helper ---

std::vector<std::string> parseCsvRow(std::string_view line)
{
    std::vector<std::string> fields;
    std::size_t i = 0;
    while (true) {
        if (i < line.size() && line[i] == '"') {
            ++i;
            std::string field;
            while (i < line.size()) {
                if (line[i] == '"') {
                    if (i + 1 < line.size() && line[i + 1] == '"') {
                        field.push_back('"');
                        i += 2;
                    } else {
                        ++i;
                        break;
                    }
                } else {
                    field.push_back(line[i]);
                    ++i;
                }
            }
            fields.push_back(std::move(field));
            if (i < line.size() && line[i] == ',') {
                ++i;
                continue;
            }
            break;
        } else {
            std::size_t comma = line.find(',', i);
            if (comma == std::string_view::npos) {
                fields.emplace_back(line.substr(i));
                break;
            }
            fields.emplace_back(line.substr(i, comma - i));
            i = comma + 1;
        }
    }
    return fields;
}

std::string formatCsvRow(std::span<const std::string> fields)
{
    std::string out;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i > 0)
            out.push_back(',');
        appendCsvField(out, fields[i]);
    }
    return out;
}

// --- Input Loading ---

struct InputSource {
    std::string name;
    std::optional<MappedFile> mapped;
    std::string owned;
    std::string_view bytes() const { return mapped ? mapped->bytes() : std::string_view(owned); }
};

std::expected<InputSource, std::string> openInputSource(std::string_view path)
{
    InputSource src;
    src.name = std::string(path);
    if (path == "-") {
        if (realStdinIsTty())
            return std::unexpected("forge clean: no input files and stdin is a terminal");
        auto data = readRealStdin();
        if (!data)
            return std::unexpected("forge clean: " + data.error());
        src.owned = std::move(*data);
        return src;
    }
    auto mapped = mapFile(path);
    if (mapped) {
        src.mapped = std::move(*mapped);
        return src;
    }
    auto content = readFile(path);
    if (!content)
        return std::unexpected("forge clean: " + content.error());
    src.owned = std::move(*content);
    return src;
}

std::string formatSim(double sim)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", sim);
    return buf;
}

struct FileWriter {
    std::FILE* file = nullptr;
    Sink* sink = nullptr;

    FileWriter() = default;
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;

    ~FileWriter()
    {
        if (file)
            std::fclose(file);
    }

    std::expected<void, std::string> open(std::string_view path)
    {
        std::filesystem::path p = pathFromUtf8(path);
#ifdef _WIN32
        if (_wfopen_s(&file, p.c_str(), L"wb") != 0)
            file = nullptr;
#else
        file = std::fopen(p.c_str(), "wb");
#endif
        if (!file)
            return std::unexpected("forge clean: cannot open '" + std::string(path) + "' for writing");
        return {};
    }

    bool writeLine(std::string_view line)
    {
        if (sink) {
            say(*sink, line);
            say(*sink, "\n");
            return true;
        }
        if (!file)
            return true;
        if (!line.empty() && std::fwrite(line.data(), 1, line.size(), file) != line.size())
            return false;
        if (std::fputc('\n', file) == EOF)
            return false;
        return true;
    }
};

struct EvalIndex {
    std::unordered_map<std::uint64_t, std::uint64_t> exact;
    MinHashIndex minhash;
    bool useMinhash = false;
};

std::expected<EvalIndex, std::string> loadEvalIndex(const CleanOptions& opts)
{
    EvalIndex idx;
    if (!opts.evalPath)
        return idx;

    auto src = openInputSource(*opts.evalPath);
    if (!src)
        return std::unexpected(src.error());

    idx.useMinhash = opts.evalThreshold < 1.0;
    InputFormat fmt = opts.format != InputFormat::autoDetect ? opts.format : detectFormatForPath(*opts.evalPath);
    std::string_view data = src->bytes();
    std::size_t pos = 0;
    std::uint64_t lineNum = 0;
    std::optional<std::size_t> csvCol;

    while (pos < data.size()) {
        std::size_t nl = data.find('\n', pos);
        if (nl == std::string_view::npos)
            nl = data.size();
        std::string_view rawLine = data.substr(pos, nl - pos);
        if (!rawLine.empty() && rawLine.back() == '\r')
            rawLine.remove_suffix(1);
        pos = nl + 1;
        ++lineNum;

        std::string text;
        if (fmt == InputFormat::jsonl) {
            if (!validateUtf8(rawLine))
                continue;
            auto parsed = parseJsonDetailed(rawLine);
            if (!parsed || !parsed->isObject())
                continue;
            const JsonValue* tv = nullptr;
            if (opts.textField) {
                tv = parsed->get(*opts.textField);
            } else {
                for (std::string_view key : { "text", "content", "prompt", "body", "message" }) {
                    tv = parsed->get(key);
                    if (tv && tv->isString())
                        break;
                    tv = nullptr;
                }
            }
            if (!tv || !tv->isString())
                continue;
            text = tv->strVal;
        } else if (fmt == InputFormat::csv) {
            auto cols = parseCsvRow(rawLine);
            if (lineNum == 1 && opts.textField) {
                for (std::size_t c = 0; c < cols.size(); ++c) {
                    if (cols[c] == *opts.textField) {
                        csvCol = c;
                        break;
                    }
                }
                if (csvCol)
                    continue;
                std::size_t idxCol = 0;
                if (parseSize(*opts.textField, idxCol))
                    csvCol = idxCol;
            }
            std::size_t colIdx = csvCol.value_or(0);
            if (colIdx >= cols.size())
                continue;
            text = cols[colIdx];
        } else {
            text = std::string(rawLine);
        }

        if (text.empty())
            continue;
        std::string norm = normalizeForDedup(text);
        std::uint64_t h = fnv1a64(norm);
        idx.exact.try_emplace(h, lineNum);
        if (idx.useMinhash) {
            auto shingles = buildShingles(norm);
            auto sig = computeMinHash(shingles, idx.minhash.seeds());
            idx.minhash.add(lineNum, std::move(shingles), sig);
        }
    }

    return idx;
}

struct AuditStats {
    std::uint64_t inputRecords = 0;
    std::uint64_t keptRecords = 0;
    std::uint64_t droppedRecords = 0;
    std::uint64_t inputBytes = 0;
    std::uint64_t keptBytes = 0;
    std::uint64_t keptChars = 0;
    std::uint64_t contaminationHits = 0;
    std::map<std::string, std::uint64_t> reasons;
    std::vector<std::uint64_t> keptLengths;
};

std::string buildReportJson(const AuditStats& stats, bool dryRun)
{
    JsonWriter w;
    w.beginObject();
    w.key("inputRecords").integer(stats.inputRecords);
    w.key("keptRecords").integer(stats.keptRecords);
    w.key("droppedRecords").integer(stats.droppedRecords);
    w.key("inputBytes").integer(stats.inputBytes);
    w.key("keptBytes").integer(stats.keptBytes);
    w.key("approxTokensKept").integer(stats.keptChars / 4);
    w.key("contaminationHits").integer(stats.contaminationHits);
    w.key("dryRun").boolean(dryRun);

    w.key("reasons").beginObject();
    for (const auto& [reason, count] : stats.reasons)
        w.key(reason).integer(count);
    w.endObject();

    w.key("lengthStats").beginObject();
    if (stats.keptLengths.empty()) {
        w.key("min").integer(0);
        w.key("p50").integer(0);
        w.key("p90").integer(0);
        w.key("p99").integer(0);
        w.key("max").integer(0);
    } else {
        std::vector<std::uint64_t> sorted = stats.keptLengths;
        std::sort(sorted.begin(), sorted.end());
        auto pct = [&](double p) -> std::uint64_t {
            std::size_t rank = static_cast<std::size_t>(std::ceil(p * static_cast<double>(sorted.size())));
            std::size_t idx = rank > 0 ? rank - 1 : 0;
            return sorted[std::min(idx, sorted.size() - 1)];
        };
        w.key("min").integer(sorted.front());
        w.key("p50").integer(pct(0.50));
        w.key("p90").integer(pct(0.90));
        w.key("p99").integer(pct(0.99));
        w.key("max").integer(sorted.back());
    }
    w.endObject();

    w.endObject();
    return w.text() + "\n";
}

} // namespace

int cleanCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto parsedOpts = parseCleanArgs(args);
    if (!parsedOpts) {
        say(err, parsedOpts.error() + "\n");
        return 2;
    }
    const CleanOptions& opts = *parsedOpts;
    if (opts.help) {
        sayHelp(out, cleanUsage());
        return 0;
    }

    InputFormat format = resolveFormat(opts.format, opts.inputs);

    auto evalIdxExp = loadEvalIndex(opts);
    if (!evalIdxExp) {
        say(err, evalIdxExp.error() + "\n");
        return 1;
    }
    const EvalIndex& evalIdx = *evalIdxExp;

    const bool outToStdout = opts.outPath && *opts.outPath == "-";
    // Streaming to stdout changes nothing; a file is written only with --apply.
    const bool writeOut = opts.outPath && (outToStdout || opts.apply);
    const bool writeQuarantine = opts.quarantinePath && opts.apply;
    const bool preview = (opts.outPath && !writeOut) || (opts.quarantinePath && !writeQuarantine);
    FileWriter outWriter;
    if (writeOut) {
        if (outToStdout) {
            outWriter.sink = &out;
        } else {
            auto res = outWriter.open(*opts.outPath);
            if (!res) {
                say(err, res.error() + "\n");
                return 1;
            }
        }
    }

    FileWriter quarantineWriter;
    if (writeQuarantine) {
        auto res = quarantineWriter.open(*opts.quarantinePath);
        if (!res) {
            say(err, res.error() + "\n");
            return 1;
        }
    }

    AuditStats stats;
    std::unordered_map<std::uint64_t, std::uint64_t> exactSeen;
    MinHashIndex minhashSeen;
    std::uint64_t globalLine = 0;

    auto dropRecord = [&](std::uint64_t line, std::string_view reason, std::string_view detail, std::string_view raw) {
        ++stats.droppedRecords;
        ++stats.reasons[std::string(reason)];
        if (writeQuarantine) {
            JsonWriter qw;
            qw.beginObject();
            qw.key("line").integer(line);
            qw.key("reason").string(reason);
            qw.key("detail").string(detail);
            qw.key("raw").string(raw);
            qw.endObject();
            quarantineWriter.writeLine(qw.text());
        }
    };

    for (const auto& inputPath : opts.inputs) {
        auto srcExp = openInputSource(inputPath);
        if (!srcExp) {
            say(err, srcExp.error() + "\n");
            return 1;
        }
        std::string_view data = srcExp->bytes();
        std::size_t pos = 0;
        std::optional<std::size_t> csvCol;
        bool csvHeaderHandled = false;

        while (pos < data.size()) {
            std::size_t nl = data.find('\n', pos);
            if (nl == std::string_view::npos)
                nl = data.size();
            std::string_view rawLineView = data.substr(pos, nl - pos);
            if (!rawLineView.empty() && rawLineView.back() == '\r')
                rawLineView.remove_suffix(1);
            pos = nl + 1;
            ++globalLine;
            ++stats.inputRecords;
            stats.inputBytes += rawLineView.size();

            std::string fixedStorage;
            std::string_view workingLine = rawLineView;
            bool modified = false;

            if (!validateUtf8(rawLineView)) {
                if (!opts.fixUtf8) {
                    dropRecord(globalLine, "invalid_utf8", "invalid UTF-8 byte sequence", rawLineView);
                    continue;
                }
                fixedStorage = sanitizeUtf8(rawLineView);
                workingLine = fixedStorage;
                modified = true;
            }

            JsonValue jsonObj;
            std::string textFieldName;
            std::vector<std::string> csvCols;
            std::size_t csvColIdx = 0;
            std::string text;

            if (format == InputFormat::jsonl) {
                auto parsed = parseJsonDetailed(workingLine);
                if (!parsed) {
                    dropRecord(globalLine, "malformed_json", parsed.error().message, rawLineView);
                    continue;
                }
                if (!parsed->isObject()) {
                    dropRecord(globalLine, "malformed_json", "expected JSON object", rawLineView);
                    continue;
                }
                jsonObj = std::move(*parsed);

                bool missingReq = false;
                for (const auto& req : opts.requireFields) {
                    const JsonValue* fv = jsonObj.get(req);
                    if (!fv || fv->isNull() || (fv->isString() && fv->strVal.empty())) {
                        dropRecord(globalLine, "missing_required_field", req, rawLineView);
                        missingReq = true;
                        break;
                    }
                }
                if (missingReq)
                    continue;

                const JsonValue* tv = nullptr;
                if (opts.textField) {
                    tv = jsonObj.get(*opts.textField);
                    if (tv && tv->isString())
                        textFieldName = *opts.textField;
                    else
                        tv = nullptr;
                } else {
                    for (std::string_view key : { "text", "content", "prompt", "body", "message" }) {
                        tv = jsonObj.get(key);
                        if (tv && tv->isString()) {
                            textFieldName = std::string(key);
                            break;
                        }
                        tv = nullptr;
                    }
                }
                if (!tv) {
                    dropRecord(globalLine, "missing_text_field", opts.textField.value_or("text"), rawLineView);
                    continue;
                }
                text = tv->strVal;
            } else if (format == InputFormat::csv) {
                csvCols = parseCsvRow(workingLine);
                if (!csvHeaderHandled) {
                    csvHeaderHandled = true;
                    if (opts.textField) {
                        for (std::size_t c = 0; c < csvCols.size(); ++c) {
                            if (csvCols[c] == *opts.textField) {
                                csvCol = c;
                                break;
                            }
                        }
                        if (csvCol) {
                            // Header row passes through unchanged.
                            ++stats.keptRecords;
                            stats.keptBytes += workingLine.size();
                            stats.keptChars += workingLine.size();
                            stats.keptLengths.push_back(workingLine.size());
                            if (writeOut)
                                outWriter.writeLine(workingLine);
                            continue;
                        }
                        std::size_t idxCol = 0;
                        if (parseSize(*opts.textField, idxCol))
                            csvCol = idxCol;
                    }
                }
                csvColIdx = csvCol.value_or(0);
                if (csvColIdx >= csvCols.size()) {
                    dropRecord(globalLine, "missing_text_field", opts.textField.value_or("0"), rawLineView);
                    continue;
                }
                text = csvCols[csvColIdx];
            } else {
                text = std::string(workingLine);
            }

            if (opts.normalizeWs) {
                std::string normWs = normalizeWhitespace(text);
                if (normWs != text) {
                    text = std::move(normWs);
                    modified = true;
                }
            }

            if (text.size() < opts.minChars) {
                dropRecord(globalLine, "too_short", std::to_string(text.size()), rawLineView);
                continue;
            }
            if (opts.maxChars > 0 && text.size() > opts.maxChars) {
                dropRecord(globalLine, "too_long", std::to_string(text.size()), rawLineView);
                continue;
            }
            if (opts.minWords > 0 && countWords(text) < opts.minWords) {
                dropRecord(globalLine, "too_few_words", std::to_string(countWords(text)), rawLineView);
                continue;
            }
            if (opts.maxSymbolRatio && symbolRatio(text) > *opts.maxSymbolRatio) {
                dropRecord(globalLine, "high_symbol_ratio", formatSim(symbolRatio(text)), rawLineView);
                continue;
            }
            if (opts.maxRepRatio) {
                double rr = repetitionRatio(text);
                if (rr > *opts.maxRepRatio) {
                    dropRecord(globalLine, "high_repetition", formatSim(rr), rawLineView);
                    continue;
                }
            }

            bool regexDropped = false;
            for (const auto& re : opts.dropRegexes) {
                if (std::regex_search(text, re)) {
                    dropRecord(globalLine, "regex_match", "matched drop-regex", rawLineView);
                    regexDropped = true;
                    break;
                }
            }
            if (regexDropped)
                continue;

            if (opts.pii != PiiMode::off) {
                auto spans = scanPii(text);
                if (!spans.empty()) {
                    if (opts.pii == PiiMode::drop) {
                        dropRecord(globalLine, "pii_detected", spans.front().kind, rawLineView);
                        continue;
                    }
                    text = applyPiiRedactions(text, spans);
                    modified = true;
                }
            }

            // Contamination & Dedup share normalized text, hash, and optional MinHash shingles.
            std::string normDedup;
            std::uint64_t exactHash = 0;
            bool needNorm = opts.evalPath.has_value() || opts.dedup != DedupMode::none;
            if (needNorm) {
                normDedup = normalizeForDedup(text);
                exactHash = fnv1a64(normDedup);
            }

            bool needEvalMinhash = opts.evalPath.has_value() && evalIdx.useMinhash;
            bool needDedupMinhash = opts.dedup == DedupMode::minhash;
            std::vector<std::uint64_t> shingles;
            if (needEvalMinhash || needDedupMinhash)
                shingles = buildShingles(normDedup);

            if (opts.evalPath) {
                if (auto it = evalIdx.exact.find(exactHash); it != evalIdx.exact.end()) {
                    ++stats.contaminationHits;
                    dropRecord(globalLine, "eval_contamination",
                               "evalLine=" + std::to_string(it->second) + " similarity=1.000", rawLineView);
                    continue;
                }
                if (evalIdx.useMinhash) {
                    auto evalSig = computeMinHash(shingles, evalIdx.minhash.seeds());
                    if (auto hit = evalIdx.minhash.query(shingles, evalSig, opts.evalThreshold)) {
                        ++stats.contaminationHits;
                        dropRecord(globalLine, "eval_contamination",
                                   "evalLine=" + std::to_string(hit->first) + " similarity=" + formatSim(hit->second),
                                   rawLineView);
                        continue;
                    }
                }
            }

            if (opts.dedup != DedupMode::none) {
                if (auto it = exactSeen.find(exactHash); it != exactSeen.end()) {
                    dropRecord(globalLine, "exact_dup", "duplicateOfLine=" + std::to_string(it->second), rawLineView);
                    continue;
                }
                std::array<std::uint64_t, kMinHashHashes> sig{};
                if (opts.dedup == DedupMode::minhash) {
                    sig = computeMinHash(shingles, minhashSeen.seeds());
                    if (auto hit = minhashSeen.query(shingles, sig, opts.nearDedupThreshold)) {
                        dropRecord(globalLine, "near_dup",
                                   "duplicateOfLine=" + std::to_string(hit->first) + " similarity=" + formatSim(hit->second),
                                   rawLineView);
                        continue;
                    }
                    minhashSeen.add(globalLine, std::move(shingles), sig);
                }
                exactSeen.emplace(exactHash, globalLine);
            }

            // Record survived all filters.
            std::string outLineStorage;
            std::string_view outLine;
            if (!modified) {
                outLine = workingLine;
            } else if (format == InputFormat::jsonl) {
                JsonValue tv;
                tv.kind = JsonValue::Kind::string;
                tv.strVal = text;
                jsonObj.setKey(textFieldName, std::move(tv));
                outLineStorage = formatJsonValue(jsonObj, 0, false);
                outLine = outLineStorage;
            } else if (format == InputFormat::csv) {
                csvCols[csvColIdx] = text;
                outLineStorage = formatCsvRow(csvCols);
                outLine = outLineStorage;
            } else {
                outLine = text;
            }

            ++stats.keptRecords;
            stats.keptBytes += outLine.size();
            stats.keptChars += text.size();
            stats.keptLengths.push_back(text.size());

            if (writeOut) {
                if (!outWriter.writeLine(outLine)) {
                    say(err, "forge clean: write error\n");
                    return 1;
                }
            }
        }
    }

    if (!opts.quiet) {
        std::string reportJson = buildReportJson(stats, preview);
        if (outToStdout)
            say(err, reportJson);
        else
            say(out, reportJson);
    }
    if (preview)
        say(err, "forge clean: preview, no file written; --apply writes --out and --quarantine\n");

    return 0;
}
