// Pair-wise source and canonical IR evidence for forge similar --explain.
#include "forge.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace {

constexpr std::size_t lineLimit = 512;
constexpr std::size_t tokenLimit = 2048;
constexpr std::size_t selectionBytes = 256 * 1024;
constexpr std::size_t fileBytes = 8 * 1024 * 1024;

enum class SlotKind { literal, type, callee };

struct Slot {
    SlotKind kind;
    std::string_view text;
};

struct Item {
    int line;
    std::string_view text;
    std::string_view function{};
    std::vector<Slot> slots{};
    std::size_t exact = 0;
    std::size_t shape = 0;
    bool sourceCode = false;
};

using IDs = std::unordered_map<std::string_view, std::size_t>;
using Shapes = std::unordered_map<std::string, std::size_t>;

std::size_t shapeId(Shapes& shapes, std::string key)
{
    return shapes.try_emplace(std::move(key), shapes.size() + 1).first->second;
}

bool digit(char c)
{
    return c >= '0' && c <= '9';
}

bool wordStart(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || static_cast<unsigned char>(c) >= 128;
}

bool wordChar(char c)
{
    return wordStart(c) || digit(c);
}

struct Lexeme {
    std::string_view text;
    std::optional<SlotKind> slot;
    bool word;
};

bool sourceType(std::string_view word)
{
    constexpr std::string_view types[] = { "bool", "char", "char8_t", "char16_t", "char32_t", "wchar_t",
        "short", "int", "long", "signed", "unsigned", "float", "double" };
    return std::ranges::find(types, word) != std::end(types);
}

// Recognize only simple, single-line C/C++ spellings. Unrecognized syntax is still shown verbatim.
std::vector<Lexeme> sourceLexemes(std::string_view line)
{
    constexpr std::string_view punctuation[] = { "<=>", "<<=", ">>=", "...", "->*", "::", "->", ".*", "++", "--",
        "&&", "||", "==", "!=", "<=", ">=", "<<", ">>", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=" };
    std::vector<Lexeme> parts;
    while (!line.empty()) {
        line = trim(line);
        if (line.empty())
            break;
        std::size_t end = 1;
        const char c = line.front();
        std::optional<SlotKind> slot;
        bool word = wordStart(c);
        if (word) {
            while (end < line.size() && wordChar(line[end]))
                ++end;
            const auto name = line.substr(0, end);
            if (sourceType(name))
                slot = SlotKind::type;
            else if (name == "true" || name == "false" || name == "nullptr")
                slot = SlotKind::literal;
        } else if (digit(c) || (c == '.' && line.size() > 1 && digit(line[1]))) {
            slot = SlotKind::literal;
            for (; end < line.size(); ++end) {
                const char next = line[end];
                const char prev = line[end - 1];
                if (!wordChar(next) && next != '.' && !(next == '\'' && end + 1 < line.size() && wordChar(line[end + 1])) &&
                    !((next == '+' || next == '-') && std::string_view("eEpP").contains(prev)))
                    break;
            }
        } else if (c == '\'' || c == '"') {
            slot = SlotKind::literal;
            while (end < line.size() && line[end] != c)
                end += line[end] == '\\' ? 2 : 1;
            if (end >= line.size())
                return {};
            ++end;
            if (end < line.size() && wordStart(line[end]))
                return {}; // user-defined literal
        } else {
            if (!std::string_view("{}[]();:.,?~!%^&*+-=/<>|").contains(c))
                return {};
            for (std::string_view op : punctuation) {
                if (line.starts_with(op)) {
                    end = op.size();
                    break;
                }
            }
        }
        parts.push_back({ line.substr(0, end), slot, word });
        line.remove_prefix(end);
    }
    return parts;
}

void addShapePiece(std::string& key, Item& item, std::string_view text, std::optional<SlotKind> slot)
{
    if (slot) {
        key += static_cast<char>('1' + static_cast<int>(*slot));
        item.slots.push_back({ *slot, text });
    } else {
        key += '0';
        key += text;
        key += '\0';
    }
}

void sourceShape(Item& item, Shapes& shapes)
{
    const auto parts = sourceLexemes(item.text);
    std::string key;
    bool fixedWord = false;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        Lexeme part = parts[i];
        if (part.slot == SlotKind::type) {
            while (i + 1 < parts.size() && parts[i + 1].slot == SlotKind::type) {
                ++i;
                part.text = std::string_view(part.text.data(), parts[i].text.data() + parts[i].text.size());
            }
        } else if (part.word && !part.slot && i > 0 && i + 1 < parts.size() && parts[i + 1].text == "(") {
            const auto prior = parts[i - 1].text;
            if (prior == "return" || prior == "=" || prior == "(" || prior == "," || prior == "." || prior == "->" || prior == "::")
                part.slot = SlotKind::callee;
        }
        fixedWord |= part.word && !part.slot;
        addShapePiece(key, item, part.text, part.slot);
    }
    if (fixedWord) {
        item.shape = shapeId(shapes, std::move(key));
        item.sourceCode = true;
    }
}

