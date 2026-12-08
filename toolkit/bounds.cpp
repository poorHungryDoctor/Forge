#include "forge.h"

#include <algorithm>
#include <bit>
#include <cfenv>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace {

// Clang canonicalizes the grammar first. Keep quoted identifiers intact, and ignore comments.
std::vector<std::string> tokens(std::string_view line)
{
    std::vector<std::string> result;
    for (std::size_t i = 0; i < line.size();) {
        char c = line[i];
        if (c == ';')
            break;
        if (c == ' ' || c == '\t' || c == '\r') {
            ++i;
            continue;
        }
        if (std::string_view("=(),{}:[]").find(c) != std::string_view::npos) {
            result.emplace_back(1, c);
            ++i;
            continue;
        }
        std::size_t start = i++;
        bool quoted = c == '"';
        while (i < line.size()) {
            char next = line[i];
            if (next == '"') {
                quoted = !quoted;
                ++i;
            } else if (!quoted && (next == ' ' || next == '\t' || next == '\r' ||
                                   next == ';' || std::string_view("=(),{}:[]").find(next) != std::string_view::npos))
                break;
            else
                ++i;
        }
        result.emplace_back(line.substr(start, i - start));
    }
    return result;
}

bool scalar(std::string_view type)
{
    return type == "float" || type == "double";
}

bool unsupportedAttribute(std::string_view token)
{
    return token == "strictfp" || token.starts_with("\"denormal-fp-math") ||
           token.starts_with("\"unsafe-fp-math") ||
           (token.starts_with("\"no-") && token != "\"no-trapping-math\"") ||
           token.starts_with("\"approx-func-fp-math") || token.starts_with("\"less-precise-fpmad") ||
           token.starts_with("\"fp-contract");
}

double maximum(std::string_view type)
{
    return type == "float" ? static_cast<double>(std::numeric_limits<float>::max()) : std::numeric_limits<double>::max();
}

// Nonnegative arithmetic only. Advancing every rounded nonzero result encloses the exact real
// operation, including when a product underflows to zero on the analysis host.
double addUp(double a, double b)
{
    if (a == 0)
        return b;
    if (b == 0)
        return a;
    return std::nextafter(a + b, std::numeric_limits<double>::infinity());
}

double mulUp(double a, double b)
{
    if (a == 0 || b == 0)
        return 0;
    return std::nextafter(a * b, std::numeric_limits<double>::infinity());
}

double rounding(double magnitude, std::string_view type)
{
    if (magnitude == 0)
        return 0;
    double u = type == "float" ? 0x1p-24 : 0x1p-53;
    // eta/2 is unrepresentable in binary64: eta is a conservative replacement.
    double tiny = type == "float" ? 0x1p-150 : std::numeric_limits<double>::denorm_min();
    return addUp(mulUp(u, magnitude), tiny);
}

double computedMagnitude(const BoundsValue& value)
{
    return addUp(value.magnitude, value.absoluteError);
}

// One operation before its rounding: `magnitude` bounds the exact real result, `absoluteError` the
// error inherited from the operands, and `work` the operation on the computed operands.
struct Unrounded {
    double magnitude = 0, absoluteError = 0, work = 0;
};

// `value` itself as an operand.
Unrounded unrounded(const BoundsValue& value)
{
    return { value.magnitude, value.absoluteError, computedMagnitude(value) };
}

// `a` times `b`: |ab - a'b'| <= Ma*Eb + Mb*Ea + Ea*Eb for |a' - a| <= Ea, |b' - b| <= Eb.
Unrounded product(const Unrounded& a, const Unrounded& b)
{
    return { mulUp(a.magnitude, b.magnitude),
             addUp(addUp(mulUp(a.magnitude, b.absoluteError), mulUp(b.magnitude, a.absoluteError)),
                   mulUp(a.absoluteError, b.absoluteError)),
             mulUp(a.work, b.work) };
}

// `a` plus or minus `b`.
Unrounded sum(const Unrounded& a, const Unrounded& b)
{
    return { addUp(a.magnitude, b.magnitude), addUp(a.absoluteError, b.absoluteError), addUp(a.work, b.work) };
}

// Sets `result` to `exact` rounded once to `result.precision`, which adds u*work + eta/2 to the
// error. Rejects a possible overflow.
std::expected<void, std::string> roundOnce(BoundsValue& result, const Unrounded& exact)
{
    double q = rounding(exact.work, result.precision);
    if (addUp(exact.work, q) > maximum(result.precision))
        return std::unexpected("possible floating-point overflow");
    result.magnitude = exact.magnitude;
    result.absoluteError = addUp(exact.absoluteError, q);
    return {};
}

