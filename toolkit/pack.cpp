#include "forge.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>

namespace {
constexpr std::array<std::string_view, 3> splitNames{ "train", "val", "test" };
constexpr std::string_view packUsage =
    "usage: forge pack [--group FIELD [--ratios TRAIN:VAL:TEST]]\n"
    "                  [--ctx TOKENS [--length-field FIELD]] [FILE|-]\n"
    "\n"
    "  --group FIELD         split by a top-level string or signed 64-bit integer ID\n"
    "  --ratios A:B:C        whole percentages summing to 100 (default 80:10:10)\n"
    "  --ctx TOKENS          pack records into windows of this capacity\n"
    "  --length-field FIELD  top-level integer token count (default tokens)\n"
    "\n"
    "Use --group, --ctx, or both. Input: UTF-8 JSONL from FILE or stdin.\n"
    "Output: JSONL labeled records or first-fit decreasing windows; combined mode\n"
    "packs each split separately. No tokenizer, truncation, or inserted padding.\n"
    "Exit 0 complete, 1 invalid/unreadable input, 2 bad arguments.\n";

struct PackOptions {
    std::optional<std::string_view> file;
    std::optional<std::string_view> group;
    std::array<std::uint64_t, 3> ratios{ 80, 10, 10 };
    std::uint64_t capacity = 0;
    std::string_view lengthField = "tokens";
};

std::optional<std::array<std::uint64_t, 3>> parseRatios(std::string_view text)
{
    const auto first = text.find(':');
    if (first == text.npos)
        return std::nullopt;
    const auto second = text.find(':', first + 1);
    if (second == text.npos)
        return std::nullopt;
    auto train = parseUnsignedInt64(text.substr(0, first));
    auto val = parseUnsignedInt64(text.substr(first + 1, second - first - 1));
    auto test = parseUnsignedInt64(text.substr(second + 1));
    if (!train || !val || !test || *train > 100 || *val > 100 || *test > 100 || *train + *val + *test != 100)
        return std::nullopt;
    return std::array{ *train, *val, *test };
}

std::expected<PackOptions, std::string> parseOptions(std::span<const std::string_view> args)
{
    PackOptions options;
    bool endOfOptions = false;
    bool hasRatios = false;
    bool hasLengthField = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto arg = args[i];
        if (!endOfOptions && arg == "--") {
            endOfOptions = true;
            continue;
        }
        if (!endOfOptions && arg.size() > 1 && arg.front() == '-') {
            if (arg != "--group" && arg != "--ratios" && arg != "--ctx" && arg != "--length-field")
                return std::unexpected("unknown option '" + std::string(arg) + "'");
            if (++i == args.size() || args[i].empty() || args[i].starts_with("--"))
                return std::unexpected("missing value for " + std::string(arg));
            const auto value = args[i];
            if (arg == "--group") {
                options.group = value;
            } else if (arg == "--ratios") {
                auto ratios = parseRatios(value);
                if (!ratios)
                    return std::unexpected("--ratios needs three whole percentages summing to 100");
                options.ratios = *ratios;
                hasRatios = true;
            } else if (arg == "--ctx") {
                auto capacity = parseUnsignedInt64(value);
                if (!capacity || *capacity == 0)
                    return std::unexpected("--ctx must be a positive integer");
                options.capacity = *capacity;
            } else {
                options.lengthField = value;
                hasLengthField = true;
            }
        } else {
            if (options.file)
                return std::unexpected("expected at most one input file");
            options.file = arg;
        }
    }
    if (hasRatios && !options.group)
        return std::unexpected("--ratios requires --group");
    if (hasLengthField && options.capacity == 0)
        return std::unexpected("--length-field requires --ctx");
    if (!options.group && options.capacity == 0)
        return std::unexpected("expected --group or --ctx (see --help)");
    return options;
}

struct Record {
    std::string_view text;
    std::uint64_t tokens = 0;
    std::size_t split = 0;
};

std::expected<const JsonValue*, std::string> uniqueField(const JsonValue& row, std::string_view key)
{
    const JsonValue* found = nullptr;
    for (std::size_t i = 0; i < row.objKeys.size(); ++i) {
        if (row.objKeys[i] == key) {
            if (found)
                return std::unexpected("duplicate field '" + std::string(key) + "'");
            found = &row.objVals[i];
        }
    }
    if (!found)
        return std::unexpected("missing field '" + std::string(key) + "'");
    return found;
}

std::optional<std::uint64_t> hashGroup(const JsonValue& group)
{
    if (group.isString() && !group.strVal.empty() && validateUtf8(group.strVal))
        return fnv1a64("s:" + group.strVal);
    if (group.isNumber()) {
        const auto& text = group.numRaw;
        std::int64_t number = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
        if (result.ec == std::errc{} && result.ptr == text.data() + text.size())
            return fnv1a64("i:" + std::to_string(number));
    }
    return std::nullopt;
}