bool irType(std::string_view word)
{
    constexpr std::string_view types[] = { "half", "bfloat", "float", "double", "fp128", "x86_fp80", "ppc_fp128" };
    return (word.size() > 1 && word.front() == 'i' && std::ranges::all_of(word.substr(1), digit)) ||
           std::ranges::find(types, word) != std::end(types);
}

void irShape(Item& item, Shapes& shapes)
{
    const auto text = item.text;
    if (text.starts_with("call ") || text.starts_with("inl ")) {
        const auto symbol = text.substr(text.find(' ') + 1);
        if (symbol != "indirect" && !symbol.empty()) {
            item.shape = shapeId(shapes, std::string(text.substr(0, text.find(' '))));
            item.slots.push_back({ SlotKind::callee, symbol });
        }
        return;
    }
    if (text.contains('"'))
        return;
    std::string key;
    for (std::size_t i = 0; i < text.size();) {
        std::size_t end = i + 1;
        while (wordChar(text[i]) && end < text.size() && wordChar(text[end]))
            ++end;
        const auto piece = text.substr(i, end - i);
        addShapePiece(key, item, piece, irType(piece) ? std::optional(SlotKind::type) : std::nullopt);
        i = end;
    }
    if (!item.slots.empty())
        item.shape = shapeId(shapes, std::move(key));
}

std::expected<DecodedSource, std::string> loadSource(const DatabaseUnit& unit)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(pathFromUtf8(unit.absolute), error);
    if (!error && size > fileBytes)
        return std::unexpected(unit.file + ": source file exceeds the 8 MiB explanation limit");
    auto bytes = readFile(unit.absolute);
    if (!bytes)
        return std::unexpected(unit.file + ": " + bytes.error());
    if (bytes->size() > fileBytes)
        return std::unexpected(unit.file + ": source file exceeds the 8 MiB explanation limit");
    auto text = decodeSource(*bytes);
    if (!text)
        return std::unexpected(unit.file + ": " + text.error());
    return text;
}

std::expected<std::vector<Item>, std::string> sourceItems(std::string_view text, const SimilarQuery& query, Shapes& shapes)
{
    std::size_t start = 0;
    for (int line = 1; line < query.first; ++line) {
        const std::size_t end = text.find('\n', start);
        if (end == text.npos)
            return std::unexpected(query.file + ": line range exceeds the source file");
        start = end + 1;
    }
    const std::size_t selectionStart = start;
    std::vector<Item> items;
    for (int line = query.first;; ++line) {
        if (start >= text.size())
            return std::unexpected(query.file + ": line range exceeds the source file");
        const std::size_t newline = text.find('\n', start);
        const std::size_t end = newline == text.npos ? text.size() : newline;
        if (end - selectionStart > selectionBytes)
            return std::unexpected(query.file + ": selected source exceeds 256 KiB");
        items.push_back({ line, text.substr(start, end - start) });
        if (line == query.last)
            break;
        start = newline == text.npos ? end : end + 1;
    }

    // Comment interiors and physical lines in raw strings or splices aren't independent code.
    if (!text.contains("R\"") && !text.contains("\\\n") && !text.contains("?" "?/\n")) {
        if (auto comments = findComments(text)) {
            auto comment = comments->begin();
            for (Item& item : items) {
                const std::size_t offset = static_cast<std::size_t>(item.text.data() - text.data());
                while (comment != comments->end() && comment->end <= offset)
                    ++comment;
                if (comment == comments->end() || comment->begin >= offset + item.text.size())
                    sourceShape(item, shapes);
            }
        }
    }
    return items;
}