std::expected<double, std::string> constant(std::string_view text, std::string_view type)
{
    if (text == "+inf" || text == "-inf" || text == "nan" || text == "+nan" || text == "-nan")
        return std::unexpected("non-finite constant " + std::string(text));
    double value = 0;
    if (text.starts_with("0x")) {
        std::uint64_t bits = 0;
        auto [end, error] = std::from_chars(text.data() + 2, text.data() + text.size(), bits, 16);
        if (text.size() != 18 || error != std::errc() || end != text.data() + text.size())
            return std::unexpected("unsupported floating-point constant " + std::string(text));
        value = std::bit_cast<double>(bits);
    } else {
        auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc() || end != text.data() + text.size())
            return std::unexpected("unsupported floating-point constant " + std::string(text));
    }
    if (!std::isfinite(value) || std::abs(value) > maximum(type))
        return std::unexpected("non-finite or out-of-range constant " + std::string(text));
    if (type == "float" && static_cast<double>(static_cast<float>(value)) != value)
        return std::unexpected("constant is not exactly representable as float");
    return std::abs(value);
}

struct Analyzer {
    BoundsReport report;
    std::unordered_map<std::string, BoundsValue> values;
    std::string returnType;
    bool returned = false;
    bool sawInstruction = false;
    unsigned blocks = 0;
    std::set<std::string> attributeGroups;

    std::expected<BoundsValue, std::string> operand(std::string_view name, std::string_view type)
    {
        if (auto found = values.find(std::string(name)); found != values.end()) {
            if (found->second.precision != type)
                return std::unexpected("operand precision mismatch for " + std::string(name));
            return found->second;
        }
        if (name.starts_with('%'))
            return std::unexpected("unknown SSA value " + std::string(name));
        auto magnitude = constant(name, type);
        if (!magnitude)
            return std::unexpected(magnitude.error());
        return BoundsValue{ std::string(name), std::string(type), *magnitude, 0 };
    }

    std::expected<void, std::string> header(const std::vector<std::string>& t, std::span<const double> magnitudes)
    {
        auto name = std::find_if(t.begin(), t.end(), [](const std::string& token) { return token.starts_with('@'); });
        if (name == t.end() || name == t.begin() || !scalar(*(name - 1)))
            return std::unexpected("function must return scalar float or double");
        returnType = *(name - 1);
        std::size_t at = static_cast<std::size_t>(name - t.begin()) + 1;
        if (at >= t.size() || t[at++] != "(")
            return std::unexpected("unsupported function signature");
        std::size_t index = 0;
        while (at < t.size() && t[at] != ")") {
            std::string type = t[at++];
            if (!scalar(type))
                return std::unexpected("only scalar float/double arguments are supported");
            // These attributes do not alter arithmetic. Reject all others rather than guessing.
            if (at < t.size() && t[at] == "noundef")
                ++at;
            if (at >= t.size() || !t[at].starts_with('%'))
                return std::unexpected("unsupported parameter attributes or unnamed argument");
            std::string parameter = t[at++];
            if (index >= magnitudes.size())
                return std::unexpected("one magnitude is required for every argument");
            double magnitude = magnitudes[index++];
            if (!std::isfinite(magnitude) || magnitude < 0 || magnitude > maximum(type))
                return std::unexpected("invalid magnitude for " + parameter);
            BoundsValue value{ parameter, type, magnitude, 0 };
            report.inputs.push_back(value);
            if (!values.emplace(parameter, value).second)
                return std::unexpected("duplicate parameter " + parameter);
            if (at >= t.size() || (t[at] != "," && t[at] != ")"))
                return std::unexpected("unsupported function signature");
            if (t[at] == ",")
                ++at;
        }
        if (index != magnitudes.size())
            return std::unexpected("one magnitude is required for every argument");
        return {};
    }

