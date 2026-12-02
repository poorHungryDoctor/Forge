#include "forge.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <numeric>
#include <random>

namespace {
constexpr std::string_view benchUsage =
    "usage: forge bench [--runs N] [--warmup N] [--max-regression PERCENT]\n"
    "                   -- A [args...] --vs B [args...]\n"
    "\n"
    "  --runs N                  measured pairs (default 20, 2-1000)\n"
    "  --warmup N                untimed pairs first (default 2, 0-1000)\n"
    "  --max-regression PERCENT  gate on the lower 95% confidence bound\n"
    "\n"
    "Pairs alternate A B and B A. Commands run without a shell or timeout, with EOF\n"
    "on stdin and stdout/stderr discarded. Wall time includes process startup.\n"
    "stdout: JSON samples, min/median/p95 in ms, and a paired bootstrap interval.\n"
    "On process failure, collected samples are reported without a comparison.\n"
    "stderr: progress and errors. Exit 0 complete, 1 process error, 2 bad arguments,\n"
    "3 when the lower bound for B's slowdown exceeds the nonnegative threshold.\n";

double median(std::span<const double> sorted)
{
    const std::size_t middle = sorted.size() / 2;
    return sorted.size() % 2 == 0 ? std::midpoint(sorted[middle - 1], sorted[middle]) : sorted[middle];
}

std::array<double, 2> bootstrapInterval(std::span<const double> changes)
{
    // Sample whole pairs (represented by their percent changes). Rejection avoids bias and keeps
    // the fixed-seed draws identical across standard libraries.
    std::mt19937 rng(0);
    const std::uint64_t bucket = (std::uint64_t{ 1 } << 32) / changes.size();
    std::vector<double> resample(changes.size());
    std::vector<double> estimates(2000);
    for (double& estimate : estimates) {
        for (double& change : resample) {
            std::size_t index;
            do {
                index = static_cast<std::size_t>(rng() / bucket);
            } while (index >= changes.size());
            change = changes[index];
        }
        std::sort(resample.begin(), resample.end());
        estimate = median(resample);
    }
    std::sort(estimates.begin(), estimates.end());
    // Nearest ranks for 2.5% and 97.5% (2,000 draws give 50 estimates per tail).
    return { estimates[49], estimates[1949] };
}

void writeSummary(JsonWriter& json, std::span<const std::string> command, std::span<const double> times)
{
    std::vector<double> sorted(times.begin(), times.end());
    std::sort(sorted.begin(), sorted.end());
    json.beginObject().key("argv").beginArray();
    for (const auto& arg : command)
        json.string(arg);
    json.endArray();
    if (sorted.empty())
        json.key("min_ms").null().key("median_ms").null().key("p95_ms").null();
    else {
        const auto p95 = sorted.size() - sorted.size() / 20 - 1; // ceil(0.95 * size) - 1
        json.key("min_ms").number(sorted.front()).key("median_ms").number(median(sorted)).key("p95_ms").number(sorted[p95]);
    }
    json.key("samples_ms").beginArray();
    for (double time : times)
        json.number(time);
    json.endArray().endObject();
}
} // namespace

int benchCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (args.size() == 1 && (args.front() == "--help" || args.front() == "-h")) {
        sayHelp(out, benchUsage);
        return 0;
    }
    auto invalid = [&](std::string message) {
        say(err, "forge bench: " + message + "\n");
        return 2;
    };
    std::size_t runs = 20;
    std::size_t warmups = 2;
    std::optional<double> threshold;
    while (!args.empty() && args.front() != "--") {
        const auto flag = args.front();
        if (flag != "--runs" && flag != "--warmup" && flag != "--max-regression")
            return invalid("unknown option '" + std::string(flag) + "'");
        if (args.size() < 2 || args[1] == "--")
            return invalid("missing value for " + std::string(flag));
        const auto value = args[1];
        if (flag == "--max-regression") {
            double percent = 0;
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, percent);
            if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(percent) || percent < 0)
                return invalid("--max-regression must be a finite nonnegative percentage");
            threshold = percent;
        } else {
            const auto count = parseUnsignedInt64(value);
            const bool measured = flag == "--runs";
            if (!count || *count > 1000 || (measured && *count < 2))
                return invalid(measured ? "--runs must be an integer from 2 to 1000"
                                        : "--warmup must be an integer from 0 to 1000");
            (measured ? runs : warmups) = static_cast<std::size_t>(*count);
        }
        args = args.subspan(2);
    }
    if (args.empty())
        return invalid("expected -- A [args...] --vs B [args...] (see --help)");
    args = args.subspan(1);
    const auto separator = std::ranges::find(args, "--vs");
    const auto split = static_cast<std::size_t>(separator - args.begin());
    if (split == 0 || split + 1 >= args.size() || args.front().empty() || args[split + 1].empty())
        return invalid("expected a nonempty command on each side of --vs");
    const auto candidate = args.subspan(split + 1);
    if (std::ranges::find(candidate, "--vs") != candidate.end())
        return invalid("expected exactly one --vs separator");
    for (auto arg : args)
        if (arg.find('\0') != std::string_view::npos || !validateUtf8(arg))
            return invalid("command arguments must be UTF-8 without NUL bytes");

    const std::array<std::vector<std::string>, 2> commands{
        std::vector<std::string>(args.begin(), separator),
        std::vector<std::string>(candidate.begin(), candidate.end())
    };
    std::array<std::vector<double>, 2> times;
    for (auto& side : times)
        side.reserve(runs);

    using Clock = std::chrono::steady_clock;
    auto runPairs = [&](std::size_t count, bool warmup) {
        for (std::size_t i = 0; i < count; ++i) {
            const std::string pair = std::string(warmup ? "forge bench: warmup pair " : "forge bench: pair ") + std::to_string(i + 1) + "/" + std::to_string(count);
            say(err, pair + (i % 2 == 0 ? " (A B)\n" : " (B A)\n"));
            for (std::size_t side : { i % 2, 1 - i % 2 }) {
                const auto& command = commands[side];
                const auto start = warmup ? Clock::time_point{} : Clock::now();
                auto result = runProcessQuiet(command.front(), std::span(command).subspan(1));
                const auto finish = warmup ? Clock::time_point{} : Clock::now();
                const auto name = side == 0 ? "A" : "B";
                if (!result || *result != 0) {
                    say(err, pair + ": " + name + (result ? " exited with code " + std::to_string(*result) : ": " + result.error()) + "\n");
                    return false;
                }
                if (!warmup) {
                    const double ms = std::chrono::duration<double, std::milli>(finish - start).count();
                    if (ms <= 0) {
                        say(err, pair + ": " + name + " elapsed time is below clock resolution\n");
                        return false;
                    }
                    times[side].push_back(ms);
                }
            }
        }
        return true;
    };
    const bool complete = runPairs(warmups, true) && runPairs(runs, false);
    if (times[0].empty() && times[1].empty())
        return 1;

    JsonWriter json;
    json.beginObject().key("pairs").integer(std::min(times[0].size(), times[1].size()))
        .key("warmup_pairs").integer(warmups).key("a");
    writeSummary(json, commands[0], times[0]);
    json.key("b");
    writeSummary(json, commands[1], times[1]);
    json.key("comparison");
    if (!complete) {
        json.null().endObject();
        say(out, json.text() + "\n");
        return 1;
    }

    std::vector<double> changes(runs);
    for (std::size_t i = 0; i < runs; ++i)
        changes[i] = 100 * (times[1][i] - times[0][i]) / times[0][i];
    std::sort(changes.begin(), changes.end());
    const auto [low, high] = bootstrapInterval(changes);
    const bool regression = threshold && low > *threshold;

    json.beginObject().key("median_change_pct").number(median(changes)).key("ci95_pct").beginArray().number(low).number(high).endArray().key("max_regression_pct");
    if (threshold)
        json.number(*threshold).key("regression").boolean(regression);
    else
        json.null().key("regression").null();
    json.endObject().endObject();
    say(out, json.text() + "\n");
    return regression ? 3 : 0;
}