std::expected<UnitTokens, std::string> loadIr(const DatabaseUnit& unit, std::string_view root)
{
    auto clang = findPinnedClang(unit.command);
    if (!clang)
        return std::unexpected(unit.file + ": " + clang.error());
    return compileUnitTokens(*clang, unit.command, false, root, unit.absolute);
}

std::expected<std::vector<Item>, std::string> irItems(const UnitTokens& ir, const SimilarQuery& query, Shapes& shapes)
{
    std::vector<Item> result;
    std::size_t bytes = 0;
    for (const IrFunction& function : ir.functions) {
        for (const IrToken& token : function.tokens) {
            if (token.line < query.first || token.line > query.last)
                continue;
            if (result.size() == tokenLimit || token.text.size() > selectionBytes - bytes ||
                function.name.size() > selectionBytes - bytes - token.text.size())
                return std::unexpected(query.file + ": selected IR exceeds 2048 tokens or 256 KiB");
            bytes += token.text.size() + function.name.size();
            result.push_back({ token.line, token.text, function.name });
            irShape(result.back(), shapes);
        }
    }
    return result;
}

enum class Edit { same, changed, leftOnly, rightOnly };
struct Row {
    Edit edit;
    const Item* left;
    const Item* right;
};

std::string_view editName(Edit edit)
{
    switch (edit) {
    case Edit::same: return "same";
    case Edit::changed: return "changed";
    case Edit::leftOnly: return "leftOnly";
    case Edit::rightOnly: return "rightOnly";
    }
    return {};
}

void intern(std::vector<Item>& items, IDs& ids)
{
    for (Item& item : items)
        item.exact = ids.try_emplace(item.text, ids.size()).first->second;
}

// A weighted LCS: maximize exact matches first, then conservative structural matches.
// On ties prefer a match, then taking the left item; the output is stable across runs.
std::vector<Row> align(std::span<const Item> left, std::span<const Item> right)
{
    const std::size_t width = right.size() + 1;
    const int exactWeight = static_cast<int>(std::min(left.size(), right.size())) + 1;
    std::vector<int> scores((left.size() + 1) * width);
    auto score = [&](std::size_t i, std::size_t j) -> int& { return scores[i * width + j]; };
    auto weight = [&](std::size_t i, std::size_t j) {
        if (left[i].exact == right[j].exact)
            return exactWeight;
        return left[i].shape != 0 && left[i].shape == right[j].shape ? 1 : 0;
    };
    for (std::size_t i = left.size(); i-- > 0;) {
        for (std::size_t j = right.size(); j-- > 0;) {
            const int paired = weight(i, j);
            score(i, j) = std::max(score(i + 1, j), score(i, j + 1));
            if (paired)
                score(i, j) = std::max(score(i, j), paired + score(i + 1, j + 1));
        }
    }
    std::vector<Row> rows;
    for (std::size_t i = 0, j = 0; i < left.size() || j < right.size();) {
        const int paired = i < left.size() && j < right.size() ? weight(i, j) : 0;
        if (paired && paired + score(i + 1, j + 1) == score(i, j))
            rows.push_back({ paired == exactWeight ? Edit::same : Edit::changed, &left[i++], &right[j++] });
        else if (i < left.size() && (j == right.size() || score(i + 1, j) >= score(i, j + 1)))
            rows.push_back({ Edit::leftOnly, &left[i++], nullptr });
        else
            rows.push_back({ Edit::rightOnly, nullptr, &right[j++] });
    }
    return rows;
}