    std::expected<void, std::string> instruction(std::vector<std::string> t, int line)
    {
        if (t.empty())
            return {};
        for (std::size_t i = 0; i + 1 < t.size(); ++i)
            if (t[i] == "," && t[i + 1].starts_with('!')) {
                for (std::size_t j = i; j < t.size(); ++j)
                    if (t[j].starts_with('!') && t[j] != "!dbg" &&
                        (t[j].size() < 2 || t[j][1] < '0' || t[j][1] > '9'))
                        return std::unexpected("unsupported instruction metadata " + t[j]);
                t.resize(i);
                break;
            }
        if (t.size() == 2 && t[1] == ":") {
            if (++blocks > 1 || sawInstruction)
                return std::unexpected("multiple basic blocks are unsupported");
            return {};
        }
        if (returned)
            return std::unexpected("instruction after return");
        sawInstruction = true;
        if (t[0] == "ret") {
            if (t.size() != 3 || t[1] != returnType)
                return std::unexpected("only scalar returns are supported");
            auto value = operand(t[2], t[1]);
            if (!value)
                return std::unexpected(value.error());
            report.result = *value;
            returned = true;
            return {};
        }
        if (t.size() < 5 || !t[0].starts_with('%') || t[1] != "=")
            return std::unexpected("unsupported instruction " + t[0]);
        std::string opcode = t[2];
        BoundsValue result{ t[0], "", 0, 0 };
        unsigned roundings = 0;
        if (opcode == "fadd" || opcode == "fsub" || opcode == "fmul") {
            if (t.size() != 7 || !scalar(t[3]) || t[5] != ",")
                return std::unexpected("unsupported arithmetic type or flags (including fast-math)");
            result.precision = t[3];
            auto a = operand(t[4], t[3]), b = operand(t[6], t[3]);
            if (!a || !b)
                return std::unexpected(!a ? a.error() : b.error());
            // A value minus itself is exactly zero.
            Unrounded exact;
            if (opcode == "fmul")
                exact = product(unrounded(*a), unrounded(*b));
            else if (opcode != "fsub" || t[4] != t[6])
                exact = sum(unrounded(*a), unrounded(*b));
            if (auto rounded = roundOnce(result, exact); !rounded)
                return rounded;
            roundings = 1;
        } else if (opcode == "fneg") {
            if (t.size() != 5 || !scalar(t[3]))
                return std::unexpected("unsupported fneg type or flags");
            auto a = operand(t[4], t[3]);
            if (!a)
                return std::unexpected(a.error());
            result.precision = t[3];
            result.magnitude = a->magnitude;
            result.absoluteError = a->absoluteError;
        } else if (opcode == "fpext" || opcode == "fptrunc") {
            bool widening = opcode == "fpext";
            if (t.size() != 7 || t[5] != "to" || t[3] != (widening ? "float" : "double") ||
                t[6] != (widening ? "double" : "float"))
                return std::unexpected("unsupported precision conversion");
            auto a = operand(t[4], t[3]);
            if (!a)
                return std::unexpected(a.error());
            result.precision = t[6];
            result.magnitude = a->magnitude;
            result.absoluteError = a->absoluteError;
            if (!widening) {
                if (auto rounded = roundOnce(result, unrounded(*a)); !rounded)
                    return rounded;
                roundings = 1;
            }
        } else if (opcode == "call" || (opcode == "tail" && t[3] == "call")) {
            // Clang -O2 emits both: `tail` only permits a tail call, and a `noundef` return only
            // asserts a defined value. Neither changes the arithmetic.
            if (opcode == "tail")
                t.erase(t.begin() + 2);
            if (t.size() > 3 && t[3] == "noundef")
                t.erase(t.begin() + 3);
            if (t.size() == 16 && t.back().starts_with('#')) {
                attributeGroups.insert(t.back());
                t.pop_back();
            }
            std::string suffix = t.size() > 3 && t[3] == "float" ? ".f32" : ".f64";
            if (t.size() != 15 || !scalar(t[3]) || (t[4] != "@llvm.fma" + suffix && t[4] != "@llvm.fmuladd" + suffix) ||
                t[5] != "(" || t[6] != t[3] || t[8] != "," || t[9] != t[3] || t[11] != "," ||
                t[12] != t[3] || t[14] != ")")
                return std::unexpected("only unflagged llvm.fma and llvm.fmuladd intrinsic calls are supported");
            result.precision = t[3];
            auto a = operand(t[7], t[3]), b = operand(t[10], t[3]), c = operand(t[13], t[3]);
            if (!a || !b || !c)
                return std::unexpected(!a ? a.error() : !b ? b.error()
                                                           : c.error());
            Unrounded exactProduct = product(unrounded(*a), unrounded(*b));
            if (t[4] == "@llvm.fma" + suffix) {
                if (auto rounded = roundOnce(result, sum(exactProduct, unrounded(*c))); !rounded)
                    return rounded;
                opcode = "fma";
                roundings = 1;
            } else {
                // The backend may fuse it or not. The unfused bound, product rounded and then the
                // sum, is never below the fused one (README derivation), so it covers both.
                BoundsValue roundedProduct{ result.name, result.precision, 0, 0 };
                if (auto rounded = roundOnce(roundedProduct, exactProduct); !rounded)
                    return rounded;
                if (auto rounded = roundOnce(result, sum(unrounded(roundedProduct), unrounded(*c))); !rounded)
                    return rounded;
                opcode = "fmuladd";
                roundings = 2;
            }
        } else
            return std::unexpected("unsupported opcode " + opcode);
        if (!std::isfinite(result.magnitude) || !std::isfinite(result.absoluteError) ||
            !std::isfinite(computedMagnitude(result)))
            return std::unexpected("analysis bound exceeds binary64 range");
        if (!values.emplace(result.name, result).second)
            return std::unexpected("duplicate SSA value " + result.name);
        report.roundingOperations += roundings;
        report.steps.push_back(BoundsStep{ result, opcode, line });
        return {};
    }
};