std::expected<Record, std::string> readRecord(std::string_view text, const PackOptions& options)
{
    if (auto utf8 = validateUtf8(text); !utf8)
        return std::unexpected(utf8.error());
    auto row = parseJsonDetailed(text);
    if (!row)
        return std::unexpected("invalid JSON at byte " + std::to_string(row.error().column) + ": " + row.error().message);
    if (!row->isObject())
        return std::unexpected("expected a JSON object");
    Record record{ text };
    if (options.group) {
        auto value = uniqueField(*row, *options.group);
        if (!value)
            return std::unexpected(value.error());
        auto hash = hashGroup(**value);
        if (!hash)
            return std::unexpected("group field '" + std::string(*options.group) + "' must be a nonempty string or signed 64-bit integer");
        const auto bucket = *hash % 100;
        if (bucket >= options.ratios[0])
            record.split = bucket < options.ratios[0] + options.ratios[1] ? 1 : 2;
    }
    if (options.capacity > 0) {
        auto value = uniqueField(*row, options.lengthField);
        if (!value)
            return std::unexpected(value.error());
        auto length = (*value)->isNumber() ? parseUnsignedInt64((*value)->numRaw) : std::nullopt;
        if (!length || *length == 0 || *length > options.capacity)
            return std::unexpected("length field '" + std::string(options.lengthField) + "' must be an integer from 1 to --ctx (" +
                                   std::to_string(options.capacity) + ")");
        record.tokens = *length;
    }
    return record;
}

// Each tree node stores the maximum free space under it, so finding the first fitting window takes
// one left-biased descent instead of a linear scan.
std::size_t writeWindows(Sink out, std::vector<const Record*>& rows, std::uint64_t capacity, std::string_view split)
{
    if (rows.empty())
        return 0;
    std::stable_sort(rows.begin(), rows.end(), [](const Record* a, const Record* b) { return a->tokens > b->tokens; });
    const auto leaves = std::bit_ceil(rows.size());
    std::vector<std::uint64_t> free(leaves * 2);
    std::vector<std::vector<const Record*>> windows;
    for (const Record* row : rows) {
        std::size_t index = 1;
        if (free[index] < row->tokens) {
            index = leaves + windows.size();
            free[index] = capacity;
            windows.emplace_back();
        } else {
            while (index < leaves) {
                index *= 2;
                if (free[index] < row->tokens)
                    ++index;
            }
        }
        windows[index - leaves].push_back(row);
        free[index] -= row->tokens;
        for (index /= 2; index > 0; index /= 2)
            free[index] = std::max(free[index * 2], free[index * 2 + 1]);
    }
    const std::string prefix = split.empty() ? "{" : "{\"split\":\"" + std::string(split) + "\",";
    for (std::size_t i = 0; i < windows.size(); ++i) {
        const auto padding = free[leaves + i];
        say(out, prefix + "\"tokens\":" + std::to_string(capacity - padding) + ",\"padding\":" + std::to_string(padding) + ",\"records\":[");
        bool first = true;
        for (const Record* record : windows[i]) {
            if (!first)
                say(out, ",");
            first = false;
            say(out, record->text);
        }
        say(out, "]}\n");
    }
    return windows.size();
}
} // namespace

int runPackWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    if (args.size() == 1 && (args.front() == "--help" || args.front() == "-h")) {
        sayHelp(out, packUsage);
        return 0;
    }
    auto options = parseOptions(args);
    if (!options) {
        say(err, "forge pack: " + options.error() + "\n");
        return 2;
    }
    auto input = loadCliInput("forge pack", options->file, io);
    if (!input) {
        say(err, input.error().second);
        return input.error().first;
    }
    say(err, "forge pack: reading " + input->sourceName + "\n");
    auto remaining = input->bytes();
    if (remaining.starts_with("\xEF\xBB\xBF"))
        remaining.remove_prefix(3);
    std::vector<Record> records;
    for (std::size_t lineNumber = 1; !remaining.empty(); ++lineNumber) {
        const auto newline = remaining.find('\n');
        const auto line = trim(remaining.substr(0, newline));
        remaining.remove_prefix(newline == remaining.npos ? remaining.size() : newline + 1);
        if (line.empty())
            continue;
        auto record = readRecord(line, *options);
        if (!record) {
            say(err, "forge pack: " + input->sourceName + ":" + std::to_string(lineNumber) + ": " + record.error() + "\n");
            return 1;
        }
        records.push_back(*record);
    }
    if (options->capacity == 0) {
        for (const auto& record : records) {
            say(out, "{\"split\":\"" + std::string(splitNames[record.split]) + "\",\"record\":");
            say(out, record.text);
            say(out, "}\n");
        }
        say(err, "forge pack: wrote " + std::to_string(records.size()) + " labeled records\n");
    } else {
        std::array<std::vector<const Record*>, 3> splits;
        for (const auto& record : records)
            splits[record.split].push_back(&record);
        std::size_t windows = 0;
        for (std::size_t i = 0; i < splits.size(); ++i)
            windows += writeWindows(out, splits[i], options->capacity, options->group ? splitNames[i] : std::string_view{});
        say(err, "forge pack: wrote " + std::to_string(records.size()) + " records in " + std::to_string(windows) + " windows\n");
    }
    return 0;
}

int packCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    return runPackWithIo(args, out, err, JsonIo{ readRealStdin, realStdinIsTty });
}