void writeRange(JsonWriter& json, const DatabaseUnit& unit, const SimilarQuery& query)
{
    json.beginObject().key("file").string(unit.file).key("first").integer(query.first).key("last").integer(query.last).endObject();
}

void writeItem(JsonWriter& json, const Item* item)
{
    if (item == nullptr) {
        json.null();
        return;
    }
    json.beginObject().key("line").integer(item->line).key("text").string(item->text);
    if (!item->function.empty())
        json.key("function").string(item->function);
    json.endObject();
}

void writeRows(JsonWriter& json, std::span<const Row> rows)
{
    json.beginArray();
    for (const Row& row : rows) {
        json.beginObject().key("kind").string(editName(row.edit)).key("left");
        writeItem(json, row.left);
        json.key("right");
        writeItem(json, row.right);
        json.endObject();
    }
    json.endArray();
}

bool writeCandidates(JsonWriter& json, std::span<const Row> rows, bool ir, std::size_t& remaining)
{
    for (const Row& row : rows) {
        if (row.edit != Edit::changed)
            continue;
        for (std::size_t i = 0; i < row.left->slots.size(); ++i) {
            const Slot& left = row.left->slots[i];
            const Slot& right = row.right->slots[i];
            if (left.text == right.text)
                continue;
            if (remaining == 0)
                return true;
            --remaining;
            constexpr std::string_view kinds[] = { "literal", "type", "callee" };
            constexpr std::string_view suggestions[] = { "value parameter (check constant-expression requirements)",
                "type parameter (check conversions and layout)", "callable parameter (check signature and effects)" };
            const auto k = static_cast<std::size_t>(left.kind);
            json.beginObject().key("kind").string(kinds[k]).key("basis").string(ir ? "ir" : "source")
                .key("leftLine").integer(row.left->line).key("rightLine").integer(row.right->line)
                .key("left").string(left.text).key("right").string(right.text).key("suggestion").string(suggestions[k]).endObject();
        }
    }
    return false;
}

void writeEstimates(JsonWriter& json, std::span<const Row> source, std::span<const Row> ir, std::size_t kinds, bool overlap)
{
    std::size_t lines = 0;
    std::size_t tokens = 0;
    double bits = 0;
    if (!overlap) {
        for (const Row& row : source)
            lines += row.edit == Edit::same && row.left->sourceCode && row.right->sourceCode;
        std::vector<std::size_t> frequency(kinds);
        std::size_t total = 0;
        for (const Row& row : ir)
            for (const Item* item : { row.left, row.right })
                if (item != nullptr) {
                    ++frequency[item->exact];
                    ++total;
                }
        for (const Row& row : ir)
            if (row.edit == Edit::same) {
                ++tokens;
                bits += std::log2(static_cast<double>(total) / static_cast<double>(frequency[row.left->exact]));
            }
    }
    json.beginObject().key("duplicateSourceLines");
    if (lines != 0)
        json.integer(lines);
    else
        json.null();
    json.key("duplicateIrTokens");
    if (tokens != 0)
        json.integer(tokens);
    else
        json.null();
    json.key("duplicateIrBits");
    if (tokens != 0)
        json.number(bits, 2);
    else
        json.null();
    json.endObject();
}

} // namespace