// Advance before shortest-round-trip formatting so the decimal text is also an upper bound.
void upperNumber(JsonWriter& writer, double value)
{
    if (value == std::numeric_limits<double>::max())
        writer.number(value, 0);
    else
        writer.number(value == 0 ? 0 : std::nextafter(value, std::numeric_limits<double>::infinity()));
}

void writeValue(JsonWriter& writer, const BoundsValue& value)
{
    writer.key("name").string(value.name).key("precision").string(value.precision).key("magnitude");
    upperNumber(writer, value.magnitude);
    writer.key("absoluteError");
    upperNumber(writer, value.absoluteError);
}

} // namespace

std::expected<BoundsReport, std::string> boundIr(std::string_view clang, std::string_view ir,
                                                 std::string_view function, std::span<const double> magnitudes)
{
    static_assert(std::numeric_limits<double>::is_iec559 && std::numeric_limits<double>::digits == 53);
    static_assert(std::numeric_limits<float>::is_iec559 && std::numeric_limits<float>::digits == 24);
    volatile double tiny = std::numeric_limits<double>::denorm_min();
    volatile double normal = std::numeric_limits<double>::min();
    volatile double one = 1;
    volatile double half = 0.5;
    double retained = tiny * one, subnormal = normal * half;
    if (std::fegetround() != FE_TONEAREST || std::bit_cast<std::uint64_t>(retained) != 1 ||
        std::bit_cast<std::uint64_t>(subnormal) != (std::uint64_t{ 1 } << 51))
        return std::unexpected("analysis host requires round-to-nearest and gradual binary64 underflow");
    auto parsed = runProcess(clang, std::vector<std::string>{ "-cc1", "-x", "ir", "-emit-llvm", "-disable-llvm-passes", "-Wno-override-module", "-o", "-", "-" }, ir);
    if (!parsed)
        return std::unexpected(parsed.error());
    if (parsed->exitCode != 0)
        return std::unexpected("LLVM IR validation failed:\n" + parsed->err);
    if (!parsed->err.empty())
        return std::unexpected("LLVM IR reader diagnostics:\n" + parsed->err);
    Analyzer analyzer;
    analyzer.report.function = function;
    bool inside = false, found = false;
    int line = 0;
    // Function attributes can be in a group after its body; inspect only the selected group.
    std::vector<std::vector<std::string>> attributes;
    std::string_view canonical = parsed->out;
    for (std::size_t start = 0; start < canonical.size();) {
        std::size_t end = canonical.find('\n', start);
        if (end == std::string_view::npos)
            end = canonical.size();
        auto t = tokens(canonical.substr(start, end - start));
        start = end + 1;
        ++line;
        if (t.empty())
            continue;
        if (t[0] == "attributes") {
            attributes.push_back(t);
            continue;
        }
        if (t[0] == "define") {
            auto name = std::find(t.begin(), t.end(), "@" + std::string(function));
            if (name == t.end())
                continue;
            found = inside = true;
            for (const auto& token : t) {
                if (unsupportedAttribute(token))
                    return std::unexpected("unsupported function floating-point attributes");
                if (token.starts_with('#'))
                    analyzer.attributeGroups.insert(token);
            }
            auto header = analyzer.header(t, magnitudes);
            if (!header)
                return std::unexpected(header.error());
            continue;
        }
        if (!inside)
            continue;
        if (t[0] == "}") {
            inside = false;
            continue;
        }
        auto step = analyzer.instruction(std::move(t), line);
        if (!step)
            return std::unexpected("function " + std::string(function) + ", canonical IR line " +
                                   std::to_string(line) + ": " + step.error());
    }
    if (!found)
        return std::unexpected("function not found: " + std::string(function));
    for (const auto& group : attributes) {
        if (group.size() < 2 || !analyzer.attributeGroups.contains(group[1]))
            continue;
        for (const auto& token : group) {
            if (unsupportedAttribute(token))
                return std::unexpected("unsupported function floating-point attributes in " + group[1]);
        }
    }
    if (inside || !analyzer.returned)
        return std::unexpected("function has no supported return");
    return analyzer.report;
}

int boundsCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    constexpr std::string_view usage =
        "usage: forge bounds <file.ll> --function <name> --magnitudes <m0,m1,...>\n"
        "\n"
        "Bound roundoff relative to the supplied LLVM IR graph over the reals.\n"
        "Magnitudes are finite nonnegative upper bounds on exact scalar arguments, in\n"
        "argument order. Use --magnitudes \"\" for a function with no arguments.\n"
        "Supports one basic block, float/double, fadd/fsub/fmul/fneg, fpext/fptrunc,\n"
        "llvm.fma and llvm.fmuladd (Clang's `a*b + c`, bounded for both its fused and\n"
        "unfused evaluation). Requires round-to-nearest, gradual underflow, and the\n"
        "pinned clang LLVM reader. Unsupported instructions/flags/attributes and\n"
        "possible overflow are named errors.\n"
        "stdout: one JSON report with conservative magnitude and absolute-error bounds.\n"
        "stderr: errors. Exit 0: bounded under the stated assumptions; exit 2: no\n"
        "bound.\n";
    auto fail = [&](std::string_view message) {
        say(err, "forge bounds: ");
        say(err, message);
        say(err, "\n");
        return 2;
    };
    if (args.size() == 1 && (args[0] == "--help" || args[0] == "-h")) {
        sayHelp(out, usage);
        return 0;
    }
    if (args.size() != 5 || args[0].starts_with('-') || args[1] != "--function" ||
        args[2].empty() || args[3] != "--magnitudes")
        return fail(usage);
    std::vector<double> magnitudes;
    if (!args[4].empty()) {
        for (std::size_t start = 0; start <= args[4].size();) {
            std::size_t end = args[4].find(',', start);
            if (end == std::string_view::npos)
                end = args[4].size();
            std::string_view text = args[4].substr(start, end - start);
            double value = 0;
            auto [after, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc() || after != text.data() + text.size() || !std::isfinite(value) || value < 0)
                return fail("magnitudes must be comma-separated finite nonnegative numbers");
            // Enclose the supplied decimal, not just its nearest binary64 approximation.
            if (value != 0 && value != std::numeric_limits<double>::max())
                value = std::nextafter(value, std::numeric_limits<double>::infinity());
            magnitudes.push_back(value);
            if (end == args[4].size())
                break;
            start = end + 1;
        }
    }
    auto ir = readFile(args[0]);
    if (!ir)
        return fail(ir.error());
    CompileCommand command;
    command.file = "input.c";
    command.arguments = { "clang" };
    auto clang = findPinnedClang(command);
    if (!clang)
        return fail(clang.error());
    auto report = boundIr(*clang, *ir, args[2], magnitudes);
    if (!report)
        return fail(report.error());
    JsonWriter writer;
    writer.beginObject().key("function").string(report->function).key("status").string("bounded").key("reference").string("same IR graph evaluated over the reals").key("assumptions").beginArray().string("exact finite floating-point inputs within the supplied magnitudes").string("IEEE binary32/binary64 round-to-nearest, ties-to-even").string("gradual underflow; no flush-to-zero or denormals-are-zero").string("execution follows this IR graph; no later reassociation or approximate operations").endArray().key("roundingOperations").integer(report->roundingOperations).key("inputs").beginArray();
    for (const auto& input : report->inputs) {
        writer.beginObject();
        writeValue(writer, input);
        writer.endObject();
    }
    writer.endArray().key("instructions").beginArray();
    for (const auto& step : report->steps) {
        writer.beginObject().key("opcode").string(step.opcode).key("irLine").integer(step.irLine);
        writeValue(writer, step.value);
        writer.endObject();
    }
    writer.endArray().key("result").beginObject();
    writeValue(writer, report->result);
    writer.endObject().endObject();
    say(out, writer.text());
    say(out, "\n");
    return 0;
}