int similarExplainCommand(std::span<const std::string_view> ranges, Sink out, Sink err)
{
    auto fail = [&](std::string_view message) {
        say(err, "forge similar --explain: " + std::string(message) + "\n");
        return 2;
    };
    std::string compileCommands;
    std::vector<std::string_view> posArgs;
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        auto cc = parseCompileCommandsFlag(ranges, i, compileCommands);
        if (!cc)
            return fail(cc.error());
        if (*cc)
            continue;
        posArgs.push_back(ranges[i]);
    }
    if (posArgs.size() != 2)
        return fail("expected two <file>:<first>-<last> ranges");
    std::array<SimilarQuery, 2> queries;
    for (std::size_t i = 0; i < queries.size(); ++i) {
        auto parsed = parseQuery(posArgs[i]);
        if (!parsed)
            return fail(parsed.error());
        if (static_cast<std::size_t>(parsed->last - parsed->first) >= lineLimit)
            return fail(parsed->file + ": each range may cover at most 512 lines");
        queries[i] = std::move(*parsed);
    }

    auto position = repositoryPosition();
    if (!position)
        return fail(position.error());
    auto database = readDatabaseUnits(position->root, compileCommands);
    if (!database)
        return fail(database.error());

    std::array<const DatabaseUnit*, 2> units{};
    std::array<DecodedSource, 2> sources;
    std::array<std::vector<Item>, 2> source;
    Shapes sourceShapes;
    IDs sourceIds;
    for (std::size_t i = 0; i < units.size(); ++i) {
        auto unit = unitForPath(*database, position->root, position->prefix, queries[i].file);
        if (!unit)
            return fail(unit.error());
        units[i] = *unit;
        if (i == 0 || units[i] != units[0]) {
            auto decoded = loadSource(*units[i]);
            if (!decoded)
                return fail(decoded.error());
            sources[i] = std::move(*decoded);
        }
        auto items = sourceItems(sources[units[i] == units[0] ? 0 : i].text, queries[i], sourceShapes);
        if (!items)
            return fail(items.error());
        source[i] = std::move(*items);
        intern(source[i], sourceIds);
    }

    std::array<UnitTokens, 2> compiled;
    std::array<std::vector<Item>, 2> ir;
    Shapes irShapes;
    IDs irIds;
    for (std::size_t i = 0; i < units.size(); ++i) {
        if (i == 0 || units[i] != units[0]) {
            auto tokens = loadIr(*units[i], position->root);
            if (!tokens)
                return fail(tokens.error());
            compiled[i] = std::move(*tokens);
        }
        auto items = irItems(compiled[units[i] == units[0] ? 0 : i], queries[i], irShapes);
        if (!items)
            return fail(items.error());
        ir[i] = std::move(*items);
        intern(ir[i], irIds);
    }

    const auto sourceRows = align(source[0], source[1]);
    const auto irRows = align(ir[0], ir[1]);
    const bool overlap = units[0] == units[1] && queries[0].first <= queries[1].last && queries[1].first <= queries[0].last;
    JsonWriter report;
    report.beginObject().key("left");
    writeRange(report, *units[0], queries[0]);
    report.key("right");
    writeRange(report, *units[1], queries[1]);
    report.key("source");
    writeRows(report, sourceRows);
    report.key("ir");
    writeRows(report, irRows);
    report.key("candidates").beginArray();
    std::size_t remaining = 128;
    const bool candidatesTruncated = writeCandidates(report, sourceRows, false, remaining) ||
                                     writeCandidates(report, irRows, true, remaining);
    report.endArray().key("estimates");
    writeEstimates(report, sourceRows, irRows, irIds.size(), overlap);
    report.key("caveats").beginArray()
        .string("Candidates are lexical or canonical IR observations, not proof of equivalence or safe extraction.")
        .string("Source candidates use simple C/C++ line spellings; preprocessing and complex literals are not modeled.")
        .string("IR uses -O2 -fno-inline in compiler function order and only tokens with lines in the selected ranges. Canonicalization removes literal values and some operand details.")
        .string("Estimates count one copy of aligned identical code lines and IR tokens before any helper or call overhead. IR bits use pair-local token frequencies, not binary size.");
    if (ir[0].empty() || ir[1].empty())
        report.string("At least one range has no line-attributed canonical IR.");
    if (overlap)
        report.string("The ranges overlap in one unit; no savings are estimated.");
    if (candidatesTruncated)
        report.string("Only the first 128 candidate locations are shown.");
    report.endArray().endObject();
    say(out, report.text() + "\n");
    return 0;
}
