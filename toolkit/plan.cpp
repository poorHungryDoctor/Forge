// forge plan: DAG validation, waves, critical path, min-cuts, scheduling, and mode optimization.
#include "forge.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using u128 = unsigned __int128;

double i128ToDouble(i128 v)
{
    if (v < 0)
        return -i128ToDouble(-v);
    u128 u = static_cast<u128>(v);
    std::uint64_t hi = static_cast<std::uint64_t>(u >> 64);
    std::uint64_t lo = static_cast<std::uint64_t>(u);
    return static_cast<double>(hi) * 18446744073709551616.0 + static_cast<double>(lo);
}

// Exact unsigned 128-bit by 64-bit division without calling compiler-rt __divti3/__udivti3 (MSVC's
// libcmt.lib does not provide them under clang-cl /MT).
u128 u128DivU64(u128 num, std::uint64_t den)
{
    std::uint64_t hi = static_cast<std::uint64_t>(num >> 64);
    std::uint64_t lo = static_cast<std::uint64_t>(num);
    if (hi == 0)
        return static_cast<u128>(lo / den);
    std::uint64_t qHi = hi / den;
    std::uint64_t rem = hi % den;
    std::uint64_t qLo = 0;
    for (int bit = 63; bit >= 0; --bit) {
        bool carry = (rem >> 63) != 0;
        rem = (rem << 1) | ((lo >> bit) & 1ULL);
        if (carry || rem >= den) {
            rem -= den;
            qLo |= (1ULL << bit);
        }
    }
    return (static_cast<u128>(qHi) << 64) | static_cast<u128>(qLo);
}

constexpr std::int64_t kI64Max = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kI64Min = std::numeric_limits<std::int64_t>::min();
constexpr std::size_t kAutoBitsetLimit = 4096;

bool checkedAdd(std::int64_t a, std::int64_t b, std::int64_t& out)
{
    i128 s = static_cast<i128>(a) + static_cast<i128>(b);
    if (s > kI64Max || s < kI64Min)
        return false;
    out = static_cast<std::int64_t>(s);
    return true;
}

bool checkedSub(std::int64_t a, std::int64_t b, std::int64_t& out)
{
    i128 d = static_cast<i128>(a) - static_cast<i128>(b);
    if (d > kI64Max || d < kI64Min)
        return false;
    out = static_cast<std::int64_t>(d);
    return true;
}

std::int64_t satAddI64(std::int64_t a, std::int64_t b, bool& saturated)
{
    i128 s = static_cast<i128>(a) + static_cast<i128>(b);
    if (s > kI64Max) {
        saturated = true;
        return kI64Max;
    }
    return static_cast<std::int64_t>(s);
}

std::string planUsage()
{
    return "usage: forge plan <subcommand> [options] [file|-]\n"
           "\n"
           "subcommands:\n"
           "  check      Validate graph, report SCCs/cycles and redundant edges;\n"
           "             --reduce writes reduced plan JSON\n"
           "  waves      Canonical topological order, parallel waves, and ready\n"
           "             frontier (--done <id>...)\n"
           "  critical   CPM (es/ef/ls/lf/slack, critical paths), dominator choke points,\n"
           "             --slip, group rollups\n"
           "  cut        Exact Dinic min s-t vertex/edge cut\n"
           "             (--from <id>... --to <id>... --vertex|--edge)\n"
           "  schedule   Worker/lock/resource-constrained schedule (-j N,\n"
           "             --pin <id>:<start>, serial SGS + exact BnB)\n"
           "  optimize   Precedence-only optimization: modes, unit-step crashing\n"
           "             (mcf-crash), --pareto, --emit-plan\n"
           "  diff       Compare two plans: structural diff, CPM impact, and optional\n"
           "             scheduled diff (--schedule/-j/--pin)\n"
           "  whatif     Counterfactual replay: --trace, task/lock leverage ranking,\n"
           "             worker sweep, and scenario edits\n"
           "  run        Execute each task's \"run\" argv: -j N, locks, content-hash skips,\n"
           "             timeouts, --trace; previews unless --apply\n"
           "\n"
           "shared options:\n"
           "  --reach <id>     Restrict to predecessor closure of <id> (repeatable;\n"
           "                   waves/critical/schedule/optimize/whatif)\n"
           "  --group <name>   Report filter only on full-graph results\n"
           "                   (waves/critical/schedule)\n"
           "  --text           Human-readable tables / ASCII Gantt instead of compact JSON\n"
           "  --mermaid        Mermaid diagram output (waves/critical/cut/schedule)\n"
           "  --help, -h       Show help\n"
           "\n"
           "input: file path, '-' for stdin, or omitted file when stdin is piped/redirected.\n"
           "       Omitting the file on an interactive terminal exits 2 instead of blocking.\n"
           "exit codes: 0 success, 1 invalid graph / infeasible / unseparable / budget\n"
           "            exhausted / overflow / I/O error,\n"
           "            2 invalid CLI arguments, TTY stdin with no file, malformed JSON, or\n"
           "            schema validation error.\n";
}

// --- Input loading ---

std::expected<LoadedCliInput, std::pair<int, std::string>> loadInput(std::optional<std::string_view> fileArg,
                                                                     const JsonIo& io)
{
    return loadCliInput("forge plan", fileArg, io);
}

std::expected<std::int64_t, std::string> parseCliInt64(std::string_view text, std::string_view flag,
                                                       std::int64_t minVal = kI64Min)
{
    if (text.empty())
        return std::unexpected("invalid value for " + std::string(flag) + ": empty");
    std::size_t start = 0;
    if (text[0] == '-') {
        if (text.size() == 1)
            return std::unexpected("invalid value for " + std::string(flag) + ": '" + std::string(text) + "'");
        start = 1;
    }
    for (std::size_t i = start; i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9')
            return std::unexpected("invalid integer for " + std::string(flag) + ": '" + std::string(text) + "'");
    }
    std::int64_t val = 0;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), val);
    if (ec != std::errc() || end != text.data() + text.size())
        return std::unexpected("integer out of range for " + std::string(flag) + ": '" + std::string(text) + "'");
    if (val < minVal)
        return std::unexpected(std::string(flag) + " must be >= " + std::to_string(minVal) + ", got " +
                               std::to_string(val));
    return val;
}

// --- Schema types & strict parser ---

struct PlanMode {
    std::string name;
    std::int64_t duration = 1;
    std::int64_t cost = 0;
    std::vector<std::string> locks; // deduplicated, preserving input order
    std::map<std::string, std::int64_t> uses;
};

struct PlanTask {
    std::string id;
    std::vector<std::string> after; // deduplicated, preserving first-seen input order
    std::vector<std::string> duplicateAfter;
    bool hasModes = false;
    bool hasDuration = false;
    bool hasCost = false;
    bool hasMinDuration = false;
    bool hasCrashCostPerUnit = false;
    bool hasAfter = false;
    bool hasLocks = false;
    bool hasUses = false;
    bool hasGroup = false;
    std::int64_t duration = 1;
    std::int64_t cost = 0;
    std::int64_t minDuration = 1;
    std::int64_t crashCostPerUnit = 0;
    std::vector<std::string> locks;
    std::map<std::string, std::int64_t> uses;
    std::vector<PlanMode> modes;
    std::string group;
    std::optional<JsonValue> meta;
    // Read only by `plan run`; every other subcommand ignores them (and --reduce/--emit-plan copy
    // them).
    std::vector<std::string> run; // argv, no shell; empty: no command, so run treats the task as a no-op
    bool hasIo = false;           // inputs and outputs declared (always both or neither)
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    std::optional<std::int64_t> timeoutMs;
    std::string depfile; // the Make-format dependency file the command writes; empty: none
    bool cache = true;   // false: never stored in or restored from --cache

    bool isCrashable() const { return hasMinDuration; }

    // Baseline values used by waves/critical/cut/schedule (modes[0] if hasModes).
    std::int64_t baseDuration() const { return hasModes ? modes[0].duration : duration; }
    std::int64_t baseCost() const { return hasModes ? modes[0].cost : cost; }
    const std::vector<std::string>& baseLocks() const { return hasModes ? modes[0].locks : locks; }
    const std::map<std::string, std::int64_t>& baseUses() const { return hasModes ? modes[0].uses : uses; }
};

struct PlanDocument {
    std::map<std::string, std::int64_t> capacities;
    bool hasCapacities = false;
    std::optional<std::int64_t> workers;
    std::optional<JsonValue> meta;
    std::vector<PlanTask> tasks; // in original input order
};

std::expected<std::int64_t, std::string> parseStrictInt64(const JsonValue& v, std::string_view ctx,
                                                          std::int64_t minVal)
{
    if (!v.isNumber())
        return std::unexpected(std::string(ctx) + " must be an integer");
    if (v.numRaw.empty() || v.numRaw.find_first_of(".eE") != std::string::npos)
        return std::unexpected(std::string(ctx) + " must be a strict integer without decimals or exponent, got '" +
                               v.numRaw + "'");
    std::int64_t val = 0;
    auto [end, ec] = std::from_chars(v.numRaw.data(), v.numRaw.data() + v.numRaw.size(), val);
    if (ec != std::errc() || end != v.numRaw.data() + v.numRaw.size())
        return std::unexpected(std::string(ctx) + " is outside 64-bit signed integer range: '" + v.numRaw + "'");
    if (val < minVal)
        return std::unexpected(std::string(ctx) + " must be >= " + std::to_string(minVal) + ", got " +
                               std::to_string(val));
    return val;
}

std::expected<void, std::string> validateObjectKeys(const JsonValue& obj, std::string_view ctx,
                                                    std::span<const std::string_view> allowed, bool allowAny = false)
{
    if (!obj.isObject())
        return std::unexpected(std::string(ctx) + " must be a JSON object");
    std::unordered_set<std::string_view> seen;
    seen.reserve(obj.objKeys.size());
    for (const std::string& k : obj.objKeys) {
        if (!seen.insert(k).second)
            return std::unexpected("duplicate key '" + k + "' in " + std::string(ctx));
        if (!allowAny) {
            bool ok = false;
            for (std::string_view a : allowed) {
                if (a == k) {
                    ok = true;
                    break;
                }
            }
            if (!ok)
                return std::unexpected("unknown key '" + k + "' in " + std::string(ctx));
        }
    }
    return {};
}

std::expected<void, std::string> parseLocksAndUses(const JsonValue& obj, std::string_view ctx,
                                                   const std::map<std::string, std::int64_t>& capacities,
                                                   std::int64_t duration, std::vector<std::string>& outLocks,
                                                   std::map<std::string, std::int64_t>& outUses, bool& hasLocks,
                                                   bool& hasUses)
{
    if (const JsonValue* locksVal = obj.get("locks")) {
        hasLocks = true;
        if (!locksVal->isArray())
            return std::unexpected(std::string(ctx) + ".locks must be an array of non-empty strings");
        std::unordered_set<std::string> seen;
        for (std::size_t i = 0; i < locksVal->arrVal.size(); ++i) {
            const JsonValue& elem = locksVal->arrVal[i];
            if (!elem.isString() || elem.strVal.empty())
                return std::unexpected(std::string(ctx) + ".locks[" + std::to_string(i) +
                                       "] must be a non-empty string");
            auto capIt = capacities.find(elem.strVal);
            if (capIt != capacities.end() && capIt->second != 1)
                return std::unexpected(std::string(ctx) + ".locks references '" + elem.strVal +
                                       "' which has capacity " + std::to_string(capIt->second) + " (must be 1)");
            if (seen.insert(elem.strVal).second)
                outLocks.push_back(elem.strVal);
        }
    }
    if (const JsonValue* usesVal = obj.get("uses")) {
        hasUses = true;
        auto okKeys = validateObjectKeys(*usesVal, std::string(ctx) + ".uses", {}, true);
        if (!okKeys)
            return std::unexpected(okKeys.error());
        for (std::size_t i = 0; i < usesVal->objKeys.size(); ++i) {
            const std::string& res = usesVal->objKeys[i];
            if (res.empty())
                return std::unexpected(std::string(ctx) + ".uses contains empty resource name");
            auto capIt = capacities.find(res);
            if (capIt == capacities.end())
                return std::unexpected(std::string(ctx) + ".uses references undeclared resource '" + res + "'");
            auto amt = parseStrictInt64(usesVal->objVals[i], std::string(ctx) + ".uses." + res, 1);
            if (!amt)
                return std::unexpected(amt.error());
            if (*amt > capIt->second)
                return std::unexpected(std::string(ctx) + ".uses." + res + " (" + std::to_string(*amt) +
                                       ") exceeds capacity (" + std::to_string(capIt->second) + ")");
            outUses.emplace(res, *amt);
        }
    }
    for (const std::string& lk : outLocks) {
        if (outUses.contains(lk))
            return std::unexpected(std::string(ctx) + " lists '" + lk + "' in both locks and uses");
    }
    if (duration == 0 && (!outLocks.empty() || !outUses.empty())) {
        return std::unexpected(std::string(ctx) +
                               " has duration 0 with non-empty locks or uses (milestones cannot hold resources)");
    }
    return {};
}

// Parses the task fields only `plan run` reads: run (argv array, no shell), inputs and outputs
// (path or glob arrays, declared together because content-hash skipping needs both), timeoutMs
// (1..4294967294, runProcess's range), depfile (a path) and cache (a boolean). inputs, outputs and
// timeoutMs need run; depfile and cache need inputs and outputs.
std::expected<void, std::string> parseRunFields(const JsonValue& tv, const std::string& ctx, PlanTask& task)
{
    if (const JsonValue* runVal = tv.get("run")) {
        if (!runVal->isArray() || runVal->arrVal.empty())
            return std::unexpected(ctx + ".run must be a non-empty array of strings (argv, run without a shell)");
        for (std::size_t j = 0; j < runVal->arrVal.size(); ++j) {
            if (!runVal->arrVal[j].isString())
                return std::unexpected(ctx + ".run[" + std::to_string(j) + "] must be a string");
            task.run.push_back(runVal->arrVal[j].strVal);
        }
        if (task.run[0].empty())
            return std::unexpected(ctx + ".run[0] (the program) must not be empty");
    }
    auto parsePaths = [&](const JsonValue& v, std::string_view key, std::vector<std::string>& out) -> std::string {
        if (!v.isArray())
            return ctx + "." + std::string(key) + " must be an array of non-empty path or glob strings";
        for (std::size_t j = 0; j < v.arrVal.size(); ++j) {
            if (!v.arrVal[j].isString() || v.arrVal[j].strVal.empty())
                return ctx + "." + std::string(key) + "[" + std::to_string(j) + "] must be a non-empty string";
            out.push_back(v.arrVal[j].strVal);
        }
        return {};
    };
    const JsonValue* inVal = tv.get("inputs");
    const JsonValue* outVal = tv.get("outputs");
    if ((inVal != nullptr) != (outVal != nullptr))
        return std::unexpected(ctx + " must declare both 'inputs' and 'outputs' (content-hash skipping needs both)");
    if (inVal) {
        task.hasIo = true;
        if (std::string e = parsePaths(*inVal, "inputs", task.inputs); !e.empty())
            return std::unexpected(e);
        if (std::string e = parsePaths(*outVal, "outputs", task.outputs); !e.empty())
            return std::unexpected(e);
    }
    if (const JsonValue* tVal = tv.get("timeoutMs")) {
        auto t = parseStrictInt64(*tVal, ctx + ".timeoutMs", 1);
        if (!t)
            return std::unexpected(t.error());
        if (*t > 4294967294)
            return std::unexpected(ctx + ".timeoutMs must be <= 4294967294");
        task.timeoutMs = *t;
    }
    if (const JsonValue* dVal = tv.get("depfile")) {
        if (!dVal->isString() || dVal->strVal.empty())
            return std::unexpected(ctx + ".depfile must be a non-empty path string");
        task.depfile = dVal->strVal;
    }
    const JsonValue* cVal = tv.get("cache");
    if (cVal) {
        if (!cVal->isBool())
            return std::unexpected(ctx + ".cache must be true or false");
        task.cache = cVal->boolVal;
    }
    if (task.run.empty() && (task.hasIo || task.timeoutMs))
        return std::unexpected(ctx + " declares inputs, outputs or timeoutMs without 'run'");
    if (!task.hasIo && (!task.depfile.empty() || cVal))
        return std::unexpected(ctx + " declares depfile or cache without 'inputs' and 'outputs'");
    return {};
}

std::expected<PlanDocument, std::string> parsePlanDocument(const JsonValue& root)
{
    static constexpr std::string_view kTopKeys[] = { "capacities", "workers", "tasks", "meta" };
    static constexpr std::string_view kTaskKeys[] = { "id", "after", "duration", "cost", "minDuration",
                                                      "crashCostPerUnit", "modes", "locks", "uses", "group",
                                                      "meta", "run", "inputs", "outputs", "timeoutMs",
                                                      "depfile", "cache" };
    static constexpr std::string_view kModeKeys[] = { "name", "duration", "cost", "locks", "uses" };

    auto topOk = validateObjectKeys(root, "plan", kTopKeys);
    if (!topOk)
        return std::unexpected(topOk.error());

    PlanDocument doc;

    if (const JsonValue* metaVal = root.get("meta")) {
        if (!metaVal->isObject())
            return std::unexpected("plan.meta must be a JSON object");
        doc.meta = *metaVal;
    }

    if (const JsonValue* capVal = root.get("capacities")) {
        doc.hasCapacities = true;
        auto capOk = validateObjectKeys(*capVal, "plan.capacities", {}, true);
        if (!capOk)
            return std::unexpected(capOk.error());
        for (std::size_t i = 0; i < capVal->objKeys.size(); ++i) {
            const std::string& name = capVal->objKeys[i];
            if (name.empty())
                return std::unexpected("plan.capacities contains empty resource name");
            auto v = parseStrictInt64(capVal->objVals[i], "plan.capacities." + name, 1);
            if (!v)
                return std::unexpected(v.error());
            doc.capacities.emplace(name, *v);
        }
    }

    if (const JsonValue* wVal = root.get("workers")) {
        auto w = parseStrictInt64(*wVal, "plan.workers", 1);
        if (!w)
            return std::unexpected(w.error());
        doc.workers = *w;
    }

    const JsonValue* tasksVal = root.get("tasks");
    if (!tasksVal || !tasksVal->isArray())
        return std::unexpected("plan.tasks is required and must be an array");

    doc.tasks.reserve(tasksVal->arrVal.size());
    for (std::size_t i = 0; i < tasksVal->arrVal.size(); ++i) {
        const JsonValue& tv = tasksVal->arrVal[i];
        std::string ctx = "tasks[" + std::to_string(i) + "]";
        auto tOk = validateObjectKeys(tv, ctx, kTaskKeys);
        if (!tOk)
            return std::unexpected(tOk.error());

        PlanTask task;
        const JsonValue* idVal = tv.get("id");
        if (!idVal || !idVal->isString() || idVal->strVal.empty())
            return std::unexpected(ctx + ".id is required and must be a non-empty string");
        task.id = idVal->strVal;
        ctx = "task '" + task.id + "'";

        if (const JsonValue* afterVal = tv.get("after")) {
            task.hasAfter = true;
            if (!afterVal->isArray())
                return std::unexpected(ctx + ".after must be an array of non-empty strings");
            std::unordered_set<std::string> seenAfter;
            for (std::size_t j = 0; j < afterVal->arrVal.size(); ++j) {
                const JsonValue& av = afterVal->arrVal[j];
                if (!av.isString() || av.strVal.empty())
                    return std::unexpected(ctx + ".after[" + std::to_string(j) + "] must be a non-empty string");
                if (seenAfter.insert(av.strVal).second)
                    task.after.push_back(av.strVal);
                else
                    task.duplicateAfter.push_back(av.strVal);
            }
        }

        if (const JsonValue* groupVal = tv.get("group")) {
            if (!groupVal->isString())
                return std::unexpected(ctx + ".group must be a string");
            task.hasGroup = true;
            task.group = groupVal->strVal;
        }

        if (const JsonValue* metaVal = tv.get("meta")) {
            if (!metaVal->isObject())
                return std::unexpected(ctx + ".meta must be a JSON object");
            task.meta = *metaVal;
        }

        if (auto runOk = parseRunFields(tv, ctx, task); !runOk)
            return std::unexpected(runOk.error());

        const JsonValue* modesVal = tv.get("modes");
        if (modesVal) {
            task.hasModes = true;
            if (tv.get("duration") || tv.get("cost") || tv.get("locks") || tv.get("uses") ||
                tv.get("minDuration") || tv.get("crashCostPerUnit")) {
                return std::unexpected(
                    ctx + " cannot combine 'modes' with task-level duration, cost, locks, uses, minDuration, or crashCostPerUnit");
            }
            if (!modesVal->isArray() || modesVal->arrVal.empty())
                return std::unexpected(ctx + ".modes must be a non-empty array");
            std::unordered_set<std::string> seenModeNames;
            task.modes.reserve(modesVal->arrVal.size());
            for (std::size_t m = 0; m < modesVal->arrVal.size(); ++m) {
                const JsonValue& mv = modesVal->arrVal[m];
                std::string mctx = ctx + ".modes[" + std::to_string(m) + "]";
                auto mOk = validateObjectKeys(mv, mctx, kModeKeys);
                if (!mOk)
                    return std::unexpected(mOk.error());
                PlanMode mode;
                const JsonValue* nameVal = mv.get("name");
                if (!nameVal || !nameVal->isString() || nameVal->strVal.empty())
                    return std::unexpected(mctx + ".name is required and must be a non-empty string");
                if (!seenModeNames.insert(nameVal->strVal).second)
                    return std::unexpected(ctx + " has duplicate mode name '" + nameVal->strVal + "'");
                mode.name = nameVal->strVal;
                mctx = ctx + ".mode '" + mode.name + "'";

                const JsonValue* dVal = mv.get("duration");
                if (!dVal)
                    return std::unexpected(mctx + ".duration is required");
                auto d = parseStrictInt64(*dVal, mctx + ".duration", 0);
                if (!d)
                    return std::unexpected(d.error());
                mode.duration = *d;

                const JsonValue* cVal = mv.get("cost");
                if (!cVal)
                    return std::unexpected(mctx + ".cost is required");
                auto c = parseStrictInt64(*cVal, mctx + ".cost", 0);
                if (!c)
                    return std::unexpected(c.error());
                mode.cost = *c;

                bool dummyL = false, dummyU = false;
                auto resOk = parseLocksAndUses(mv, mctx, doc.capacities, mode.duration, mode.locks, mode.uses, dummyL,
                                               dummyU);
                if (!resOk)
                    return std::unexpected(resOk.error());
                task.modes.push_back(std::move(mode));
            }
        } else {
            if (const JsonValue* dVal = tv.get("duration")) {
                task.hasDuration = true;
                auto d = parseStrictInt64(*dVal, ctx + ".duration", 0);
                if (!d)
                    return std::unexpected(d.error());
                task.duration = *d;
            }
            if (const JsonValue* cVal = tv.get("cost")) {
                task.hasCost = true;
                auto c = parseStrictInt64(*cVal, ctx + ".cost", 0);
                if (!c)
                    return std::unexpected(c.error());
                task.cost = *c;
            }
            const JsonValue* minDurVal = tv.get("minDuration");
            const JsonValue* crashCostVal = tv.get("crashCostPerUnit");
            if ((minDurVal != nullptr) != (crashCostVal != nullptr)) {
                return std::unexpected(ctx + " must specify both 'minDuration' and 'crashCostPerUnit' together");
            }
            if (minDurVal && crashCostVal) {
                auto md = parseStrictInt64(*minDurVal, ctx + ".minDuration", 0);
                if (!md)
                    return std::unexpected(md.error());
                if (*md > task.duration) {
                    return std::unexpected(ctx + ".minDuration (" + std::to_string(*md) +
                                           ") cannot exceed duration (" + std::to_string(task.duration) + ")");
                }
                auto cc = parseStrictInt64(*crashCostVal, ctx + ".crashCostPerUnit", 0);
                if (!cc)
                    return std::unexpected(cc.error());
                task.hasMinDuration = true;
                task.hasCrashCostPerUnit = true;
                task.minDuration = *md;
                task.crashCostPerUnit = *cc;
            } else {
                task.minDuration = task.duration;
            }
            auto resOk = parseLocksAndUses(tv, ctx, doc.capacities, task.duration, task.locks, task.uses, task.hasLocks,
                                           task.hasUses);
            if (!resOk)
                return std::unexpected(resOk.error());
            if (task.hasMinDuration && task.minDuration == 0 && (!task.locks.empty() || !task.uses.empty())) {
                return std::unexpected(
                    ctx + " has minDuration 0 with non-empty locks or uses (milestones cannot hold resources)");
            }
        }

        doc.tasks.push_back(std::move(task));
    }

    return doc;
}

// --- Graph validation, SCCs, canonical topological order, transitive reduction ---

struct UnknownDep {
    std::string task;
    std::string missing;
};

struct DuplicateAfterEntry {
    std::string task;
    std::string after;
};

struct CyclicScc {
    std::vector<std::string> nodes;
    std::vector<std::string> cycle;
    bool shortestInScc = true;
};

struct EdgePair {
    std::string from;
    std::string to;
};

struct PlanGraph {
    std::size_t n = 0;
    std::size_t edgeCount = 0;
    // Canonical vertex order: sorted lexicographically by task id.
    std::vector<std::size_t> origIndex; // canonIdx -> index in PlanDocument::tasks
    std::vector<std::size_t> canonOfOrig;
    std::unordered_map<std::string, std::size_t> idToCanon;
    std::vector<const PlanTask*> taskPtr; // canonIdx -> PlanTask*
    std::vector<std::vector<std::size_t>> succs; // sorted ascending (lexicographic by id)
    std::vector<std::vector<std::size_t>> preds; // sorted ascending (lexicographic by id)
    std::vector<bool> hasSelfLoop;

    // Validation diagnostics
    std::vector<std::string> duplicateIds;
    std::vector<UnknownDep> unknownDeps;
    std::vector<DuplicateAfterEntry> duplicateAfter;
    std::vector<CyclicScc> cyclicSccs;

    bool isValidDag() const { return duplicateIds.empty() && unknownDeps.empty() && cyclicSccs.empty(); }

    // Valid only when isValidDag() == true:
    std::vector<std::size_t> topoOrder; // canonical Kahn order (min-heap by id)
    std::vector<std::size_t> topoPos;
};

std::vector<std::size_t> canonicalizeCycle(const std::vector<std::size_t>& cyc)
{
    if (cyc.empty())
        return {};
    std::size_t best = 0;
    for (std::size_t i = 1; i < cyc.size(); ++i) {
        if (cyc[i] < cyc[best])
            best = i;
    }
    std::vector<std::size_t> rot;
    rot.reserve(cyc.size() + 1);
    for (std::size_t i = 0; i < cyc.size(); ++i)
        rot.push_back(cyc[(best + i) % cyc.size()]);
    rot.push_back(rot[0]);
    return rot;
}

std::vector<std::size_t> bfsShortestCycleFrom(std::size_t start, const std::vector<std::vector<std::size_t>>& succs,
                                              const std::vector<bool>& inScc)
{
    const std::size_t n = succs.size();
    constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> parent(n, kNone);
    std::vector<bool> vis(n, false);
    std::queue<std::size_t> q;
    for (std::size_t nxt : succs[start]) {
        if (!inScc[nxt])
            continue;
        if (nxt == start)
            return { start, start };
        if (!vis[nxt]) {
            vis[nxt] = true;
            parent[nxt] = start;
            q.push(nxt);
        }
    }
    while (!q.empty()) {
        std::size_t u = q.front();
        q.pop();
        for (std::size_t v : succs[u]) {
            if (!inScc[v])
                continue;
            if (v == start) {
                std::vector<std::size_t> rev;
                for (std::size_t cur = u; cur != start; cur = parent[cur])
                    rev.push_back(cur);
                rev.push_back(start);
                std::reverse(rev.begin(), rev.end());
                return canonicalizeCycle(rev);
            }
            if (!vis[v]) {
                vis[v] = true;
                parent[v] = u;
                q.push(v);
            }
        }
    }
    return {};
}

PlanGraph buildGraph(const PlanDocument& doc)
{
    PlanGraph g;

    // Collect duplicate after entries across all tasks (sorted deterministically)
    for (const PlanTask& t : doc.tasks) {
        std::set<std::string> dupSet(t.duplicateAfter.begin(), t.duplicateAfter.end());
        for (const std::string& a : dupSet)
            g.duplicateAfter.push_back({ t.id, a });
    }
    std::sort(g.duplicateAfter.begin(), g.duplicateAfter.end(), [](const DuplicateAfterEntry& a, const DuplicateAfterEntry& b) {
        return std::tie(a.task, a.after) < std::tie(b.task, b.after);
    });

    // Check duplicate task IDs
    std::set<std::string> seenIds;
    std::set<std::string> dupIds;
    for (const PlanTask& t : doc.tasks) {
        if (!seenIds.insert(t.id).second)
            dupIds.insert(t.id);
    }
    g.duplicateIds.assign(dupIds.begin(), dupIds.end());

    // Check unknown dependencies against all declared IDs
    std::set<std::pair<std::string, std::string>> unkSet;
    for (const PlanTask& t : doc.tasks) {
        for (const std::string& a : t.after) {
            if (!seenIds.contains(a))
                unkSet.emplace(t.id, a);
        }
    }
    for (const auto& [taskId, missingId] : unkSet)
        g.unknownDeps.push_back({ taskId, missingId });

    if (!g.duplicateIds.empty() || !g.unknownDeps.empty()) {
        g.n = doc.tasks.size();
        return g;
    }

    // Build canonical order sorted by id
    g.n = doc.tasks.size();
    g.origIndex.resize(g.n);
    std::iota(g.origIndex.begin(), g.origIndex.end(), 0);
    std::sort(g.origIndex.begin(), g.origIndex.end(),
              [&](std::size_t a, std::size_t b) { return doc.tasks[a].id < doc.tasks[b].id; });

    g.canonOfOrig.resize(g.n);
    g.taskPtr.resize(g.n);
    g.idToCanon.reserve(g.n);
    for (std::size_t c = 0; c < g.n; ++c) {
        g.canonOfOrig[g.origIndex[c]] = c;
        g.taskPtr[c] = &doc.tasks[g.origIndex[c]];
        g.idToCanon.emplace(g.taskPtr[c]->id, c);
    }

    g.succs.resize(g.n);
    g.preds.resize(g.n);
    g.hasSelfLoop.assign(g.n, false);
    for (std::size_t v = 0; v < g.n; ++v) {
        for (const std::string& predId : g.taskPtr[v]->after) {
            std::size_t u = g.idToCanon.at(predId);
            if (u == v)
                g.hasSelfLoop[v] = true;
            g.preds[v].push_back(u);
            g.succs[u].push_back(v);
            ++g.edgeCount;
        }
    }
    for (std::size_t u = 0; u < g.n; ++u) {
        std::sort(g.succs[u].begin(), g.succs[u].end());
        std::sort(g.preds[u].begin(), g.preds[u].end());
    }

    // Cyclic components only: more than one node, or a self-loop.
    std::vector<std::vector<std::size_t>> rawSccs;
    for (auto& comp : stronglyConnectedComponents(g.succs)) {
        if (comp.size() > 1 || g.hasSelfLoop[comp[0]])
            rawSccs.push_back(std::move(comp));
    }

    std::sort(rawSccs.begin(), rawSccs.end());
    std::vector<bool> inScc(g.n, false);
    for (const auto& comp : rawSccs) {
        CyclicScc cs;
        cs.nodes.reserve(comp.size());
        for (std::size_t v : comp) {
            cs.nodes.push_back(g.taskPtr[v]->id);
            inScc[v] = true;
        }
        std::vector<std::size_t> bestCycle;
        if (comp.size() == 1) {
            bestCycle = { comp[0], comp[0] };
            cs.shortestInScc = true;
        } else if (comp.size() <= 256) {
            cs.shortestInScc = true;
            for (std::size_t s : comp) {
                auto cyc = bfsShortestCycleFrom(s, g.succs, inScc);
                if (!cyc.empty() &&
                    (bestCycle.empty() || cyc.size() < bestCycle.size() ||
                     (cyc.size() == bestCycle.size() && cyc < bestCycle))) {
                    bestCycle = std::move(cyc);
                }
            }
        } else {
            cs.shortestInScc = false;
            bestCycle = bfsShortestCycleFrom(comp[0], g.succs, inScc);
        }
        for (std::size_t v : bestCycle)
            cs.cycle.push_back(g.taskPtr[v]->id);
        for (std::size_t v : comp)
            inScc[v] = false;
        g.cyclicSccs.push_back(std::move(cs));
    }

    if (!g.cyclicSccs.empty())
        return g;

    // Canonical Kahn topological order: ready tasks by canonical index (lexicographic id).
    std::vector<std::size_t> canonicalRank(g.n);
    std::iota(canonicalRank.begin(), canonicalRank.end(), std::size_t{ 0 });
    g.topoOrder = topologicalOrder(g.succs, canonicalRank);
    g.topoPos.assign(g.n, 0);
    for (std::size_t i = 0; i < g.n; ++i)
        g.topoPos[g.topoOrder[i]] = i;
    return g;
}

// Exact transitive reduction using bitset reachability in reverse topological order. Returns
// redundant edges (u -> v) as pairs of canonical indices, sorted by (u, v).
std::vector<std::pair<std::size_t, std::size_t>> computeRedundantEdges(const PlanGraph& g)
{
    const std::size_t n = g.n;
    const std::size_t words = (n + 63) / 64;
    std::vector<std::uint64_t> reach(n * words, 0);
    std::vector<std::pair<std::size_t, std::size_t>> redundant;

    for (std::size_t idx = n; idx-- > 0;) {
        std::size_t u = g.topoOrder[idx];
        std::vector<std::size_t> orderedSuccs = g.succs[u];
        std::sort(orderedSuccs.begin(), orderedSuccs.end(),
                  [&](std::size_t a, std::size_t b) { return g.topoPos[a] < g.topoPos[b]; });
        std::uint64_t* ru = reach.data() + u * words;
        for (std::size_t v : orderedSuccs) {
            if ((ru[v >> 6] >> (v & 63)) & 1ULL) {
                redundant.emplace_back(u, v);
            } else {
                ru[v >> 6] |= (1ULL << (v & 63));
                const std::uint64_t* rv = reach.data() + v * words;
                for (std::size_t w = 0; w < words; ++w)
                    ru[w] |= rv[w];
            }
        }
    }
    std::sort(redundant.begin(), redundant.end());
    return redundant;
}

// --- Predecessor closure (--reach) ---

std::expected<PlanDocument, std::string> applyReachFilter(const PlanDocument& doc, const PlanGraph& g,
                                                          std::span<const std::string> reachIds)
{
    if (reachIds.empty())
        return doc;
    std::vector<bool> keep(g.n, false);
    std::queue<std::size_t> q;
    for (const std::string& id : reachIds) {
        auto it = g.idToCanon.find(id);
        if (it == g.idToCanon.end())
            return std::unexpected("unknown task id for --reach: '" + id + "'");
        if (!keep[it->second]) {
            keep[it->second] = true;
            q.push(it->second);
        }
    }
    while (!q.empty()) {
        std::size_t v = q.front();
        q.pop();
        for (std::size_t p : g.preds[v]) {
            if (!keep[p]) {
                keep[p] = true;
                q.push(p);
            }
        }
    }
    PlanDocument sub;
    sub.capacities = doc.capacities;
    sub.hasCapacities = doc.hasCapacities;
    sub.workers = doc.workers;
    sub.meta = doc.meta;
    for (std::size_t i = 0; i < doc.tasks.size(); ++i) {
        std::size_t c = g.canonOfOrig[i];
        if (keep[c])
            sub.tasks.push_back(doc.tasks[i]);
    }
    return sub;
}

// --- Plan JSON emitter (for --reduce and --emit-plan) ---

JsonValue makeIntJson(std::int64_t v)
{
    JsonValue j;
    j.kind = JsonValue::Kind::number;
    j.intVal = v;
    j.numVal = static_cast<double>(v);
    char buf[32];
    auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc())
        j.numRaw.assign(buf, end);
    return j;
}

JsonValue makeStringJson(std::string s)
{
    JsonValue j;
    j.kind = JsonValue::Kind::string;
    j.strVal = std::move(s);
    return j;
}

JsonValue makeStringArrayJson(const std::vector<std::string>& items)
{
    JsonValue arr;
    arr.kind = JsonValue::Kind::array;
    for (const std::string& item : items)
        arr.arrVal.push_back(makeStringJson(item));
    return arr;
}

JsonValue makeUsesJson(const std::map<std::string, std::int64_t>& uses)
{
    JsonValue obj;
    obj.kind = JsonValue::Kind::object;
    for (const auto& [k, v] : uses)
        obj.setKey(k, makeIntJson(v));
    return obj;
}

struct ConcreteTaskOverride {
    std::optional<std::size_t> modeIdx;
    std::optional<std::pair<std::int64_t, std::int64_t>> durCost; // concrete (duration, cost)
};

JsonValue buildPlanJson(const PlanDocument& doc,
                        const std::function<std::vector<std::string>(const PlanTask&)>& afterFn,
                        const std::function<std::optional<ConcreteTaskOverride>(const PlanTask&)>& chosenFn)
{
    JsonValue root;
    root.kind = JsonValue::Kind::object;
    if (doc.hasCapacities && !doc.capacities.empty()) {
        JsonValue caps;
        caps.kind = JsonValue::Kind::object;
        for (const auto& [k, v] : doc.capacities)
            caps.setKey(k, makeIntJson(v));
        root.setKey("capacities", std::move(caps));
    }
    if (doc.workers)
        root.setKey("workers", makeIntJson(*doc.workers));
    if (doc.meta)
        root.setKey("meta", *doc.meta);

    JsonValue tasksArr;
    tasksArr.kind = JsonValue::Kind::array;
    for (const PlanTask& t : doc.tasks) {
        JsonValue tj;
        tj.kind = JsonValue::Kind::object;
        tj.setKey("id", makeStringJson(t.id));

        std::vector<std::string> afterList = afterFn(t);
        if (!afterList.empty()) {
            JsonValue a;
            a.kind = JsonValue::Kind::array;
            for (const std::string& dep : afterList)
                a.arrVal.push_back(makeStringJson(dep));
            tj.setKey("after", std::move(a));
        }

        auto chosen = chosenFn(t);
        if (chosen.has_value()) {
            // Concrete mode/crash emitted (--emit-plan): strip modes and minDuration/crashCostPerUnit.
            std::int64_t d = t.duration;
            std::int64_t c = t.cost;
            const std::vector<std::string>* lks = &t.locks;
            const std::map<std::string, std::int64_t>* us = &t.uses;
            if (chosen->modeIdx && t.hasModes) {
                const PlanMode& m = t.modes[*chosen->modeIdx];
                d = m.duration;
                c = m.cost;
                lks = &m.locks;
                us = &m.uses;
            } else if (chosen->durCost) {
                d = chosen->durCost->first;
                c = chosen->durCost->second;
            }
            tj.setKey("duration", makeIntJson(d));
            if (c != 0 || t.hasCost || t.hasModes || t.isCrashable())
                tj.setKey("cost", makeIntJson(c));
            if (!lks->empty())
                tj.setKey("locks", makeStringArrayJson(*lks));
            if (!us->empty())
                tj.setKey("uses", makeUsesJson(*us));
        } else if (t.hasModes) {
            JsonValue modesArr;
            modesArr.kind = JsonValue::Kind::array;
            for (const PlanMode& m : t.modes) {
                JsonValue mj;
                mj.kind = JsonValue::Kind::object;
                mj.setKey("name", makeStringJson(m.name));
                mj.setKey("duration", makeIntJson(m.duration));
                mj.setKey("cost", makeIntJson(m.cost));
                if (!m.locks.empty())
                    mj.setKey("locks", makeStringArrayJson(m.locks));
                if (!m.uses.empty())
                    mj.setKey("uses", makeUsesJson(m.uses));
                modesArr.arrVal.push_back(std::move(mj));
            }
            tj.setKey("modes", std::move(modesArr));
        } else {
            if (t.hasDuration || t.duration != 1)
                tj.setKey("duration", makeIntJson(t.duration));
            if (t.hasCost || t.cost != 0)
                tj.setKey("cost", makeIntJson(t.cost));
            if (t.hasMinDuration)
                tj.setKey("minDuration", makeIntJson(t.minDuration));
            if (t.hasCrashCostPerUnit)
                tj.setKey("crashCostPerUnit", makeIntJson(t.crashCostPerUnit));
            if (!t.locks.empty())
                tj.setKey("locks", makeStringArrayJson(t.locks));
            if (!t.uses.empty())
                tj.setKey("uses", makeUsesJson(t.uses));
        }

        if (t.hasGroup)
            tj.setKey("group", makeStringJson(t.group));
        if (t.meta)
            tj.setKey("meta", *t.meta);
        if (!t.run.empty())
            tj.setKey("run", makeStringArrayJson(t.run));
        if (t.hasIo) {
            tj.setKey("inputs", makeStringArrayJson(t.inputs));
            tj.setKey("outputs", makeStringArrayJson(t.outputs));
        }
        if (t.timeoutMs)
            tj.setKey("timeoutMs", makeIntJson(*t.timeoutMs));
        if (!t.depfile.empty())
            tj.setKey("depfile", makeStringJson(t.depfile));
        if (!t.cache) {
            JsonValue no;
            no.kind = JsonValue::Kind::boolean;
            tj.setKey("cache", std::move(no));
        }
        tasksArr.arrVal.push_back(std::move(tj));
    }
    root.setKey("tasks", std::move(tasksArr));
    return root;
}

// --- Shared loader for valid DAG subcommands ---

struct LoadedPlan {
    PlanDocument doc;
    PlanGraph graph;
};

std::expected<LoadedPlan, std::pair<int, std::string>> loadValidatedPlan(std::optional<std::string_view> fileArg,
                                                                         const JsonIo& io, bool requireValidDag,
                                                                         std::span<const std::string> reachIds = {})
{
    auto input = loadInput(fileArg, io);
    if (!input)
        return std::unexpected(input.error());
    auto parsed = parseJsonDetailed(input->bytes());
    if (!parsed) {
        return std::unexpected(std::make_pair(2, input->sourceName + ":" + std::to_string(parsed.error().line) + ":" +
                                                     std::to_string(parsed.error().column) + ": " +
                                                     parsed.error().message + "\n"));
    }
    auto doc = parsePlanDocument(*parsed);
    if (!doc)
        return std::unexpected(std::make_pair(2, "forge plan: schema error: " + doc.error() + "\n"));

    PlanGraph g = buildGraph(*doc);
    if (requireValidDag) {
        if (!g.duplicateIds.empty()) {
            return std::unexpected(
                std::make_pair(1, "forge plan: duplicate task id '" + g.duplicateIds[0] + "'\n"));
        }
        if (!g.unknownDeps.empty()) {
            return std::unexpected(std::make_pair(1, "forge plan: task '" + g.unknownDeps[0].task +
                                                         "' depends on unknown task '" + g.unknownDeps[0].missing +
                                                         "'\n"));
        }
        if (!g.cyclicSccs.empty()) {
            std::string cycStr;
            for (std::size_t i = 0; i < g.cyclicSccs[0].cycle.size(); ++i) {
                if (i)
                    cycStr += " -> ";
                cycStr += g.cyclicSccs[0].cycle[i];
            }
            return std::unexpected(std::make_pair(1, "forge plan: graph contains a cycle: " + cycStr + "\n"));
        }
        if (!reachIds.empty()) {
            auto subDoc = applyReachFilter(*doc, g, reachIds);
            if (!subDoc)
                return std::unexpected(std::make_pair(2, "forge plan: " + subDoc.error() + "\n"));
            doc = std::move(*subDoc);
            g = buildGraph(*doc);
        }
    }

    LoadedPlan out;
    out.doc = std::move(*doc);
    out.graph = std::move(g);
    return out;
}

// Helper for splitting `--flag=value` or consuming next argument element.
bool matchFlagValue(std::span<const std::string_view> args, std::size_t& i, std::string_view flagName,
                    std::string_view& outVal, std::string& errOut)
{
    std::string_view a = args[i];
    if (a == flagName) {
        if (i + 1 >= args.size()) {
            errOut = "missing value for " + std::string(flagName);
            return true;
        }
        outVal = args[++i];
        return true;
    }
    if (a.size() > flagName.size() + 1 && a.starts_with(flagName) && a[flagName.size()] == '=') {
        outVal = a.substr(flagName.size() + 1);
        return true;
    }
    return false;
}

// Matches an integer CLI option and parses it with parseCliInt64. Returns true if the flag matched
// (writing errOut on missing or invalid value).
bool matchIntFlag(std::span<const std::string_view> args, std::size_t& i, std::string_view flagName,
                  std::int64_t minVal, std::int64_t& outNum, std::string& errOut)
{
    std::string_view val;
    if (!matchFlagValue(args, i, flagName, val, errOut))
        return false;
    if (!errOut.empty())
        return true;
    auto parsed = parseCliInt64(val, flagName, minVal);
    if (!parsed) {
        errOut = parsed.error();
        return true;
    }
    outNum = *parsed;
    return true;
}

// Writes groupFilter / externalIncoming / externalOutgoing JSON fields shared by critical and schedule.
void writeGroupExternalEdges(JsonWriter& jw, const PlanGraph& g, std::string_view groupFilter,
                             const std::vector<std::pair<std::size_t, std::size_t>>& extIn,
                             const std::vector<std::pair<std::size_t, std::size_t>>& extOut)
{
    jw.key("groupFilter").string(groupFilter);
    jw.key("externalIncoming").beginArray();
    for (auto [u, v] : extIn) {
        jw.beginObject().key("from").string(g.taskPtr[u]->id).key("to").string(g.taskPtr[v]->id);
        if (!g.taskPtr[u]->group.empty())
            jw.key("fromGroup").string(g.taskPtr[u]->group);
        jw.endObject();
    }
    jw.endArray();
    jw.key("externalOutgoing").beginArray();
    for (auto [u, v] : extOut) {
        jw.beginObject().key("from").string(g.taskPtr[u]->id).key("to").string(g.taskPtr[v]->id);
        if (!g.taskPtr[v]->group.empty())
            jw.key("toGroup").string(g.taskPtr[v]->group);
        jw.endObject();
    }
    jw.endArray();
}

// Mermaid safe node identifier helper: m0, m1, ... with escaped label.
std::string mermaidLabel(std::string_view id)
{
    std::string out;
    out.reserve(id.size() + 2);
    for (char c : id) {
        if (c == '"' || c == '\\')
            out += '\'';
        else if (c == '\n' || c == '\r')
            out += ' ';
        else
            out.push_back(c);
    }
    return out;
}

// The tasks not done in canonical Kahn order (ready tasks by ascending id), each one's wave
// (longest chain of not-done predecessors), and the waves' members in id order. Shared by waves and
// run.
struct WaveLayout {
    std::vector<std::size_t> topo;
    std::vector<std::size_t> waveOf;
    std::vector<std::vector<std::size_t>> waves;
};

WaveLayout computeWaves(const PlanGraph& g, const std::vector<bool>& isDone)
{
    std::vector<std::size_t> indeg(g.n, 0);
    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<std::size_t>> pq;
    for (std::size_t v = 0; v < g.n; ++v) {
        if (isDone[v])
            continue;
        for (std::size_t p : g.preds[v]) {
            if (!isDone[p])
                ++indeg[v];
        }
        if (indeg[v] == 0)
            pq.push(v);
    }

    WaveLayout layout;
    layout.waveOf.assign(g.n, 0);
    std::size_t maxWave = 0;
    while (!pq.empty()) {
        std::size_t u = pq.top();
        pq.pop();
        layout.topo.push_back(u);
        maxWave = std::max(maxWave, layout.waveOf[u]);
        for (std::size_t v : g.succs[u]) {
            if (isDone[v])
                continue;
            layout.waveOf[v] = std::max(layout.waveOf[v], layout.waveOf[u] + 1);
            if (--indeg[v] == 0)
                pq.push(v);
        }
    }

    if (!layout.topo.empty()) {
        layout.waves.resize(maxWave + 1);
        for (std::size_t v = 0; v < g.n; ++v) {
            if (!isDone[v])
                layout.waves[layout.waveOf[v]].push_back(v);
        }
    }
    return layout;
}

// --- 5.1 check ---

int cmdCheck(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    bool flagRedundant = false;
    bool flagReduce = false;
    bool flagText = false;
    std::optional<std::string_view> fileArg;
    bool endOfFlags = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out,
                    "usage: forge plan check [--redundant] [--reduce] [--text] [file|-]\n"
                    "Validate a plan DAG, detect cycles/SCCs and redundant transitive edges.\n"
                    "  --redundant   Force redundant-edge detection even when V > 4096\n"
                    "  --reduce      Emit reduced plan JSON on stdout\n"
                    "                (drops redundant/duplicate edges)\n"
                    "  --text        Human-readable summary\n");
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            if (a == "--redundant") {
                flagRedundant = true;
            } else if (a == "--reduce") {
                flagReduce = true;
            } else if (a == "--text") {
                flagText = true;
            } else {
                say(err, "forge plan check: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        if (fileArg) {
            say(err, "forge plan check: unexpected extra argument '" + std::string(a) + "'\n");
            return 2;
        }
        fileArg = a;
    }

    if (flagReduce && flagText) {
        say(err, "forge plan check: --reduce cannot be combined with --text\n");
        return 2;
    }

    auto loaded = loadValidatedPlan(fileArg, io, false);
    if (!loaded) {
        say(err, loaded.error().second);
        return loaded.error().first;
    }
    const PlanDocument& doc = loaded->doc;
    const PlanGraph& g = loaded->graph;
    bool valid = g.isValidDag();

    bool redundantChecked = false;
    std::vector<std::pair<std::size_t, std::size_t>> redundantIdx;
    if (valid && (g.n <= kAutoBitsetLimit || flagRedundant || flagReduce)) {
        redundantChecked = true;
        redundantIdx = computeRedundantEdges(g);
    }

    if (flagReduce) {
        if (!valid) {
            say(err, "forge plan check --reduce: cannot reduce invalid graph\n");
            return 1;
        }
        std::set<std::pair<std::size_t, std::size_t>> redSet(redundantIdx.begin(), redundantIdx.end());
        JsonValue reduced = buildPlanJson(
            doc,
            [&](const PlanTask& t) {
                std::size_t v = g.idToCanon.at(t.id);
                std::vector<std::string> kept;
                for (const std::string& dep : t.after) {
                    std::size_t u = g.idToCanon.at(dep);
                    if (!redSet.contains({ u, v }))
                        kept.push_back(dep);
                }
                return kept;
            },
            [](const PlanTask&) -> std::optional<ConcreteTaskOverride> { return std::nullopt; });
        say(out, formatJsonValue(reduced, 0) + "\n");
        return 0;
    }

    if (flagText) {
        std::string txt;
        txt += "valid: " + std::string(valid ? "true" : "false") + "\n";
        txt += "tasks: " + std::to_string(g.n) + ", edges: " + std::to_string(g.edgeCount) + "\n";
        if (!g.duplicateIds.empty()) {
            txt += "duplicate IDs:";
            for (const auto& id : g.duplicateIds)
                txt += " " + id;
            txt += "\n";
        }
        if (!g.unknownDeps.empty()) {
            txt += "unknown dependencies:\n";
            for (const auto& u : g.unknownDeps)
                txt += "  " + u.task + " -> missing " + u.missing + "\n";
        }
        if (!g.duplicateAfter.empty()) {
            txt += "duplicate after entries:\n";
            for (const auto& d : g.duplicateAfter)
                txt += "  " + d.task + " repeats " + d.after + "\n";
        }
        if (!g.cyclicSccs.empty()) {
            txt += "cycles (" + std::to_string(g.cyclicSccs.size()) + " SCCs):\n";
            for (const auto& cs : g.cyclicSccs) {
                txt += "  cycle: ";
                for (std::size_t i = 0; i < cs.cycle.size(); ++i) {
                    if (i)
                        txt += " -> ";
                    txt += cs.cycle[i];
                }
                txt += "\n";
            }
        }
        if (redundantChecked) {
            txt += "redundant edges: " + std::to_string(redundantIdx.size()) + "\n";
            for (auto [u, v] : redundantIdx)
                txt += "  " + g.taskPtr[u]->id + " -> " + g.taskPtr[v]->id + "\n";
        } else if (valid) {
            txt += "redundant edges: not checked (use --redundant for V > 4096)\n";
        }
        say(out, txt);
        return valid ? 0 : 1;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("valid").boolean(valid);
    jw.key("taskCount").integer(g.n);
    jw.key("edgeCount").integer(g.edgeCount);
    jw.key("duplicateIds").beginArray();
    for (const auto& id : g.duplicateIds)
        jw.string(id);
    jw.endArray();
    jw.key("unknownDependencies").beginArray();
    for (const auto& u : g.unknownDeps) {
        jw.beginObject().key("task").string(u.task).key("missing").string(u.missing).endObject();
    }
    jw.endArray();
    jw.key("duplicateAfter").beginArray();
    for (const auto& d : g.duplicateAfter) {
        jw.beginObject().key("task").string(d.task).key("after").string(d.after).endObject();
    }
    jw.endArray();
    jw.key("sccs").beginArray();
    for (const auto& cs : g.cyclicSccs) {
        jw.beginObject();
        jw.key("nodes").beginArray();
        for (const auto& id : cs.nodes)
            jw.string(id);
        jw.endArray();
        jw.key("cycle").beginArray();
        for (const auto& id : cs.cycle)
            jw.string(id);
        jw.endArray();
        jw.key("shortestInScc").boolean(cs.shortestInScc);
        jw.endObject();
    }
    jw.endArray();
    jw.key("redundantEdgesChecked").boolean(redundantChecked);
    jw.key("redundantEdges").beginArray();
    for (auto [u, v] : redundantIdx) {
        jw.beginObject().key("from").string(g.taskPtr[u]->id).key("to").string(g.taskPtr[v]->id).endObject();
    }
    jw.endArray();
    jw.endObject();
    say(out, jw.text() + "\n");
    return valid ? 0 : 1;
}

// --- 5.2 waves ---

int cmdWaves(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::vector<std::string> doneIds;
    std::vector<std::string> reachIds;
    std::optional<std::string> groupFilter;
    bool flagText = false;
    bool flagMermaid = false;
    std::optional<std::string_view> fileArg;
    bool endOfFlags = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out,
                    "usage: forge plan waves [--done <id>...] [--reach <id>...] [--group <name>]\n"
                    "                        [--text|--mermaid] [file|-]\n"
                    "Compute canonical topological order, parallel waves, and ready frontier.\n");
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            std::string_view val;
            std::string ferr;
            if (matchFlagValue(args, i, "--done", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan waves: " + ferr + "\n");
                    return 2;
                }
                doneIds.emplace_back(val);
            } else if (matchFlagValue(args, i, "--reach", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan waves: " + ferr + "\n");
                    return 2;
                }
                reachIds.emplace_back(val);
            } else if (matchFlagValue(args, i, "--group", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan waves: " + ferr + "\n");
                    return 2;
                }
                groupFilter = std::string(val);
            } else if (a == "--text") {
                flagText = true;
            } else if (a == "--mermaid") {
                flagMermaid = true;
            } else {
                say(err, "forge plan waves: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        if (fileArg) {
            say(err, "forge plan waves: unexpected extra argument '" + std::string(a) + "'\n");
            return 2;
        }
        fileArg = a;
    }

    if (flagText && flagMermaid) {
        say(err, "forge plan waves: --text and --mermaid are mutually exclusive\n");
        return 2;
    }

    auto loaded = loadValidatedPlan(fileArg, io, true, reachIds);
    if (!loaded) {
        say(err, loaded.error().second);
        return loaded.error().first;
    }
    const PlanGraph& g = loaded->graph;

    // Validate --done IDs and require predecessor closure.
    std::vector<bool> isDone(g.n, false);
    for (const std::string& id : doneIds) {
        auto it = g.idToCanon.find(id);
        if (it == g.idToCanon.end()) {
            say(err, "forge plan waves: unknown task id for --done: '" + id + "'\n");
            return 2;
        }
        isDone[it->second] = true;
    }
    for (std::size_t v = 0; v < g.n; ++v) {
        if (!isDone[v])
            continue;
        for (std::size_t p : g.preds[v]) {
            if (!isDone[p]) {
                say(err, "forge plan waves: task '" + g.taskPtr[v]->id +
                             "' marked --done has unfinished predecessor '" + g.taskPtr[p]->id + "'\n");
                return 2;
            }
        }
    }

    WaveLayout layout = computeWaves(g, isDone);
    const std::vector<std::size_t>& remTopo = layout.topo;
    const std::vector<std::size_t>& waveOf = layout.waveOf;
    const std::vector<std::vector<std::size_t>>& fullWaves = layout.waves;

    auto matchesGroup = [&](std::size_t v) { return !groupFilter || g.taskPtr[v]->group == *groupFilter; };

    std::vector<std::size_t> dispTopo;
    for (std::size_t v : remTopo) {
        if (matchesGroup(v))
            dispTopo.push_back(v);
    }
    std::vector<std::size_t> dispReady;
    if (!fullWaves.empty()) {
        for (std::size_t v : fullWaves[0]) {
            if (matchesGroup(v))
                dispReady.push_back(v);
        }
    }
    std::size_t maxWidth = 0;
    for (const auto& w : fullWaves) {
        std::size_t cnt = 0;
        for (std::size_t v : w)
            if (matchesGroup(v))
                ++cnt;
        maxWidth = std::max(maxWidth, cnt);
    }

    // External incoming/outgoing for --group report filter
    struct ExtEdge {
        std::size_t u;
        std::size_t v;
    };
    std::vector<ExtEdge> extIn, extOut;
    if (groupFilter) {
        for (std::size_t u = 0; u < g.n; ++u) {
            if (isDone[u])
                continue;
            for (std::size_t v : g.succs[u]) {
                if (isDone[v])
                    continue;
                bool uIn = matchesGroup(u);
                bool vIn = matchesGroup(v);
                if (!uIn && vIn)
                    extIn.push_back({ u, v });
                else if (uIn && !vIn)
                    extOut.push_back({ u, v });
            }
        }
    }

    if (flagMermaid) {
        std::string m = "graph LR\n";
        for (std::size_t wi = 0; wi < fullWaves.size(); ++wi) {
            std::vector<std::size_t> members;
            for (std::size_t v : fullWaves[wi])
                if (matchesGroup(v))
                    members.push_back(v);
            if (members.empty())
                continue;
            m += "  subgraph wave_" + std::to_string(wi) + " [\"Wave " + std::to_string(wi) + "\"]\n";
            for (std::size_t v : members)
                m += "    n" + std::to_string(v) + "[\"" + mermaidLabel(g.taskPtr[v]->id) + "\"]\n";
            m += "  end\n";
        }
        for (std::size_t u = 0; u < g.n; ++u) {
            if (isDone[u] || !matchesGroup(u))
                continue;
            for (std::size_t v : g.succs[u]) {
                if (isDone[v] || !matchesGroup(v))
                    continue;
                m += "  n" + std::to_string(u) + " --> n" + std::to_string(v) + "\n";
            }
        }
        say(out, m);
        return 0;
    }

    if (flagText) {
        std::string txt;
        txt += "tasks: " + std::to_string(dispTopo.size()) + ", waves: " + std::to_string(fullWaves.size()) +
               ", maxWidth: " + std::to_string(maxWidth) + "\n";
        for (std::size_t wi = 0; wi < fullWaves.size(); ++wi) {
            std::vector<std::size_t> members;
            for (std::size_t v : fullWaves[wi])
                if (matchesGroup(v))
                    members.push_back(v);
            if (groupFilter && members.empty())
                continue;
            txt += "Wave " + std::to_string(wi) + (wi == 0 ? " (ready): " : ": ");
            for (std::size_t k = 0; k < members.size(); ++k) {
                if (k)
                    txt += ", ";
                txt += g.taskPtr[members[k]]->id;
            }
            txt += "\n";
        }
        say(out, txt);
        return 0;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("taskCount").integer(dispTopo.size());
    jw.key("waveCount").integer(fullWaves.size());
    jw.key("maxWidth").integer(maxWidth);
    jw.key("topoOrder").beginArray();
    for (std::size_t v : dispTopo)
        jw.string(g.taskPtr[v]->id);
    jw.endArray();
    jw.key("ready").beginArray();
    for (std::size_t v : dispReady)
        jw.string(g.taskPtr[v]->id);
    jw.endArray();
    jw.key("waves").beginArray();
    for (const auto& w : fullWaves) {
        jw.beginArray();
        for (std::size_t v : w) {
            if (matchesGroup(v))
                jw.string(g.taskPtr[v]->id);
        }
        jw.endArray();
    }
    jw.endArray();
    if (groupFilter) {
        jw.key("group").string(*groupFilter);
        jw.key("taskWaves").beginObject();
        for (std::size_t v : dispTopo)
            jw.key(g.taskPtr[v]->id).integer(waveOf[v]);
        jw.endObject();
        jw.key("externalIncoming").beginArray();
        for (const auto& e : extIn) {
            jw.beginObject().key("from").string(g.taskPtr[e.u]->id).key("to").string(g.taskPtr[e.v]->id);
            if (!g.taskPtr[e.u]->group.empty())
                jw.key("fromGroup").string(g.taskPtr[e.u]->group);
            jw.endObject();
        }
        jw.endArray();
        jw.key("externalOutgoing").beginArray();
        for (const auto& e : extOut) {
            jw.beginObject().key("from").string(g.taskPtr[e.u]->id).key("to").string(g.taskPtr[e.v]->id);
            if (!g.taskPtr[e.v]->group.empty())
                jw.key("toGroup").string(g.taskPtr[e.v]->group);
            jw.endObject();
        }
        jw.endArray();
    }
    jw.endObject();
    say(out, jw.text() + "\n");
    return 0;
}

// --- 5.3 critical (CPM, dominator choke points, blast radius, slip, group rollups) ---

struct CpmResult {
    std::int64_t makespan = 0;
    std::vector<std::int64_t> es;
    std::vector<std::int64_t> ef;
    std::vector<std::int64_t> ls;
    std::vector<std::int64_t> lf;
    std::vector<std::int64_t> slack;
    std::vector<bool> critical;
};

std::expected<CpmResult, std::string> computeCpm(const PlanGraph& g, std::span<const std::int64_t> durations)
{
    CpmResult res;
    const std::size_t n = g.n;
    res.es.assign(n, 0);
    res.ef.assign(n, 0);
    res.ls.assign(n, 0);
    res.lf.assign(n, 0);
    res.slack.assign(n, 0);
    res.critical.assign(n, false);

    for (std::size_t u : g.topoOrder) {
        std::int64_t bestEs = 0;
        for (std::size_t p : g.preds[u])
            bestEs = std::max(bestEs, res.ef[p]);
        res.es[u] = bestEs;
        if (!checkedAdd(bestEs, durations[u], res.ef[u]))
            return std::unexpected("integer overflow computing earliest finish for task '" + g.taskPtr[u]->id + "'");
        res.makespan = std::max(res.makespan, res.ef[u]);
    }

    for (std::size_t i = n; i-- > 0;) {
        std::size_t u = g.topoOrder[i];
        std::int64_t bestLf = res.makespan;
        if (!g.succs[u].empty()) {
            bestLf = kI64Max;
            for (std::size_t w : g.succs[u])
                bestLf = std::min(bestLf, res.ls[w]);
        }
        res.lf[u] = bestLf;
        res.ls[u] = bestLf - durations[u];
        res.slack[u] = res.ls[u] - res.es[u];
        res.critical[u] = (res.slack[u] == 0);
    }

    return res;
}

// The real nodes that dominate a virtual sink T from a virtual source S in a DAG whose edges are
// adj, S -> each of sources and each of sinks -> T: every path from a source to a sink passes
// through them. Returned in start-to-end order.
std::vector<std::size_t> computeDagChokePoints(std::size_t n, const std::vector<std::vector<std::size_t>>& adj,
                                               const std::vector<std::size_t>& sources,
                                               const std::vector<std::size_t>& sinks)
{
    if (n == 0 || sources.empty() || sinks.empty())
        return {};

    const std::size_t S = n;
    const std::size_t T = n + 1;
    std::vector<std::vector<std::size_t>> full(adj);
    full.resize(n + 2);
    full[S] = sources;
    for (std::size_t t : sinks)
        full[t].push_back(T);

    std::vector<std::size_t> idom = immediateDominators(full, S);
    if (idom[T] == dominatorUnreachable)
        return {};
    std::vector<std::size_t> chokes;
    for (std::size_t cur = idom[T]; cur != S; cur = idom[cur])
        chokes.push_back(cur);
    std::reverse(chokes.begin(), chokes.end());
    return chokes;
}

std::vector<std::size_t> computeBlastRadius(const PlanGraph& g)
{
    const std::size_t n = g.n;
    const std::size_t words = (n + 63) / 64;
    std::vector<std::uint64_t> desc(n * words, 0);
    std::vector<std::size_t> counts(n, 0);

    for (std::size_t i = n; i-- > 0;) {
        std::size_t u = g.topoOrder[i];
        std::uint64_t* du = desc.data() + u * words;
        for (std::size_t v : g.succs[u]) {
            du[v >> 6] |= (1ULL << (v & 63));
            const std::uint64_t* dv = desc.data() + v * words;
            for (std::size_t w = 0; w < words; ++w)
                du[w] |= dv[w];
        }
        std::size_t cnt = 0;
        for (std::size_t w = 0; w < words; ++w)
            cnt += static_cast<std::size_t>(std::popcount(du[w]));
        counts[u] = cnt;
    }
    return counts;
}

int cmdCritical(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::int64_t limit = 20;
    std::vector<std::pair<std::string, std::int64_t>> slips;
    bool flagBlastRadius = false;
    std::vector<std::string> reachIds;
    std::optional<std::string> groupFilter;
    bool flagText = false;
    bool flagMermaid = false;
    std::optional<std::string_view> fileArg;
    bool endOfFlags = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out,
                    "usage: forge plan critical [--top N] [--slip <id>:<+delta>...]\n"
                    "                           [--blast-radius] [--reach <id>...] [--group <name>]\n"
                    "                           [--text|--mermaid] [file|-]\n"
                    "Compute CPM schedule (es/ef/ls/lf/slack), critical paths, dominator choke\n"
                    "points, slip sensitivity, and group rollups.\n");
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            std::string_view val;
            std::string ferr;
            if (matchFlagValue(args, i, "--top", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan critical: " + ferr + "\n");
                    return 2;
                }
                auto lim = parseCliInt64(val, "--top", 0);
                if (!lim) {
                    say(err, "forge plan critical: " + lim.error() + "\n");
                    return 2;
                }
                limit = *lim;
            } else if (matchFlagValue(args, i, "--slip", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan critical: " + ferr + "\n");
                    return 2;
                }
                std::size_t colon = val.rfind(':');
                if (colon == std::string_view::npos || colon == 0 || colon + 1 >= val.size()) {
                    say(err, "forge plan critical: invalid --slip '" + std::string(val) +
                                 "', expected <id>:<+delta>\n");
                    return 2;
                }
                std::string_view idPart = val.substr(0, colon);
                std::string_view deltaPart = val.substr(colon + 1);
                if (!deltaPart.empty() && deltaPart[0] == '+')
                    deltaPart.remove_prefix(1);
                auto delta = parseCliInt64(deltaPart, "--slip delta", 0);
                if (!delta) {
                    say(err, "forge plan critical: " + delta.error() + "\n");
                    return 2;
                }
                slips.emplace_back(std::string(idPart), *delta);
            } else if (matchFlagValue(args, i, "--reach", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan critical: " + ferr + "\n");
                    return 2;
                }
                reachIds.emplace_back(val);
            } else if (matchFlagValue(args, i, "--group", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan critical: " + ferr + "\n");
                    return 2;
                }
                groupFilter = std::string(val);
            } else if (a == "--blast-radius") {
                flagBlastRadius = true;
            } else if (a == "--text") {
                flagText = true;
            } else if (a == "--mermaid") {
                flagMermaid = true;
            } else if (auto retired = retiredOption("plan critical", a)) {
                say(err, "forge plan critical: " + *retired + "\n");
                return 2;
            } else {
                say(err, "forge plan critical: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        if (fileArg) {
            say(err, "forge plan critical: unexpected extra argument '" + std::string(a) + "'\n");
            return 2;
        }
        fileArg = a;
    }

    if (flagText && flagMermaid) {
        say(err, "forge plan critical: --text and --mermaid are mutually exclusive\n");
        return 2;
    }

    auto loaded = loadValidatedPlan(fileArg, io, true, reachIds);
    if (!loaded) {
        say(err, loaded.error().second);
        return loaded.error().first;
    }
    const PlanGraph& g = loaded->graph;

    std::vector<std::int64_t> durations(g.n, 0);
    for (std::size_t v = 0; v < g.n; ++v)
        durations[v] = g.taskPtr[v]->baseDuration();

    auto cpmExp = computeCpm(g, durations);
    if (!cpmExp) {
        say(err, "forge plan critical: " + cpmExp.error() + "\n");
        return 1;
    }
    const CpmResult& cpm = *cpmExp;

    // Tight critical subgraph
    std::vector<std::vector<std::size_t>> tightSucc(g.n);
    std::vector<std::size_t> tightInDeg(g.n, 0);
    for (std::size_t u = 0; u < g.n; ++u) {
        if (!cpm.critical[u])
            continue;
        for (std::size_t v : g.succs[u]) {
            if (cpm.critical[v] && cpm.ef[u] == cpm.es[v]) {
                tightSucc[u].push_back(v);
                ++tightInDeg[v];
            }
        }
    }

    std::vector<std::size_t> critSources, critSinks;
    for (std::size_t v = 0; v < g.n; ++v) {
        if (!cpm.critical[v])
            continue;
        if (cpm.es[v] == 0 && tightInDeg[v] == 0)
            critSources.push_back(v);
        if (cpm.ef[v] == cpm.makespan && tightSucc[v].empty())
            critSinks.push_back(v);
    }

    // Saturating DP for critical path count
    std::vector<std::int64_t> ways(g.n, 0);
    bool saturated = false;
    for (std::size_t i = g.n; i-- > 0;) {
        std::size_t u = g.topoOrder[i];
        if (!cpm.critical[u])
            continue;
        if (cpm.ef[u] == cpm.makespan && tightSucc[u].empty())
            ways[u] = 1;
        for (std::size_t v : tightSucc[u])
            ways[u] = satAddI64(ways[u], ways[v], saturated);
    }
    std::int64_t critPathCount = 0;
    for (std::size_t s : critSources)
        critPathCount = satAddI64(critPathCount, ways[s], saturated);

    // Lexicographic enumeration of up to `limit` critical paths (iterative to handle deep chains)
    std::vector<std::vector<std::string>> critPaths;
    if (limit > 0) {
        struct PathFrame {
            std::size_t u;
            std::size_t nextEdge;
        };
        std::vector<PathFrame> frames;
        for (std::size_t s : critSources) {
            if (ways[s] <= 0 || static_cast<std::int64_t>(critPaths.size()) >= limit)
                continue;
            frames.push_back({ s, 0 });
            while (!frames.empty()) {
                PathFrame& f = frames.back();
                std::size_t u = f.u;
                if (cpm.ef[u] == cpm.makespan && tightSucc[u].empty()) {
                    std::vector<std::string> path;
                    path.reserve(frames.size());
                    for (const PathFrame& pf : frames)
                        path.push_back(g.taskPtr[pf.u]->id);
                    critPaths.push_back(std::move(path));
                    frames.pop_back();
                    if (static_cast<std::int64_t>(critPaths.size()) >= limit) {
                        frames.clear();
                        break;
                    }
                    continue;
                }
                bool pushed = false;
                while (f.nextEdge < tightSucc[u].size()) {
                    std::size_t v = tightSucc[u][f.nextEdge++];
                    if (ways[v] > 0) {
                        frames.push_back({ v, 0 });
                        pushed = true;
                        break;
                    }
                }
                if (!pushed)
                    frames.pop_back();
            }
        }
    }
    bool truncated = saturated || critPathCount > static_cast<std::int64_t>(critPaths.size());

    // Dominator choke points (structural and critical)
    std::vector<std::size_t> structSources, structSinks;
    for (std::size_t v = 0; v < g.n; ++v) {
        if (g.preds[v].empty())
            structSources.push_back(v);
        if (g.succs[v].empty())
            structSinks.push_back(v);
    }
    std::vector<std::size_t> structuralChokes =
        computeDagChokePoints(g.n, g.succs, structSources, structSinks);
    std::vector<std::size_t> criticalChokes =
        computeDagChokePoints(g.n, tightSucc, critSources, critSinks);

    // Blast radius
    bool blastComputed = (g.n <= kAutoBitsetLimit || flagBlastRadius);
    std::vector<std::size_t> blastRadius;
    if (blastComputed)
        blastRadius = computeBlastRadius(g);

    // Slip sensitivity
    struct SlipReport {
        std::int64_t oldMakespan = 0;
        std::int64_t newMakespan = 0;
        std::int64_t makespanDelta = 0;
        std::vector<std::pair<std::string, std::int64_t>> applied;
        std::vector<std::string> newlyCritical;
    };
    std::optional<SlipReport> slipReport;
    if (!slips.empty()) {
        std::vector<std::int64_t> slippedDur = durations;
        std::map<std::string, std::int64_t> slipMap;
        for (const auto& [id, delta] : slips) {
            auto it = g.idToCanon.find(id);
            if (it == g.idToCanon.end()) {
                say(err, "forge plan critical: unknown task id for --slip: '" + id + "'\n");
                return 2;
            }
            std::int64_t nextD = 0;
            if (!checkedAdd(slippedDur[it->second], delta, nextD)) {
                say(err, "forge plan critical: integer overflow applying --slip to task '" + id + "'\n");
                return 1;
            }
            slippedDur[it->second] = nextD;
            std::int64_t prevAcc = slipMap[id];
            std::int64_t nextAcc = 0;
            if (!checkedAdd(prevAcc, delta, nextAcc)) {
                say(err, "forge plan critical: integer overflow accumulating --slip for task '" + id + "'\n");
                return 1;
            }
            slipMap[id] = nextAcc;
        }
        auto slipCpm = computeCpm(g, slippedDur);
        if (!slipCpm) {
            say(err, "forge plan critical: " + slipCpm.error() + "\n");
            return 1;
        }
        SlipReport sr;
        sr.oldMakespan = cpm.makespan;
        sr.newMakespan = slipCpm->makespan;
        if (!checkedSub(sr.newMakespan, sr.oldMakespan, sr.makespanDelta)) {
            say(err, "forge plan critical: integer overflow computing slip makespanDelta\n");
            return 1;
        }
        for (const auto& [id, d] : slipMap)
            sr.applied.emplace_back(id, d);
        for (std::size_t v = 0; v < g.n; ++v) {
            if (!cpm.critical[v] && slipCpm->critical[v])
                sr.newlyCritical.push_back(g.taskPtr[v]->id);
        }
        slipReport = std::move(sr);
    }

    // Group rollups
    struct GroupRollup {
        std::int64_t start = kI64Max;
        std::int64_t end = 0;
        std::int64_t totalDuration = 0;
        std::int64_t totalCost = 0;
        std::size_t taskCount = 0;
        std::size_t criticalCount = 0;
        std::size_t externalIncomingCount = 0;
        std::size_t externalOutgoingCount = 0;
    };
    std::map<std::string, GroupRollup> rollups;
    for (std::size_t v = 0; v < g.n; ++v) {
        const std::string& grp = g.taskPtr[v]->group;
        if (grp.empty())
            continue;
        GroupRollup& r = rollups[grp];
        r.start = std::min(r.start, cpm.es[v]);
        r.end = std::max(r.end, cpm.ef[v]);
        if (!checkedAdd(r.totalDuration, durations[v], r.totalDuration)) {
            say(err, "forge plan critical: integer overflow summing duration for group '" + grp + "'\n");
            return 1;
        }
        if (!checkedAdd(r.totalCost, g.taskPtr[v]->baseCost(), r.totalCost)) {
            say(err, "forge plan critical: integer overflow summing cost for group '" + grp + "'\n");
            return 1;
        }
        ++r.taskCount;
        if (cpm.critical[v])
            ++r.criticalCount;
    }
    for (std::size_t u = 0; u < g.n; ++u) {
        const std::string& gu = g.taskPtr[u]->group;
        for (std::size_t v : g.succs[u]) {
            const std::string& gv = g.taskPtr[v]->group;
            if (gu != gv) {
                if (!gu.empty())
                    ++rollups[gu].externalOutgoingCount;
                if (!gv.empty())
                    ++rollups[gv].externalIncomingCount;
            }
        }
    }

    auto matchesGroup = [&](std::size_t v) { return !groupFilter || g.taskPtr[v]->group == *groupFilter; };

    std::vector<std::pair<std::size_t, std::size_t>> extIn, extOut;
    if (groupFilter) {
        for (std::size_t u = 0; u < g.n; ++u) {
            for (std::size_t v : g.succs[u]) {
                bool uIn = matchesGroup(u);
                bool vIn = matchesGroup(v);
                if (!uIn && vIn)
                    extIn.emplace_back(u, v);
                else if (uIn && !vIn)
                    extOut.emplace_back(u, v);
            }
        }
    }

    if (flagMermaid) {
        std::string m = "graph LR\n  classDef critical stroke:#e11d48,stroke-width:2px;\n";
        for (std::size_t v = 0; v < g.n; ++v) {
            if (!matchesGroup(v))
                continue;
            m += "  n" + std::to_string(v) + "[\"" + mermaidLabel(g.taskPtr[v]->id) + " (" +
                 std::to_string(durations[v]) + ")\"]";
            if (cpm.critical[v])
                m += ":::critical";
            m += "\n";
        }
        for (std::size_t u = 0; u < g.n; ++u) {
            if (!matchesGroup(u))
                continue;
            for (std::size_t v : g.succs[u]) {
                if (!matchesGroup(v))
                    continue;
                bool tight = cpm.critical[u] && cpm.critical[v] && cpm.ef[u] == cpm.es[v];
                m += "  n" + std::to_string(u) + (tight ? " ==> " : " --> ") + "n" + std::to_string(v) + "\n";
            }
        }
        say(out, m);
        return 0;
    }

    if (flagText) {
        std::ostringstream oss;
        oss << "makespan: " << cpm.makespan << ", criticalPaths: " << critPathCount
            << (saturated ? " (saturated)" : "") << "\n";
        if (!structuralChokes.empty()) {
            oss << "structuralChokePoints:";
            for (std::size_t v : structuralChokes)
                oss << " " << g.taskPtr[v]->id;
            oss << "\n";
        }
        if (!criticalChokes.empty()) {
            oss << "criticalChokePoints:";
            for (std::size_t v : criticalChokes)
                oss << " " << g.taskPtr[v]->id;
            oss << "\n";
        }
        oss << "ID\tDUR\tES\tEF\tLS\tLF\tSLACK\tCRIT\n";
        for (std::size_t v = 0; v < g.n; ++v) {
            if (!matchesGroup(v))
                continue;
            oss << g.taskPtr[v]->id << "\t" << durations[v] << "\t" << cpm.es[v] << "\t" << cpm.ef[v] << "\t"
                << cpm.ls[v] << "\t" << cpm.lf[v] << "\t" << cpm.slack[v] << "\t" << (cpm.critical[v] ? "*" : "")
                << "\n";
        }
        if (slipReport) {
            oss << "slip: " << slipReport->oldMakespan << " -> " << slipReport->newMakespan << " (+"
                << slipReport->makespanDelta << ")\n";
        }
        say(out, oss.str());
        return 0;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("makespan").integer(cpm.makespan);
    jw.key("taskCount").integer(g.n);
    jw.key("criticalPathCount").integer(critPathCount);
    jw.key("criticalPathsSaturated").boolean(saturated);
    jw.key("truncated").boolean(truncated);
    jw.key("criticalPaths").beginArray();
    for (const auto& p : critPaths) {
        jw.beginArray();
        for (const auto& id : p)
            jw.string(id);
        jw.endArray();
    }
    jw.endArray();

    jw.key("structuralChokePoints").beginArray();
    for (std::size_t v : structuralChokes)
        jw.string(g.taskPtr[v]->id);
    jw.endArray();
    jw.key("criticalChokePoints").beginArray();
    for (std::size_t v : criticalChokes)
        jw.string(g.taskPtr[v]->id);
    jw.endArray();
    jw.key("blastRadiusComputed").boolean(blastComputed);

    jw.key("tasks").beginArray();
    for (std::size_t v = 0; v < g.n; ++v) {
        if (!matchesGroup(v))
            continue;
        jw.beginObject();
        jw.key("id").string(g.taskPtr[v]->id);
        jw.key("duration").integer(durations[v]);
        jw.key("es").integer(cpm.es[v]);
        jw.key("ef").integer(cpm.ef[v]);
        jw.key("ls").integer(cpm.ls[v]);
        jw.key("lf").integer(cpm.lf[v]);
        jw.key("slack").integer(cpm.slack[v]);
        jw.key("critical").boolean(cpm.critical[v]);
        if (!g.taskPtr[v]->group.empty())
            jw.key("group").string(g.taskPtr[v]->group);
        if (blastComputed)
            jw.key("blastRadius").integer(blastRadius[v]);
        jw.endObject();
    }
    jw.endArray();

    if (slipReport) {
        jw.key("slip").beginObject();
        jw.key("oldMakespan").integer(slipReport->oldMakespan);
        jw.key("newMakespan").integer(slipReport->newMakespan);
        jw.key("makespanDelta").integer(slipReport->makespanDelta);
        jw.key("applied").beginArray();
        for (const auto& [id, d] : slipReport->applied)
            jw.beginObject().key("id").string(id).key("delta").integer(d).endObject();
        jw.endArray();
        jw.key("newlyCritical").beginArray();
        for (const auto& id : slipReport->newlyCritical)
            jw.string(id);
        jw.endArray();
        jw.endObject();
    }

    if (!rollups.empty()) {
        jw.key("groups").beginArray();
        for (const auto& [name, r] : rollups) {
            if (groupFilter && name != *groupFilter)
                continue;
            std::int64_t span = r.taskCount == 0 ? 0 : (r.end - r.start);
            jw.beginObject();
            jw.key("group").string(name);
            jw.key("start").integer(r.taskCount == 0 ? 0 : r.start);
            jw.key("end").integer(r.end);
            jw.key("span").integer(span);
            jw.key("totalDuration").integer(r.totalDuration);
            jw.key("totalCost").integer(r.totalCost);
            jw.key("taskCount").integer(r.taskCount);
            jw.key("criticalCount").integer(r.criticalCount);
            jw.key("externalIncomingCount").integer(r.externalIncomingCount);
            jw.key("externalOutgoingCount").integer(r.externalOutgoingCount);
            jw.endObject();
        }
        jw.endArray();
    }

    if (groupFilter)
        writeGroupExternalEdges(jw, g, *groupFilter, extIn, extOut);

    jw.endObject();
    say(out, jw.text() + "\n");
    return 0;
}

// --- 5.4 cut (Exact Dinic min s-t vertex/edge cut) ---

int cmdCut(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    bool sawVertex = false;
    bool sawEdge = false;
    std::string weightKind = "unit";
    std::vector<std::string> fromIds;
    std::vector<std::string> toIds;
    bool includeEndpoints = false;
    bool flagText = false;
    bool flagMermaid = false;
    std::optional<std::string_view> fileArg;
    bool endOfFlags = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out,
                    "usage: forge plan cut [--vertex|--edge] [--weight unit|duration|cost]\n"
                    "                      [--from <id>...] [--to <id>...] [--include-endpoints]\n"
                    "                      [--text|--mermaid] [file|-]\n"
                    "Compute exact minimum s-t vertex or edge cut via Dinic max-flow.\n");
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            std::string_view val;
            std::string ferr;
            if (a == "--vertex") {
                sawVertex = true;
            } else if (a == "--edge") {
                sawEdge = true;
            } else if (a == "--include-endpoints") {
                includeEndpoints = true;
            } else if (a == "--text") {
                flagText = true;
            } else if (a == "--mermaid") {
                flagMermaid = true;
            } else if (matchFlagValue(args, i, "--weight", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan cut: " + ferr + "\n");
                    return 2;
                }
                if (val != "unit" && val != "duration" && val != "cost") {
                    say(err, "forge plan cut: invalid --weight '" + std::string(val) +
                                 "' (expected unit, duration, or cost)\n");
                    return 2;
                }
                weightKind = std::string(val);
            } else if (matchFlagValue(args, i, "--from", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan cut: " + ferr + "\n");
                    return 2;
                }
                fromIds.emplace_back(val);
            } else if (matchFlagValue(args, i, "--to", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan cut: " + ferr + "\n");
                    return 2;
                }
                toIds.emplace_back(val);
            } else {
                say(err, "forge plan cut: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        if (fileArg) {
            say(err, "forge plan cut: unexpected extra argument '" + std::string(a) + "'\n");
            return 2;
        }
        fileArg = a;
    }

    if (sawVertex && sawEdge) {
        say(err, "forge plan cut: --vertex and --edge are mutually exclusive\n");
        return 2;
    }
    if (flagText && flagMermaid) {
        say(err, "forge plan cut: --text and --mermaid are mutually exclusive\n");
        return 2;
    }
    bool isEdgeCut = sawEdge;
    if (isEdgeCut && weightKind != "unit") {
        say(err, "forge plan cut: --edge supports only --weight unit\n");
        return 2;
    }

    auto loaded = loadValidatedPlan(fileArg, io, true);
    if (!loaded) {
        say(err, loaded.error().second);
        return loaded.error().first;
    }
    const PlanGraph& g = loaded->graph;

    std::vector<bool> inFrom(g.n, false), inTo(g.n, false);
    if (fromIds.empty()) {
        for (std::size_t v = 0; v < g.n; ++v)
            if (g.preds[v].empty())
                inFrom[v] = true;
    } else {
        for (const std::string& id : fromIds) {
            auto it = g.idToCanon.find(id);
            if (it == g.idToCanon.end()) {
                say(err, "forge plan cut: unknown task id for --from: '" + id + "'\n");
                return 2;
            }
            inFrom[it->second] = true;
        }
    }
    if (toIds.empty()) {
        for (std::size_t v = 0; v < g.n; ++v)
            if (g.succs[v].empty())
                inTo[v] = true;
    } else {
        for (const std::string& id : toIds) {
            auto it = g.idToCanon.find(id);
            if (it == g.idToCanon.end()) {
                say(err, "forge plan cut: unknown task id for --to: '" + id + "'\n");
                return 2;
            }
            inTo[it->second] = true;
        }
    }

    // Reachability in original graph
    std::vector<bool> reachFrom(g.n, false), reachesTo(g.n, false);
    {
        std::queue<std::size_t> q;
        for (std::size_t v = 0; v < g.n; ++v) {
            if (inFrom[v]) {
                reachFrom[v] = true;
                q.push(v);
            }
        }
        while (!q.empty()) {
            std::size_t u = q.front();
            q.pop();
            for (std::size_t v : g.succs[u]) {
                if (!reachFrom[v]) {
                    reachFrom[v] = true;
                    q.push(v);
                }
            }
        }
    }
    {
        std::queue<std::size_t> q;
        for (std::size_t v = 0; v < g.n; ++v) {
            if (inTo[v]) {
                reachesTo[v] = true;
                q.push(v);
            }
        }
        while (!q.empty()) {
            std::size_t v = q.front();
            q.pop();
            for (std::size_t u : g.preds[v]) {
                if (!reachesTo[u]) {
                    reachesTo[u] = true;
                    q.push(u);
                }
            }
        }
    }

    std::vector<bool> onPath(g.n, false);
    bool connected = false;
    for (std::size_t v = 0; v < g.n; ++v) {
        if (reachFrom[v] && reachesTo[v]) {
            onPath[v] = true;
            connected = true;
        }
    }

    std::string status;
    std::int64_t cutWeight = 0;
    std::vector<std::size_t> cutVertices;
    std::vector<std::pair<std::size_t, std::size_t>> cutEdges;
    std::vector<std::size_t> sourceSide, sinkSide;

    if (!connected) {
        status = "disconnected";
    } else if (!isEdgeCut) {
        // Vertex cut on onPath subgraph: v_in = v, v_out = v + n, S = 2n, T = 2n + 1
        const std::size_t S = 2 * g.n;
        const std::size_t T = 2 * g.n + 1;
        Dinic dinic(2 * g.n + 2);
        for (std::size_t v = 0; v < g.n; ++v) {
            if (!onPath[v])
                continue;
            bool prot = !includeEndpoints && (inFrom[v] || inTo[v]);
            std::int64_t w = 1;
            if (weightKind == "duration")
                w = g.taskPtr[v]->baseDuration();
            else if (weightKind == "cost")
                w = g.taskPtr[v]->baseCost();
            dinic.addEdge(v, v + g.n, w, prot);
            if (inFrom[v])
                dinic.addEdge(S, v, 0, true);
            if (inTo[v])
                dinic.addEdge(v + g.n, T, 0, true);
            for (std::size_t nxt : g.succs[v]) {
                if (onPath[nxt])
                    dinic.addEdge(v + g.n, nxt, 0, true);
            }
        }

        if (dinic.hasUnlimitedPath(S, T)) {
            status = "unseparable";
        } else {
            i128 flow = dinic.maxFlow(S, T);
            if (flow > kI64Max) {
                say(err, "forge plan cut: integer overflow computing minimum cut weight\n");
                return 1;
            }
            cutWeight = static_cast<std::int64_t>(flow);
            status = "cut";
            std::vector<bool> vis = dinic.residualReachable(S);
            std::vector<bool> isCut(g.n, false);
            for (std::size_t v = 0; v < g.n; ++v) {
                if (onPath[v] && vis[v] && !vis[v + g.n]) {
                    cutVertices.push_back(v);
                    isCut[v] = true;
                }
            }
            // Post-cut reachability from `from` among onPath vertices
            std::vector<bool> postReach(g.n, false);
            std::queue<std::size_t> q;
            for (std::size_t v = 0; v < g.n; ++v) {
                if (onPath[v] && inFrom[v] && !isCut[v]) {
                    postReach[v] = true;
                    q.push(v);
                }
            }
            while (!q.empty()) {
                std::size_t u = q.front();
                q.pop();
                for (std::size_t v : g.succs[u]) {
                    if (onPath[v] && !isCut[v] && !postReach[v]) {
                        postReach[v] = true;
                        q.push(v);
                    }
                }
            }
            for (std::size_t v = 0; v < g.n; ++v) {
                if (!onPath[v] || isCut[v])
                    continue;
                if (postReach[v])
                    sourceSide.push_back(v);
                else
                    sinkSide.push_back(v);
            }
        }
    } else {
        // Edge cut on onPath subgraph: 0..n-1, S = n, T = n + 1
        const std::size_t S = g.n;
        const std::size_t T = g.n + 1;
        Dinic dinic(g.n + 2);
        for (std::size_t v = 0; v < g.n; ++v) {
            if (!onPath[v])
                continue;
            if (inFrom[v])
                dinic.addEdge(S, v, 0, true);
            if (inTo[v])
                dinic.addEdge(v, T, 0, true);
            for (std::size_t nxt : g.succs[v]) {
                if (onPath[nxt])
                    dinic.addEdge(v, nxt, 1, false);
            }
        }

        if (dinic.hasUnlimitedPath(S, T)) {
            status = "unseparable";
        } else {
            i128 flow = dinic.maxFlow(S, T);
            if (flow > kI64Max) {
                say(err, "forge plan cut: integer overflow computing minimum cut weight\n");
                return 1;
            }
            cutWeight = static_cast<std::int64_t>(flow);
            status = "cut";
            std::vector<bool> vis = dinic.residualReachable(S);
            for (std::size_t u = 0; u < g.n; ++u) {
                if (!onPath[u])
                    continue;
                for (std::size_t v : g.succs[u]) {
                    if (onPath[v] && vis[u] && !vis[v])
                        cutEdges.emplace_back(u, v);
                }
            }
            for (std::size_t v = 0; v < g.n; ++v) {
                if (!onPath[v])
                    continue;
                if (vis[v])
                    sourceSide.push_back(v);
                else
                    sinkSide.push_back(v);
            }
        }
    }

    int exitCode = (status == "unseparable") ? 1 : 0;

    if (flagMermaid) {
        std::set<std::size_t> cutVSet(cutVertices.begin(), cutVertices.end());
        std::set<std::pair<std::size_t, std::size_t>> cutESet(cutEdges.begin(), cutEdges.end());
        std::string m = "graph LR\n  classDef cut stroke:#e11d48,stroke-width:3px,stroke-dasharray: 4 2;\n";
        for (std::size_t v = 0; v < g.n; ++v) {
            m += "  n" + std::to_string(v) + "[\"" + mermaidLabel(g.taskPtr[v]->id) + "\"]";
            if (cutVSet.contains(v))
                m += ":::cut";
            m += "\n";
        }
        for (std::size_t u = 0; u < g.n; ++u) {
            for (std::size_t v : g.succs[u]) {
                bool isCutE = cutESet.contains({ u, v });
                m += "  n" + std::to_string(u) + (isCutE ? " -. cut .-> " : " --> ") + "n" + std::to_string(v) + "\n";
            }
        }
        say(out, m);
        return exitCode;
    }

    if (flagText) {
        std::ostringstream oss;
        oss << "status: " << status << ", mode: " << (isEdgeCut ? "edge" : "vertex") << ", weight: " << weightKind;
        if (status != "unseparable")
            oss << ", cutWeight: " << cutWeight;
        oss << "\n";
        if (!cutVertices.empty()) {
            oss << "cutVertices:";
            for (std::size_t v : cutVertices)
                oss << " " << g.taskPtr[v]->id;
            oss << "\n";
        }
        if (!cutEdges.empty()) {
            oss << "cutEdges:\n";
            for (auto [u, v] : cutEdges)
                oss << "  " << g.taskPtr[u]->id << " -> " << g.taskPtr[v]->id << "\n";
        }
        say(out, oss.str());
        return exitCode;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("status").string(status);
    jw.key("mode").string(isEdgeCut ? "edge" : "vertex");
    jw.key("weight").string(weightKind);
    jw.key("includeEndpoints").boolean(includeEndpoints);
    if (status == "unseparable")
        jw.key("cutWeight").null();
    else
        jw.key("cutWeight").integer(cutWeight);

    jw.key("from").beginArray();
    for (std::size_t v = 0; v < g.n; ++v)
        if (inFrom[v])
            jw.string(g.taskPtr[v]->id);
    jw.endArray();
    jw.key("to").beginArray();
    for (std::size_t v = 0; v < g.n; ++v)
        if (inTo[v])
            jw.string(g.taskPtr[v]->id);
    jw.endArray();

    if (!isEdgeCut) {
        jw.key("cutVertices").beginArray();
        for (std::size_t v : cutVertices)
            jw.string(g.taskPtr[v]->id);
        jw.endArray();
    } else {
        jw.key("cutEdges").beginArray();
        for (auto [u, v] : cutEdges)
            jw.beginObject().key("from").string(g.taskPtr[u]->id).key("to").string(g.taskPtr[v]->id).endObject();
        jw.endArray();
    }

    jw.key("reachableFromStart").beginArray();
    for (std::size_t v = 0; v < g.n; ++v)
        if (reachFrom[v])
            jw.string(g.taskPtr[v]->id);
    jw.endArray();
    jw.key("reachesEnd").beginArray();
    for (std::size_t v = 0; v < g.n; ++v)
        if (reachesTo[v])
            jw.string(g.taskPtr[v]->id);
    jw.endArray();
    jw.key("outside").beginArray();
    for (std::size_t v = 0; v < g.n; ++v)
        if (!onPath[v])
            jw.string(g.taskPtr[v]->id);
    jw.endArray();

    if (status == "cut") {
        jw.key("sourceSide").beginArray();
        for (std::size_t v : sourceSide)
            jw.string(g.taskPtr[v]->id);
        jw.endArray();
        jw.key("sinkSide").beginArray();
        for (std::size_t v : sinkSide)
            jw.string(g.taskPtr[v]->id);
        jw.endArray();
    }
    jw.endObject();
    say(out, jw.text() + "\n");
    return exitCode;
}

// --- 5.5 schedule (Event-based RCPSP: CPM, Serial SGS, bounded exact active-schedule BnB) ---

struct UsageTimeline {
    // Maps change-point time -> absolute usage on [time, next_time). Before first key usage is 0.
    std::map<std::int64_t, std::int64_t> m;

    std::expected<std::int64_t, std::string> earliestFeasible(std::int64_t est, std::int64_t dur, std::int64_t req,
                                                              std::int64_t cap) const
    {
        std::int64_t t = est;
        if (static_cast<i128>(t) + static_cast<i128>(dur) > kI64Max)
            return std::unexpected("integer overflow computing task end time");
        const std::int64_t maxAllow = cap - req;
        auto it = m.upper_bound(t);
        std::int64_t curUsage = (it == m.begin()) ? 0 : std::prev(it)->second;
        if (curUsage > maxAllow) {
            while (it != m.end() && it->second > maxAllow)
                ++it;
            if (it == m.end())
                return std::unexpected("internal error: resource timeline never returned to feasible usage");
            t = it->first;
            ++it;
            if (static_cast<i128>(t) + static_cast<i128>(dur) > kI64Max)
                return std::unexpected("integer overflow computing task end time");
        }
        while (it != m.end() && static_cast<i128>(it->first) < static_cast<i128>(t) + static_cast<i128>(dur)) {
            if (it->second > maxAllow) {
                while (it != m.end() && it->second > maxAllow)
                    ++it;
                if (it == m.end())
                    return std::unexpected("internal error: resource timeline never returned to feasible usage");
                t = it->first;
                ++it;
                if (static_cast<i128>(t) + static_cast<i128>(dur) > kI64Max)
                    return std::unexpected("integer overflow computing task end time");
            } else {
                ++it;
            }
        }
        return t;
    }

    void addInterval(std::int64_t s, std::int64_t f, std::int64_t delta)
    {
        if (s >= f || delta == 0)
            return;
        auto ensureKey = [&](std::int64_t t) {
            auto it = m.lower_bound(t);
            if (it != m.end() && it->first == t)
                return it;
            std::int64_t prevVal = (it == m.begin()) ? 0 : std::prev(it)->second;
            return m.emplace_hint(it, t, prevVal);
        };
        auto itF = ensureKey(f);
        auto itS = ensureKey(s);
        for (auto it = itS; it != itF; ++it)
            it->second += delta;
        auto tryCoalesce = [&](std::map<std::int64_t, std::int64_t>::iterator it) {
            if (it == m.end())
                return;
            std::int64_t prevVal = (it == m.begin()) ? 0 : std::prev(it)->second;
            if (it->second == prevVal)
                m.erase(it);
        };
        tryCoalesce(itF);
        tryCoalesce(itS);
    }
};

struct ScheduleResource {
    std::string name;
    std::int64_t cap = 1;
    bool isWorkers = false;
};

struct ScheduleInstance {
    const PlanGraph* g = nullptr;
    std::vector<std::int64_t> dur;
    std::vector<ScheduleResource> resources;
    std::vector<std::vector<std::pair<std::size_t, std::int64_t>>> taskRes;
    bool constrained = false;
};

std::expected<std::int64_t, std::string> earliestFeasibleAll(const ScheduleInstance& inst,
                                                             const std::vector<UsageTimeline>& timelines,
                                                             std::size_t u, std::int64_t est)
{
    std::int64_t d = inst.dur[u];
    if (d == 0)
        return est;
    const auto& reqs = inst.taskRes[u];
    if (reqs.empty()) {
        if (static_cast<i128>(est) + static_cast<i128>(d) > kI64Max)
            return std::unexpected("integer overflow computing task end time");
        return est;
    }
    std::int64_t t = est;
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto [r, req] : reqs) {
            auto nextT = timelines[r].earliestFeasible(t, d, req, inst.resources[r].cap);
            if (!nextT)
                return std::unexpected(nextT.error());
            if (*nextT > t) {
                t = *nextT;
                changed = true;
            }
        }
    }
    return t;
}

struct ScheduleSolution {
    std::int64_t makespan = 0;
    std::vector<std::int64_t> starts;
    std::vector<std::int64_t> ends;
};

constexpr i128 kPinInf = (static_cast<i128>(1) << 110);

struct PinContext {
    bool hasPins = false;
    std::vector<std::optional<std::int64_t>> pinStart; // canonIdx -> start
    std::vector<i128> pinLf;                           // exact latest finish forced by pinned descendants (kPinInf if none)
    std::vector<i128> pinLs;                           // exact latest start forced by pinned descendants (kPinInf if none)
    std::vector<std::int64_t> pinnedEs;                // earliest start respecting pins (unconstrained)
    std::vector<std::int64_t> pinnedEf;                // earliest finish respecting pins (unconstrained)
    std::int64_t pinnedCpmMakespan = 0;
    std::vector<UsageTimeline> pinTimelines;
    std::optional<std::string> infeasibleReason;
};

std::expected<std::pair<std::string, std::int64_t>, std::string> parsePinSpec(std::string_view val)
{
    std::size_t colon = val.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= val.size())
        return std::unexpected("invalid --pin '" + std::string(val) + "', expected <id>:<start>");
    std::string_view idPart = val.substr(0, colon);
    std::string_view startPart = val.substr(colon + 1);
    auto st = parseCliInt64(startPart, "--pin start", 0);
    if (!st)
        return std::unexpected(st.error());
    return std::make_pair(std::string(idPart), *st);
}

// Pre-validates pins against precedence (including transitive pinned pairs) and pinned-only resource
// capacities, and computes exact pinLf/pinLs deadlines and pre-committed timelines.
// Returns exit-code 2 errors via expected::unexpected(pair{2, msg}), overflow via {1, msg}, and
// infeasibility via PinContext::infeasibleReason.
std::expected<PinContext, std::pair<int, std::string>> buildPinContext(
    const ScheduleInstance& inst, std::span<const std::pair<std::string, std::int64_t>> rawPins)
{
    const PlanGraph& g = *inst.g;
    const std::size_t n = g.n;
    const std::size_t R = inst.resources.size();

    PinContext ctx;
    ctx.hasPins = !rawPins.empty();
    ctx.pinStart.resize(n);
    ctx.pinLf.assign(n, kPinInf);
    ctx.pinLs.assign(n, kPinInf);
    ctx.pinnedEs.assign(n, 0);
    ctx.pinnedEf.assign(n, 0);
    ctx.pinTimelines.resize(R);

    if (!ctx.hasPins)
        return ctx;

    for (const auto& [id, start] : rawPins) {
        auto it = g.idToCanon.find(id);
        if (it == g.idToCanon.end())
            return std::unexpected(std::make_pair(2, "unknown task id for --pin: '" + id + "'"));
        std::size_t v = it->second;
        if (ctx.pinStart[v].has_value())
            return std::unexpected(std::make_pair(2, "duplicate --pin for task '" + id + "'"));
        std::int64_t endCheck = 0;
        if (!checkedAdd(start, inst.dur[v], endCheck))
            return std::unexpected(
                std::make_pair(1, "integer overflow computing pinned end time for task '" + id + "'"));
        ctx.pinStart[v] = start;
    }

    // Forward pass respecting pinned starts: validates cpm.es[v] <= pinStart[v] and all transitive
    // pinned-to-pinned precedence distances.
    for (std::size_t u : g.topoOrder) {
        std::int64_t e = 0;
        for (std::size_t p : g.preds[u])
            e = std::max(e, ctx.pinnedEf[p]);
        if (ctx.pinStart[u].has_value()) {
            if (e > *ctx.pinStart[u]) {
                ctx.infeasibleReason = "pinned task '" + g.taskPtr[u]->id + "' start " +
                                       std::to_string(*ctx.pinStart[u]) +
                                       " violates precedence (earliest allowed " + std::to_string(e) + ")";
                return ctx;
            }
            ctx.pinnedEs[u] = *ctx.pinStart[u];
        } else {
            ctx.pinnedEs[u] = e;
        }
        if (!checkedAdd(ctx.pinnedEs[u], inst.dur[u], ctx.pinnedEf[u])) {
            return std::unexpected(
                std::make_pair(1, "integer overflow computing earliest finish for task '" + g.taskPtr[u]->id + "'"));
        }
        ctx.pinnedCpmMakespan = std::max(ctx.pinnedCpmMakespan, ctx.pinnedEf[u]);
    }

    // Backward pass from pinned tasks: exact latest finish pinLf[u] and latest start pinLs[u].
    for (std::size_t i = n; i-- > 0;) {
        std::size_t u = g.topoOrder[i];
        i128 lf = kPinInf;
        for (std::size_t w : g.succs[u]) {
            if (ctx.pinLs[w] < lf)
                lf = ctx.pinLs[w];
        }
        if (ctx.pinStart[u].has_value()) {
            i128 pf = static_cast<i128>(ctx.pinnedEf[u]);
            if (pf > lf) {
                ctx.infeasibleReason = "pinned task '" + g.taskPtr[u]->id + "' end " +
                                       std::to_string(ctx.pinnedEf[u]) + " exceeds pinned-successor deadline " +
                                       std::to_string(static_cast<std::int64_t>(lf));
                return ctx;
            }
            ctx.pinLf[u] = pf;
            ctx.pinLs[u] = static_cast<i128>(*ctx.pinStart[u]);
        } else if (lf < kPinInf) {
            ctx.pinLf[u] = lf;
            if (static_cast<i128>(ctx.pinnedEf[u]) > lf) {
                ctx.infeasibleReason = "task '" + g.taskPtr[u]->id + "' earliest finish " +
                                       std::to_string(ctx.pinnedEf[u]) + " exceeds pinned-successor deadline " +
                                       std::to_string(static_cast<std::int64_t>(lf));
                return ctx;
            }
            ctx.pinLs[u] = lf - static_cast<i128>(inst.dur[u]);
        }
    }

    // Pre-commit positive-duration pinned tasks onto timelines and verify pinned-only capacities.
    for (std::size_t u = 0; u < n; ++u) {
        if (!ctx.pinStart[u].has_value() || inst.dur[u] == 0)
            continue;
        std::int64_t s = *ctx.pinStart[u];
        std::int64_t f = ctx.pinnedEf[u];
        for (auto [r, req] : inst.taskRes[u])
            ctx.pinTimelines[r].addInterval(s, f, req);
    }
    for (std::size_t r = 0; r < R; ++r) {
        for (const auto& [t, usage] : ctx.pinTimelines[r].m) {
            if (usage > inst.resources[r].cap) {
                ctx.infeasibleReason = "pinned tasks exceed capacity of '" + inst.resources[r].name + "' (" +
                                       std::to_string(usage) + " > " + std::to_string(inst.resources[r].cap) +
                                       ") at time " + std::to_string(t);
                return ctx;
            }
        }
    }

    return ctx;
}

std::expected<void, std::string> verifyScheduleInvariants(const ScheduleInstance& inst, const PinContext& pins,
                                                          const ScheduleSolution& sol)
{
    const PlanGraph& g = *inst.g;
    const std::size_t n = g.n;
    if (sol.starts.size() != n || sol.ends.size() != n)
        return std::unexpected("internal error: schedule vector size mismatch");
    std::int64_t maxEnd = 0;
    std::vector<UsageTimeline> timelines(inst.resources.size());
    for (std::size_t u = 0; u < n; ++u) {
        if (sol.starts[u] < 0)
            return std::unexpected("internal error: negative start time for task '" + g.taskPtr[u]->id + "'");
        std::int64_t expectedEnd = 0;
        if (!checkedAdd(sol.starts[u], inst.dur[u], expectedEnd) || sol.ends[u] != expectedEnd)
            return std::unexpected("internal error: inconsistent end time for task '" + g.taskPtr[u]->id + "'");
        if (pins.hasPins && pins.pinStart[u].has_value() && sol.starts[u] != *pins.pinStart[u])
            return std::unexpected("internal error: pinned start violated for task '" + g.taskPtr[u]->id + "'");
        for (std::size_t p : g.preds[u]) {
            if (sol.ends[p] > sol.starts[u])
                return std::unexpected("internal error: precedence violated between '" + g.taskPtr[p]->id +
                                       "' and '" + g.taskPtr[u]->id + "'");
        }
        maxEnd = std::max(maxEnd, sol.ends[u]);
        if (inst.dur[u] > 0) {
            for (auto [r, req] : inst.taskRes[u])
                timelines[r].addInterval(sol.starts[u], sol.ends[u], req);
        }
    }
    if (sol.makespan != maxEnd)
        return std::unexpected("internal error: makespan mismatch");
    for (std::size_t r = 0; r < inst.resources.size(); ++r) {
        for (const auto& [t, usage] : timelines[r].m) {
            if (usage > inst.resources[r].cap)
                return std::unexpected("internal error: resource '" + inst.resources[r].name +
                                       "' overcommitted at time " + std::to_string(t));
        }
    }
    return {};
}

// Returns std::optional<ScheduleSolution> (nullopt if this priority rule violated a pinLf deadline),
// or unexpected on overflow/internal error.
std::expected<std::optional<ScheduleSolution>, std::string> runSerialSgs(const ScheduleInstance& inst,
                                                                         const PinContext& pins,
                                                                         std::span<const std::int64_t> priorityKey,
                                                                         bool ascendingKey)
{
    const PlanGraph& g = *inst.g;
    const std::size_t n = g.n;
    ScheduleSolution sol;
    sol.starts.assign(n, 0);
    sol.ends.assign(n, 0);

    std::vector<UsageTimeline> timelines = pins.hasPins ? pins.pinTimelines : std::vector<UsageTimeline>(inst.resources.size());
    std::vector<std::size_t> remPreds(n, 0);

    for (std::size_t v = 0; v < n; ++v) {
        if (pins.hasPins && pins.pinStart[v].has_value()) {
            sol.starts[v] = *pins.pinStart[v];
            sol.ends[v] = pins.pinnedEf[v];
            sol.makespan = std::max(sol.makespan, sol.ends[v]);
        }
    }

    auto cmp = [&](std::size_t a, std::size_t b) {
        // Zero-duration milestones close immediately before positive-duration tasks.
        bool za = (inst.dur[a] == 0);
        bool zb = (inst.dur[b] == 0);
        if (za != zb)
            return !za;
        if (priorityKey[a] != priorityKey[b])
            return ascendingKey ? (priorityKey[a] > priorityKey[b]) : (priorityKey[a] < priorityKey[b]);
        return a > b;
    };
    std::priority_queue<std::size_t, std::vector<std::size_t>, decltype(cmp)> pq(cmp);

    for (std::size_t v = 0; v < n; ++v) {
        if (pins.hasPins && pins.pinStart[v].has_value())
            continue;
        for (std::size_t p : g.preds[v]) {
            if (!pins.hasPins || !pins.pinStart[p].has_value())
                ++remPreds[v];
        }
        if (remPreds[v] == 0)
            pq.push(v);
    }

    while (!pq.empty()) {
        std::size_t u = pq.top();
        pq.pop();
        std::int64_t est = 0;
        for (std::size_t p : g.preds[u])
            est = std::max(est, sol.ends[p]);
        auto sExp = earliestFeasibleAll(inst, timelines, u, est);
        if (!sExp)
            return std::unexpected(sExp.error());
        std::int64_t s = *sExp;
        std::int64_t f = 0;
        if (!checkedAdd(s, inst.dur[u], f))
            return std::unexpected("integer overflow computing finish time for task '" + g.taskPtr[u]->id + "'");
        if (pins.hasPins && static_cast<i128>(f) > pins.pinLf[u])
            return std::optional<ScheduleSolution>{ std::nullopt };
        sol.starts[u] = s;
        sol.ends[u] = f;
        sol.makespan = std::max(sol.makespan, f);
        if (inst.dur[u] > 0) {
            for (auto [r, req] : inst.taskRes[u])
                timelines[r].addInterval(s, f, req);
        }
        for (std::size_t w : g.succs[u]) {
            if (pins.hasPins && pins.pinStart[w].has_value())
                continue;
            if (--remPreds[w] == 0)
                pq.push(w);
        }
    }
    return std::optional<ScheduleSolution>{ std::move(sol) };
}

std::expected<std::optional<ScheduleSolution>, std::string> runSgsBest(const ScheduleInstance& inst,
                                                                       const CpmResult& cpm, const PinContext& pins)
{
    const PlanGraph& g = *inst.g;
    const std::size_t n = g.n;

    // Rule 3: MTS (total successors), Rule 4: GRPW (dur + sum of successor durations).
    std::vector<std::int64_t> mts(n, 0);
    std::vector<std::int64_t> grpw(n, 0);
    if (n <= kAutoBitsetLimit) {
        const std::size_t words = (n + 63) / 64;
        std::vector<std::uint64_t> desc(n * words, 0);
        for (std::size_t i = n; i-- > 0;) {
            std::size_t u = g.topoOrder[i];
            std::uint64_t* du = desc.data() + u * words;
            for (std::size_t v : g.succs[u]) {
                du[v >> 6] |= (1ULL << (v & 63));
                const std::uint64_t* dv = desc.data() + v * words;
                for (std::size_t w = 0; w < words; ++w)
                    du[w] |= dv[w];
            }
            std::int64_t cnt = 0;
            i128 rpw = inst.dur[u];
            for (std::size_t w = 0; w < words; ++w) {
                std::uint64_t bits = du[w];
                cnt += static_cast<std::int64_t>(std::popcount(bits));
                while (bits) {
                    unsigned bit = static_cast<unsigned>(std::countr_zero(bits));
                    std::size_t target = (w << 6) + bit;
                    rpw += inst.dur[target];
                    bits &= (bits - 1);
                }
            }
            mts[u] = cnt;
            grpw[u] = (rpw > kI64Max) ? kI64Max : static_cast<std::int64_t>(rpw);
        }
    } else {
        for (std::size_t u = 0; u < n; ++u) {
            mts[u] = static_cast<std::int64_t>(g.succs[u].size());
            i128 rpw = inst.dur[u];
            for (std::size_t v : g.succs[u])
                rpw += inst.dur[v];
            grpw[u] = (rpw > kI64Max) ? kI64Max : static_cast<std::int64_t>(rpw);
        }
    }

    struct Rule {
        std::span<const std::int64_t> key;
        bool asc;
    };
    std::vector<Rule> rules = {
        { cpm.lf, true },
        { cpm.ls, true },
        { mts, false },
        { grpw, false },
    };

    // When pins exist, also prioritize by EDF (pinLf) and tightest pinned-deadline slack (pinLs - pinnedEs).
    std::vector<std::int64_t> edfKey;
    std::vector<std::int64_t> pinSlackKey;
    if (pins.hasPins) {
        edfKey.resize(n);
        pinSlackKey.resize(n);
        for (std::size_t u = 0; u < n; ++u) {
            edfKey[u] = (pins.pinLf[u] >= kI64Max) ? kI64Max : static_cast<std::int64_t>(pins.pinLf[u]);
            if (pins.pinLs[u] >= kI64Max) {
                pinSlackKey[u] = kI64Max;
            } else {
                i128 sl = pins.pinLs[u] - static_cast<i128>(pins.pinnedEs[u]);
                pinSlackKey[u] = (sl > kI64Max) ? kI64Max : (sl < kI64Min ? kI64Min : static_cast<std::int64_t>(sl));
            }
        }
        rules.push_back({ edfKey, true });
        rules.push_back({ pinSlackKey, true });
    }

    std::optional<ScheduleSolution> best;
    for (const Rule& r : rules) {
        auto cand = runSerialSgs(inst, pins, r.key, r.asc);
        if (!cand)
            return std::unexpected(cand.error());
        if (cand->has_value() && (!best || (*cand)->makespan < best->makespan))
            best = std::move(**cand);
    }
    return best;
}

struct ScheduleBnbOutcome {
    std::optional<ScheduleSolution> best;
    std::int64_t nodesVisited = 0;
    bool budgetHit = false;
    bool deadlineProvedInfeasible = false;
};

std::expected<ScheduleBnbOutcome, std::string> runExactScheduleBnb(const ScheduleInstance& inst, const CpmResult& cpm,
                                                                   const PinContext& pins,
                                                                   std::optional<ScheduleSolution> seed,
                                                                   std::optional<std::int64_t> deadline,
                                                                   std::int64_t maxNodes)
{
    const PlanGraph& g = *inst.g;
    const std::size_t n = g.n;
    const std::size_t R = inst.resources.size();

    // Precompute tail[u] = longest path duration from u to any sink (including dur[u]).
    std::vector<std::int64_t> tail(n, 0);
    for (std::size_t i = n; i-- > 0;) {
        std::size_t u = g.topoOrder[i];
        std::int64_t maxSucc = 0;
        for (std::size_t v : g.succs[u])
            maxSucc = std::max(maxSucc, tail[v]);
        if (!checkedAdd(inst.dur[u], maxSucc, tail[u]))
            return std::unexpected("integer overflow computing critical tail for task '" + g.taskPtr[u]->id + "'");
    }

    ScheduleBnbOutcome out;
    out.best = std::move(seed);

    std::vector<UsageTimeline> timelines = pins.hasPins ? pins.pinTimelines : std::vector<UsageTimeline>(R);
    std::vector<bool> scheduled(n, false);
    std::vector<std::size_t> remPreds(n, 0);
    std::vector<std::int64_t> curStart(n, 0);
    std::vector<std::int64_t> curEnd(n, 0);
    std::vector<std::int64_t> estBuf(n, 0);
    std::vector<std::size_t> schedList;
    schedList.reserve(n);

    std::size_t initSchedCount = 0;
    std::int64_t initMakespan = 0;
    for (std::size_t v = 0; v < n; ++v) {
        if (pins.hasPins && pins.pinStart[v].has_value()) {
            scheduled[v] = true;
            curStart[v] = *pins.pinStart[v];
            curEnd[v] = pins.pinnedEf[v];
            initMakespan = std::max(initMakespan, curEnd[v]);
            schedList.push_back(v);
            ++initSchedCount;
        }
    }
    for (std::size_t v = 0; v < n; ++v) {
        if (scheduled[v])
            continue;
        for (std::size_t p : g.preds[v]) {
            if (!scheduled[p])
                ++remPreds[v];
        }
    }

    std::optional<std::string> fatalError;

    // Admissible lower bound (precedence + pinLf feasibility + resource energy with occupied tail work).
    auto computeLowerBound = [&](std::int64_t curMakespan) -> i128 {
        i128 lb = curMakespan;
        for (std::size_t u : g.topoOrder) {
            if (scheduled[u])
                continue;
            std::int64_t e = 0;
            for (std::size_t p : g.preds[u]) {
                if (scheduled[p]) {
                    e = std::max(e, curEnd[p]);
                } else {
                    i128 pe = static_cast<i128>(estBuf[p]) + static_cast<i128>(inst.dur[p]);
                    if (pe > kI64Max)
                        e = kI64Max;
                    else
                        e = std::max(e, static_cast<std::int64_t>(pe));
                }
            }
            estBuf[u] = e;
            if (pins.hasPins && static_cast<i128>(e) + static_cast<i128>(inst.dur[u]) > pins.pinLf[u])
                return kPinInf;
            i128 cand = static_cast<i128>(e) + static_cast<i128>(tail[u]);
            if (cand > lb)
                lb = cand;
        }

        for (std::size_t r = 0; r < R; ++r) {
            std::int64_t tMin = kI64Max;
            i128 wRem = 0;
            for (std::size_t u = 0; u < n; ++u) {
                if (scheduled[u] || inst.dur[u] == 0)
                    continue;
                for (auto [resIdx, req] : inst.taskRes[u]) {
                    if (resIdx == r) {
                        tMin = std::min(tMin, estBuf[u]);
                        wRem += static_cast<i128>(inst.dur[u]) * static_cast<i128>(req);
                        break;
                    }
                }
            }
            if (wRem == 0)
                continue;
            i128 wOcc = 0;
            for (std::size_t v : schedList) {
                if (inst.dur[v] == 0 || curEnd[v] <= tMin)
                    continue;
                for (auto [resIdx, req] : inst.taskRes[v]) {
                    if (resIdx == r) {
                        std::int64_t overlapStart = std::max(curStart[v], tMin);
                        wOcc += static_cast<i128>(curEnd[v] - overlapStart) * static_cast<i128>(req);
                        break;
                    }
                }
            }
            std::uint64_t cap = static_cast<std::uint64_t>(inst.resources[r].cap);
            u128 num = static_cast<u128>(wRem) + static_cast<u128>(wOcc) + static_cast<u128>(cap - 1);
            i128 lbRes = static_cast<i128>(tMin) + static_cast<i128>(u128DivU64(num, cap));
            if (lbRes > lb)
                lb = lbRes;
        }
        return lb;
    };

    // Active-schedule Serial SGS DFS with proved non-decreasing (start, task) symmetry breaking.
    std::function<void(std::size_t, std::int64_t, std::int64_t, std::size_t)> dfs =
        [&](std::size_t schedCount, std::int64_t curMakespan, std::int64_t lastStart, std::size_t lastTask) {
            if (fatalError || out.budgetHit)
                return;
            if (out.nodesVisited >= maxNodes) {
                out.budgetHit = true;
                return;
            }
            ++out.nodesVisited;

            // Deterministically close all ready zero-duration milestones in topological order.
            std::vector<std::size_t> autoZeros;
            bool zeroInfeasible = false;
            bool progressed = true;
            while (progressed && !zeroInfeasible) {
                progressed = false;
                for (std::size_t u : g.topoOrder) {
                    if (!scheduled[u] && remPreds[u] == 0 && inst.dur[u] == 0) {
                        std::int64_t est = 0;
                        for (std::size_t p : g.preds[u])
                            est = std::max(est, curEnd[p]);
                        if (pins.hasPins && static_cast<i128>(est) > pins.pinLf[u]) {
                            zeroInfeasible = true;
                            break;
                        }
                        scheduled[u] = true;
                        curStart[u] = est;
                        curEnd[u] = est;
                        curMakespan = std::max(curMakespan, est);
                        ++schedCount;
                        autoZeros.push_back(u);
                        for (std::size_t w : g.succs[u]) {
                            if (!scheduled[w])
                                --remPreds[w];
                        }
                        progressed = true;
                    }
                }
            }

            auto undoZeros = [&]() {
                for (std::size_t i = autoZeros.size(); i-- > 0;) {
                    std::size_t u = autoZeros[i];
                    scheduled[u] = false;
                    for (std::size_t w : g.succs[u]) {
                        if (!scheduled[w])
                            ++remPreds[w];
                    }
                }
            };

            if (zeroInfeasible) {
                undoZeros();
                return;
            }

            if (schedCount == n) {
                if (!out.best || curMakespan < out.best->makespan) {
                    ScheduleSolution sol;
                    sol.makespan = curMakespan;
                    sol.starts = curStart;
                    sol.ends = curEnd;
                    out.best = std::move(sol);
                }
                undoZeros();
                return;
            }

            i128 lb = computeLowerBound(curMakespan);
            if (lb >= kPinInf) {
                undoZeros();
                return;
            }
            if (out.best && lb >= static_cast<i128>(out.best->makespan)) {
                undoZeros();
                return;
            }
            if (deadline && (!out.best || out.best->makespan > *deadline) && lb > static_cast<i128>(*deadline)) {
                undoZeros();
                return;
            }

            struct Cand {
                std::size_t u;
                std::int64_t s;
                std::int64_t f;
                std::int64_t pinLf;
                std::int64_t lf;
            };
            std::vector<Cand> cands;
            for (std::size_t u = 0; u < n; ++u) {
                if (scheduled[u] || remPreds[u] != 0)
                    continue;
                std::int64_t est = 0;
                for (std::size_t p : g.preds[u])
                    est = std::max(est, curEnd[p]);
                auto sExp = earliestFeasibleAll(inst, timelines, u, est);
                if (!sExp) {
                    fatalError = sExp.error();
                    undoZeros();
                    return;
                }
                std::int64_t s = *sExp;
                // Proved active-schedule symmetry breaking: every active schedule of unpinned tasks
                // against pre-committed pinned timelines is generated in non-decreasing (start, task) order.
                if (s < lastStart || (s == lastStart && lastTask != n && u < lastTask))
                    continue;
                std::int64_t f = 0;
                if (!checkedAdd(s, inst.dur[u], f)) {
                    fatalError = "integer overflow computing finish time for task '" + g.taskPtr[u]->id + "'";
                    undoZeros();
                    return;
                }
                if (pins.hasPins && static_cast<i128>(f) > pins.pinLf[u])
                    continue;
                if (out.best && f >= out.best->makespan)
                    continue;
                if (deadline && (!out.best || out.best->makespan > *deadline) && f > *deadline)
                    continue;
                std::int64_t candPinLf =
                    (pins.hasPins && pins.pinLf[u] < kI64Max) ? static_cast<std::int64_t>(pins.pinLf[u]) : kI64Max;
                cands.push_back({ u, s, f, candPinLf, cpm.lf[u] });
            }

            std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
                return std::tie(a.s, a.pinLf, a.lf, a.u) < std::tie(b.s, b.pinLf, b.lf, b.u);
            });

            for (const Cand& c : cands) {
                if (out.best && c.f >= out.best->makespan)
                    continue;
                scheduled[c.u] = true;
                curStart[c.u] = c.s;
                curEnd[c.u] = c.f;
                schedList.push_back(c.u);
                for (auto [r, req] : inst.taskRes[c.u])
                    timelines[r].addInterval(c.s, c.f, req);
                for (std::size_t w : g.succs[c.u]) {
                    if (!scheduled[w])
                        --remPreds[w];
                }

                dfs(schedCount + 1, std::max(curMakespan, c.f), c.s, c.u);

                for (std::size_t w : g.succs[c.u]) {
                    if (!scheduled[w])
                        ++remPreds[w];
                }
                for (auto [r, req] : inst.taskRes[c.u])
                    timelines[r].addInterval(c.s, c.f, -req);
                schedList.pop_back();
                scheduled[c.u] = false;

                if (fatalError || out.budgetHit)
                    break;
            }

            undoZeros();
        };

    dfs(initSchedCount, initMakespan, 0, n);
    if (fatalError)
        return std::unexpected(*fatalError);
    if (!out.budgetHit && deadline && (!out.best || out.best->makespan > *deadline))
        out.deadlineProvedInfeasible = true;
    return out;
}

struct ScheduleCoreResult {
    ScheduleInstance inst;
    PinContext pins;
    std::optional<std::int64_t> effWorkers;
    std::int64_t totalWork = 0;
    std::string status;
    std::string method;
    std::optional<std::string> infeasibleReason;
    std::optional<ScheduleSolution> sol;
    std::optional<std::int64_t> nodesVisited;
    std::vector<std::optional<std::int64_t>> workerOf;
    std::vector<std::size_t> order;
    double utilization = 0.0;
    std::optional<std::string> bottleneck;
};

// Fills inst.resources (workers first when given, then every lock and uses name in sorted order,
// with its plan.capacities value or 1) and inst.taskRes (what each task holds while it runs: one
// worker, each lock once, each uses amount). Tasks with holds[v] false hold nothing. Shared by
// schedule (holds: positive duration) and run (holds: has a command).
void fillResourceModel(ScheduleInstance& inst, const PlanDocument& doc, const PlanGraph& g,
                       std::optional<std::int64_t> workers, const std::vector<bool>& holds)
{
    const std::size_t n = g.n;
    inst.taskRes.assign(n, {});
    std::set<std::string> usedResNames;
    for (std::size_t v = 0; v < n; ++v) {
        for (const std::string& lk : g.taskPtr[v]->baseLocks())
            usedResNames.insert(lk);
        for (const auto& [rName, amt] : g.taskPtr[v]->baseUses())
            usedResNames.insert(rName);
    }
    if (workers) {
        inst.resources.push_back({ "workers", *workers, true });
        for (std::size_t v = 0; v < n; ++v) {
            if (holds[v])
                inst.taskRes[v].emplace_back(0, 1);
        }
    }
    std::unordered_map<std::string, std::size_t> resToIdx;
    for (const std::string& rName : usedResNames) {
        std::int64_t cap = 1;
        auto it = doc.capacities.find(rName);
        if (it != doc.capacities.end())
            cap = it->second;
        resToIdx.emplace(rName, inst.resources.size());
        inst.resources.push_back({ rName, cap, false });
    }
    for (std::size_t v = 0; v < n; ++v) {
        if (!holds[v])
            continue;
        for (const std::string& lk : g.taskPtr[v]->baseLocks())
            inst.taskRes[v].emplace_back(resToIdx.at(lk), 1);
        for (const auto& [rName, amt] : g.taskPtr[v]->baseUses())
            inst.taskRes[v].emplace_back(resToIdx.at(rName), amt);
    }
}

std::expected<ScheduleCoreResult, std::pair<int, std::string>> solveScheduleCore(
    const PlanDocument& doc, const PlanGraph& g, std::optional<std::int64_t> cliWorkers,
    std::optional<std::int64_t> deadline, std::span<const std::pair<std::string, std::int64_t>> rawPins,
    std::int64_t exactLimit, std::int64_t maxNodes)
{
    const std::size_t n = g.n;
    ScheduleCoreResult res;
    res.effWorkers = cliWorkers ? cliWorkers : doc.workers;

    ScheduleInstance& inst = res.inst;
    inst.g = &g;
    inst.dur.resize(n);
    inst.taskRes.resize(n);
    std::vector<bool> holds(n);
    for (std::size_t v = 0; v < n; ++v) {
        inst.dur[v] = g.taskPtr[v]->baseDuration();
        if (!checkedAdd(res.totalWork, inst.dur[v], res.totalWork))
            return std::unexpected(std::make_pair(1, "integer overflow computing totalWork"));
        holds[v] = inst.dur[v] > 0;
    }
    fillResourceModel(inst, doc, g, res.effWorkers, holds);
    inst.constrained = !inst.resources.empty();

    auto cpmExp = computeCpm(g, inst.dur);
    if (!cpmExp)
        return std::unexpected(std::make_pair(1, cpmExp.error()));
    const CpmResult& cpm = *cpmExp;

    auto pinExp = buildPinContext(inst, rawPins);
    if (!pinExp)
        return std::unexpected(pinExp.error());
    res.pins = std::move(*pinExp);

    if (res.pins.infeasibleReason) {
        res.method = "pin-check";
        res.status = "infeasible";
        res.infeasibleReason = *res.pins.infeasibleReason;
        return res;
    }

    if (n == 0 || !inst.constrained) {
        res.method = "cpm";
        ScheduleSolution sol;
        if (res.pins.hasPins) {
            sol.makespan = res.pins.pinnedCpmMakespan;
            sol.starts = res.pins.pinnedEs;
            sol.ends = res.pins.pinnedEf;
        } else {
            sol.makespan = cpm.makespan;
            sol.starts = cpm.es;
            sol.ends = cpm.ef;
        }
        res.sol = std::move(sol);
        if (deadline && res.sol->makespan > *deadline)
            res.status = "infeasible";
        else
            res.status = "optimal";
    } else {
        auto sgsExp = runSgsBest(inst, cpm, res.pins);
        if (!sgsExp)
            return std::unexpected(std::make_pair(1, sgsExp.error()));

        std::int64_t cpmLowerBound = res.pins.hasPins ? res.pins.pinnedCpmMakespan : cpm.makespan;

        if (static_cast<std::int64_t>(n) <= exactLimit) {
            auto bnbExp = runExactScheduleBnb(inst, cpm, res.pins, std::move(*sgsExp), deadline, maxNodes);
            if (!bnbExp)
                return std::unexpected(std::make_pair(1, bnbExp.error()));
            res.method = "exact-bnb";
            res.sol = std::move(bnbExp->best);
            res.nodesVisited = bnbExp->nodesVisited;
            if (!bnbExp->budgetHit) {
                if (!res.sol) {
                    res.status = "infeasible";
                    res.infeasibleReason = "no feasible schedule satisfies all pinned tasks and resource constraints";
                } else if (deadline && res.sol->makespan > *deadline) {
                    res.status = "infeasible";
                } else {
                    res.status = "optimal";
                }
            } else {
                if (!res.sol || (deadline && res.sol->makespan > *deadline))
                    res.status = "unknown";
                else
                    res.status = "feasible";
            }
        } else {
            res.method = "sgs-best";
            res.sol = std::move(*sgsExp);
            if (!res.sol) {
                if (deadline && cpmLowerBound > *deadline)
                    res.status = "infeasible";
                else
                    res.status = "unknown";
            } else if (deadline && res.sol->makespan > *deadline) {
                if (cpmLowerBound > *deadline)
                    res.status = "infeasible";
                else
                    res.status = "unknown";
            } else if (res.sol->makespan == cpmLowerBound) {
                res.status = "optimal";
            } else {
                res.status = "feasible";
            }
        }
    }

    if (res.sol) {
        auto inv = verifyScheduleInvariants(inst, res.pins, *res.sol);
        if (!inv)
            return std::unexpected(std::make_pair(1, inv.error()));

        res.workerOf.resize(n);
        res.order.resize(n);
        std::iota(res.order.begin(), res.order.end(), 0);
        std::sort(res.order.begin(), res.order.end(), [&](std::size_t a, std::size_t b) {
            return std::tie(res.sol->starts[a], res.sol->ends[a], a) <
                   std::tie(res.sol->starts[b], res.sol->ends[b], b);
        });

        if (res.effWorkers && *res.effWorkers > 0) {
            using Slot = std::pair<std::int64_t, std::int64_t>;
            std::priority_queue<Slot, std::vector<Slot>, std::greater<Slot>> busy;
            std::priority_queue<std::int64_t, std::vector<std::int64_t>, std::greater<std::int64_t>> freeSlots;
            std::int64_t nextNewSlot = 0;

            for (std::size_t v : res.order) {
                if (inst.dur[v] == 0)
                    continue;
                while (!busy.empty() && busy.top().first <= res.sol->starts[v]) {
                    freeSlots.push(busy.top().second);
                    busy.pop();
                }
                std::int64_t wIdx = 0;
                if (!freeSlots.empty()) {
                    wIdx = freeSlots.top();
                    freeSlots.pop();
                } else {
                    wIdx = nextNewSlot++;
                }
                res.workerOf[v] = wIdx;
                busy.emplace(res.sol->ends[v], wIdx);
            }
        }

        if (res.sol->makespan > 0) {
            double denom = static_cast<double>(res.sol->makespan) *
                           (res.effWorkers ? static_cast<double>(*res.effWorkers) : 1.0);
            res.utilization = static_cast<double>(res.totalWork) / denom;
        }

        if (inst.constrained && res.sol->makespan > 0 && !inst.resources.empty()) {
            double bestUtil = -1.0;
            for (std::size_t r = 0; r < inst.resources.size(); ++r) {
                i128 work = 0;
                for (std::size_t v = 0; v < n; ++v) {
                    for (auto [resIdx, req] : inst.taskRes[v]) {
                        if (resIdx == r) {
                            work += static_cast<i128>(inst.dur[v]) * static_cast<i128>(req);
                            break;
                        }
                    }
                }
                double u = i128ToDouble(work) /
                           (static_cast<double>(res.sol->makespan) * static_cast<double>(inst.resources[r].cap));
                if (u > bestUtil + 1e-12 || (std::abs(u - bestUtil) <= 1e-12 &&
                                             (!res.bottleneck || inst.resources[r].name < *res.bottleneck))) {
                    bestUtil = u;
                    res.bottleneck = inst.resources[r].name;
                }
            }
        }
    }

    return res;
}

int cmdSchedule(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::optional<std::int64_t> cliWorkers;
    std::optional<std::int64_t> deadline;
    std::vector<std::pair<std::string, std::int64_t>> rawPins;
    std::int64_t exactLimit = 24;
    std::int64_t maxNodes = 200000;
    std::int64_t width = 60;
    std::vector<std::string> reachIds;
    std::optional<std::string> groupFilter;
    bool flagText = false;
    bool flagMermaid = false;
    std::optional<std::string_view> fileArg;
    bool endOfFlags = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out,
                    "usage: forge plan schedule [-j|--jobs N] [--pin <id>:<start>...] [--deadline T]\n"
                    "                           [--exact-limit N] [--max-nodes N] [--reach <id>...]\n"
                    "                           [--group <name>] [--width N] [--text|--mermaid]\n"
                    "                           [file|-]\n"
                    "Schedule tasks subject to precedence, worker concurrency (-j), pinned starts\n"
                    "(--pin), exclusive locks, and renewable capacities.\n");
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            std::string_view val;
            std::string ferr;
            if (a == "-j") {
                if (i + 1 >= args.size()) {
                    say(err, "forge plan schedule: missing value for -j\n");
                    return 2;
                }
                auto w = parseCliInt64(args[++i], "-j", 1);
                if (!w) {
                    say(err, "forge plan schedule: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (a.size() > 2 && a.starts_with("-j")) {
                auto w = parseCliInt64(a.substr(2), "-j", 1);
                if (!w) {
                    say(err, "forge plan schedule: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (matchFlagValue(args, i, "--jobs", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan schedule: " + ferr + "\n");
                    return 2;
                }
                auto w = parseCliInt64(val, "--jobs", 1);
                if (!w) {
                    say(err, "forge plan schedule: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (matchFlagValue(args, i, "--pin", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan schedule: " + ferr + "\n");
                    return 2;
                }
                auto p = parsePinSpec(val);
                if (!p) {
                    say(err, "forge plan schedule: " + p.error() + "\n");
                    return 2;
                }
                rawPins.push_back(std::move(*p));
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--deadline", 0, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan schedule: " + ferr + "\n");
                    return 2;
                }
                deadline = parsed;
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--exact-limit", 0, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan schedule: " + ferr + "\n");
                    return 2;
                }
                exactLimit = parsed;
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--max-nodes", 1, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan schedule: " + ferr + "\n");
                    return 2;
                }
                maxNodes = parsed;
            } else if (matchFlagValue(args, i, "--width", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan schedule: " + ferr + "\n");
                    return 2;
                }
                auto w = parseCliInt64(val, "--width", 10);
                if (!w || *w > 240) {
                    say(err, "forge plan schedule: --width must be in 10..240\n");
                    return 2;
                }
                width = *w;
            } else if (matchFlagValue(args, i, "--reach", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan schedule: " + ferr + "\n");
                    return 2;
                }
                reachIds.emplace_back(val);
            } else if (matchFlagValue(args, i, "--group", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan schedule: " + ferr + "\n");
                    return 2;
                }
                groupFilter = std::string(val);
            } else if (a == "--text") {
                flagText = true;
            } else if (a == "--mermaid") {
                flagMermaid = true;
            } else if (auto retired = retiredOption("plan schedule", a)) {
                say(err, "forge plan schedule: " + *retired + "\n");
                return 2;
            } else {
                say(err, "forge plan schedule: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        if (fileArg) {
            say(err, "forge plan schedule: unexpected extra argument '" + std::string(a) + "'\n");
            return 2;
        }
        fileArg = a;
    }

    if (flagText && flagMermaid) {
        say(err, "forge plan schedule: --text and --mermaid are mutually exclusive\n");
        return 2;
    }

    auto loaded = loadValidatedPlan(fileArg, io, true, reachIds);
    if (!loaded) {
        say(err, loaded.error().second);
        return loaded.error().first;
    }
    const PlanDocument& doc = loaded->doc;
    const PlanGraph& g = loaded->graph;
    const std::size_t n = g.n;

    auto coreExp = solveScheduleCore(doc, g, cliWorkers, deadline, rawPins, exactLimit, maxNodes);
    if (!coreExp) {
        say(err, "forge plan schedule: " + coreExp.error().second + "\n");
        return coreExp.error().first;
    }
    const ScheduleCoreResult& res = *coreExp;

    auto matchesGroup = [&](std::size_t v) { return !groupFilter || g.taskPtr[v]->group == *groupFilter; };
    std::vector<std::pair<std::size_t, std::size_t>> extIn, extOut;
    if (groupFilter) {
        for (std::size_t u = 0; u < n; ++u) {
            for (std::size_t v : g.succs[u]) {
                bool uIn = matchesGroup(u);
                bool vIn = matchesGroup(v);
                if (!uIn && vIn)
                    extIn.emplace_back(u, v);
                else if (uIn && !vIn)
                    extOut.emplace_back(u, v);
            }
        }
    }

    int exitCode = (res.status == "optimal" || res.status == "feasible") ? 0 : 1;

    if (flagMermaid) {
        std::string m = "gantt\n  title Plan Schedule\n  dateFormat X\n  axisFormat %s\n";
        if (res.sol) {
            for (std::size_t v : res.order) {
                if (!matchesGroup(v))
                    continue;
                m += "  " + mermaidLabel(g.taskPtr[v]->id) + " : ";
                if (res.inst.dur[v] == 0)
                    m += "milestone, ";
                m += "t" + std::to_string(v) + ", " + std::to_string(res.sol->starts[v]) + ", " +
                     std::to_string(res.inst.dur[v]) + "s\n";
            }
        }
        say(out, m);
        return exitCode;
    }

    if (flagText) {
        std::ostringstream oss;
        oss << "status: " << res.status << ", method: " << res.method;
        if (res.sol)
            oss << ", makespan: " << res.sol->makespan;
        oss << ", totalWork: " << res.totalWork;
        if (res.effWorkers)
            oss << ", workers: " << *res.effWorkers;
        if (res.bottleneck)
            oss << ", bottleneck: " << *res.bottleneck;
        oss << "\n";
        if (res.infeasibleReason)
            oss << "reason: " << *res.infeasibleReason << "\n";
        if (res.sol) {
            std::size_t maxIdLen = 4;
            for (std::size_t v : res.order) {
                if (matchesGroup(v))
                    maxIdLen = std::max(maxIdLen, g.taskPtr[v]->id.size());
            }
            maxIdLen = std::min<std::size_t>(maxIdLen, 24);
            for (std::size_t v : res.order) {
                if (!matchesGroup(v))
                    continue;
                std::string id = g.taskPtr[v]->id;
                if (id.size() > maxIdLen)
                    id = id.substr(0, maxIdLen - 1) + "~";
                oss << id << std::string(maxIdLen - id.size() + 1, ' ') << "|";
                std::string bar(static_cast<std::size_t>(width), ' ');
                if (res.sol->makespan > 0) {
                    std::size_t c0 = static_cast<std::size_t>(
                        u128DivU64(static_cast<u128>(res.sol->starts[v]) * static_cast<u128>(width),
                                   static_cast<std::uint64_t>(res.sol->makespan)));
                    std::size_t c1 = static_cast<std::size_t>(
                        u128DivU64(static_cast<u128>(res.sol->ends[v]) * static_cast<u128>(width),
                                   static_cast<std::uint64_t>(res.sol->makespan)));
                    if (c0 >= static_cast<std::size_t>(width))
                        c0 = static_cast<std::size_t>(width - 1);
                    if (res.inst.dur[v] == 0) {
                        bar[c0] = '*';
                    } else {
                        if (c1 <= c0)
                            c1 = std::min<std::size_t>(c0 + 1, static_cast<std::size_t>(width));
                        for (std::size_t c = c0; c < c1; ++c)
                            bar[c] = '#';
                    }
                } else {
                    bar[0] = '*';
                }
                oss << bar << "| [" << res.sol->starts[v] << ", " << res.sol->ends[v] << ")";
                if (res.workerOf[v])
                    oss << " w" << *res.workerOf[v];
                if (res.pins.hasPins && res.pins.pinStart[v].has_value())
                    oss << " [pinned]";
                oss << "\n";
            }
        }
        say(out, oss.str());
        return exitCode;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("objectiveScope").string("resource-constrained");
    jw.key("status").string(res.status);
    jw.key("method").string(res.method);
    if (res.sol)
        jw.key("makespan").integer(res.sol->makespan);
    else
        jw.key("makespan").null();
    jw.key("totalWork").integer(res.totalWork);
    if (res.effWorkers)
        jw.key("workers").integer(*res.effWorkers);
    else
        jw.key("workers").null();
    jw.key("utilization").number(res.utilization, 4);
    if (res.bottleneck)
        jw.key("bottleneckResource").string(*res.bottleneck);
    else
        jw.key("bottleneckResource").null();
    if (deadline)
        jw.key("deadline").integer(*deadline);
    if (res.nodesVisited)
        jw.key("nodesVisited").integer(*res.nodesVisited);
    if (res.infeasibleReason)
        jw.key("infeasibleReason").string(*res.infeasibleReason);
    if (res.pins.hasPins) {
        jw.key("pinned").beginArray();
        for (std::size_t v = 0; v < n; ++v) {
            if (res.pins.pinStart[v].has_value()) {
                std::int64_t s = *res.pins.pinStart[v];
                std::int64_t f = s + res.inst.dur[v];
                jw.beginObject()
                    .key("id")
                    .string(g.taskPtr[v]->id)
                    .key("start")
                    .integer(s)
                    .key("end")
                    .integer(f)
                    .endObject();
            }
        }
        jw.endArray();
    }
    jw.key("entries").beginArray();
    if (res.sol) {
        for (std::size_t v : res.order) {
            if (!matchesGroup(v))
                continue;
            jw.beginObject();
            jw.key("id").string(g.taskPtr[v]->id);
            jw.key("start").integer(res.sol->starts[v]);
            jw.key("end").integer(res.sol->ends[v]);
            jw.key("duration").integer(res.inst.dur[v]);
            if (!g.taskPtr[v]->group.empty())
                jw.key("group").string(g.taskPtr[v]->group);
            if (res.workerOf[v])
                jw.key("worker").integer(*res.workerOf[v]);
            jw.endObject();
        }
    }
    jw.endArray();
    if (groupFilter)
        writeGroupExternalEdges(jw, g, *groupFilter, extIn, extOut);
    jw.endObject();
    say(out, jw.text() + "\n");
    return exitCode;
}

// --- 5.7 diff (Structural diff, CPM impact diff, and optional scheduled diff) ---

bool modesEqual(const std::vector<PlanMode>& a, const std::vector<PlanMode>& b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].name != b[i].name || a[i].duration != b[i].duration || a[i].cost != b[i].cost ||
            a[i].uses != b[i].uses)
            return false;
        std::set<std::string> la(a[i].locks.begin(), a[i].locks.end());
        std::set<std::string> lb(b[i].locks.begin(), b[i].locks.end());
        if (la != lb)
            return false;
    }
    return true;
}

int cmdDiff(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::optional<std::int64_t> cliWorkers;
    std::vector<std::pair<std::string, std::int64_t>> rawPins;
    bool flagSchedule = false;
    std::int64_t exactLimit = 24;
    std::int64_t maxNodes = 200000;
    bool flagText = false;
    std::vector<std::string_view> posArgs;
    bool endOfFlags = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out,
                    "usage: forge plan diff [-j|--jobs N] [--pin <id>:<start>...] [--schedule]\n"
                    "                       [--exact-limit N] [--max-nodes N] [--text]\n"
                    "                       <old-file|-> <new-file|->\n"
                    "Compare two plan files: structural diff, CPM impact, and optional constrained\n"
                    "schedule diff.\n");
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            std::string_view val;
            std::string ferr;
            if (a == "-j") {
                if (i + 1 >= args.size()) {
                    say(err, "forge plan diff: missing value for -j\n");
                    return 2;
                }
                auto w = parseCliInt64(args[++i], "-j", 1);
                if (!w) {
                    say(err, "forge plan diff: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (a.size() > 2 && a.starts_with("-j")) {
                auto w = parseCliInt64(a.substr(2), "-j", 1);
                if (!w) {
                    say(err, "forge plan diff: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (matchFlagValue(args, i, "--jobs", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan diff: " + ferr + "\n");
                    return 2;
                }
                auto w = parseCliInt64(val, "--jobs", 1);
                if (!w) {
                    say(err, "forge plan diff: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (matchFlagValue(args, i, "--pin", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan diff: " + ferr + "\n");
                    return 2;
                }
                auto p = parsePinSpec(val);
                if (!p) {
                    say(err, "forge plan diff: " + p.error() + "\n");
                    return 2;
                }
                rawPins.push_back(std::move(*p));
            } else if (a == "--schedule") {
                flagSchedule = true;
            } else if (matchFlagValue(args, i, "--exact-limit", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan diff: " + ferr + "\n");
                    return 2;
                }
                auto lim = parseCliInt64(val, "--exact-limit", 0);
                if (!lim) {
                    say(err, "forge plan diff: " + lim.error() + "\n");
                    return 2;
                }
                exactLimit = *lim;
            } else if (matchFlagValue(args, i, "--max-nodes", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan diff: " + ferr + "\n");
                    return 2;
                }
                auto lim = parseCliInt64(val, "--max-nodes", 1);
                if (!lim) {
                    say(err, "forge plan diff: " + lim.error() + "\n");
                    return 2;
                }
                maxNodes = *lim;
            } else if (a == "--text") {
                flagText = true;
            } else if (auto retired = retiredOption("plan diff", a)) {
                say(err, "forge plan diff: " + *retired + "\n");
                return 2;
            } else {
                say(err, "forge plan diff: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        posArgs.push_back(a);
    }

    if (posArgs.size() != 2) {
        say(err, "forge plan diff: expected two arguments <old-file|-> <new-file|->\n");
        return 2;
    }
    std::string_view oldArg = posArgs[0];
    std::string_view newArg = posArgs[1];
    if (oldArg == "-" && newArg == "-") {
        say(err, "forge plan diff: at most one input may be '-' (stdin)\n");
        return 2;
    }
    if ((oldArg == "-" || newArg == "-") && io.stdinIsTty && io.stdinIsTty()) {
        say(err, "forge plan diff: '-' requested stdin, but stdin is a terminal\n");
        return 2;
    }

    auto oldLoaded = loadValidatedPlan(oldArg, io, false);
    if (!oldLoaded) {
        say(err, oldLoaded.error().second);
        return oldLoaded.error().first;
    }
    auto newLoaded = loadValidatedPlan(newArg, io, false);
    if (!newLoaded) {
        say(err, newLoaded.error().second);
        return newLoaded.error().first;
    }

    const PlanDocument& oldDoc = oldLoaded->doc;
    const PlanGraph& oldG = oldLoaded->graph;
    const PlanDocument& newDoc = newLoaded->doc;
    const PlanGraph& newG = newLoaded->graph;
    const bool oldValid = oldG.isValidDag();
    const bool newValid = newG.isValidDag();

    const bool wantSchedule = flagSchedule || cliWorkers.has_value() || !rawPins.empty();
    if (wantSchedule && (!oldValid || !newValid)) {
        say(err, "forge plan diff: scheduled diff requires both plans to be valid acyclic graphs\n");
        return 1;
    }

    // --- Structural diff ---
    std::map<std::string, const PlanTask*> oldTasks, newTasks;
    for (const PlanTask& t : oldDoc.tasks)
        oldTasks.try_emplace(t.id, &t);
    for (const PlanTask& t : newDoc.tasks)
        newTasks.try_emplace(t.id, &t);

    std::vector<std::string> addedTasks, removedTasks;
    for (const auto& [id, ptr] : newTasks) {
        (void)ptr;
        if (!oldTasks.contains(id))
            addedTasks.push_back(id);
    }
    for (const auto& [id, ptr] : oldTasks) {
        (void)ptr;
        if (!newTasks.contains(id))
            removedTasks.push_back(id);
    }

    struct ModifiedTask {
        std::string id;
        std::vector<std::string> changes;
        std::optional<std::int64_t> oldDuration, newDuration;
        std::optional<std::int64_t> oldCost, newCost;
        std::optional<std::string> oldGroup, newGroup;
        std::vector<std::string> addedAfter, removedAfter;
        std::vector<std::string> addedLocks, removedLocks;
        bool modesChanged = false;
    };
    std::vector<ModifiedTask> modifiedTasks;

    for (const auto& [id, ot] : oldTasks) {
        auto nit = newTasks.find(id);
        if (nit == newTasks.end())
            continue;
        const PlanTask* nt = nit->second;
        ModifiedTask mt;
        mt.id = id;

        if (ot->hasModes != nt->hasModes || (ot->hasModes && !modesEqual(ot->modes, nt->modes))) {
            mt.modesChanged = true;
            mt.changes.push_back("modes");
        }
        if (!ot->hasModes && !nt->hasModes) {
            if (ot->duration != nt->duration) {
                mt.changes.push_back("duration");
                mt.oldDuration = ot->duration;
                mt.newDuration = nt->duration;
            }
            if (ot->cost != nt->cost) {
                mt.changes.push_back("cost");
                mt.oldCost = ot->cost;
                mt.newCost = nt->cost;
            }
            if (ot->hasMinDuration != nt->hasMinDuration ||
                (ot->hasMinDuration &&
                 (ot->minDuration != nt->minDuration || ot->crashCostPerUnit != nt->crashCostPerUnit))) {
                mt.changes.push_back("crashing");
            }
            std::set<std::string> oldL(ot->locks.begin(), ot->locks.end());
            std::set<std::string> newL(nt->locks.begin(), nt->locks.end());
            for (const std::string& lk : newL)
                if (!oldL.contains(lk))
                    mt.addedLocks.push_back(lk);
            for (const std::string& lk : oldL)
                if (!newL.contains(lk))
                    mt.removedLocks.push_back(lk);
            if (!mt.addedLocks.empty() || !mt.removedLocks.empty())
                mt.changes.push_back("locks");
            if (ot->uses != nt->uses)
                mt.changes.push_back("uses");
        }
        if (ot->group != nt->group) {
            mt.changes.push_back("group");
            mt.oldGroup = ot->group;
            mt.newGroup = nt->group;
        }
        std::set<std::string> oldA(ot->after.begin(), ot->after.end());
        std::set<std::string> newA(nt->after.begin(), nt->after.end());
        for (const std::string& a : newA)
            if (!oldA.contains(a))
                mt.addedAfter.push_back(a);
        for (const std::string& a : oldA)
            if (!newA.contains(a))
                mt.removedAfter.push_back(a);
        if (!mt.addedAfter.empty() || !mt.removedAfter.empty())
            mt.changes.push_back("after");

        if (!mt.changes.empty())
            modifiedTasks.push_back(std::move(mt));
    }

    std::set<std::pair<std::string, std::string>> oldEdgeSet, newEdgeSet;
    for (const PlanTask& t : oldDoc.tasks)
        for (const std::string& a : t.after)
            oldEdgeSet.emplace(a, t.id);
    for (const PlanTask& t : newDoc.tasks)
        for (const std::string& a : t.after)
            newEdgeSet.emplace(a, t.id);

    std::vector<EdgePair> addedEdges, removedEdges;
    for (const auto& [u, v] : newEdgeSet)
        if (!oldEdgeSet.contains({ u, v }))
            addedEdges.push_back({ u, v });
    for (const auto& [u, v] : oldEdgeSet)
        if (!newEdgeSet.contains({ u, v }))
            removedEdges.push_back({ u, v });

    // --- CPM impact diff (when both graphs are valid DAGs) ---
    struct StartShift {
        std::string id;
        std::int64_t oldEs = 0;
        std::int64_t newEs = 0;
        std::int64_t delta = 0;
    };
    struct SlackChange {
        std::string id;
        std::int64_t oldSlack = 0;
        std::int64_t newSlack = 0;
        std::int64_t delta = 0;
    };
    struct CpmDiff {
        std::int64_t oldMakespan = 0;
        std::int64_t newMakespan = 0;
        std::int64_t makespanDelta = 0;
        std::int64_t oldTotalCost = 0;
        std::int64_t newTotalCost = 0;
        std::int64_t costDelta = 0;
        std::vector<std::string> newlyCritical;
        std::vector<std::string> noLongerCritical;
        std::vector<StartShift> startShifts;
        std::vector<SlackChange> slackChanges;
        std::size_t churnCount = 0;
    };
    std::optional<CpmDiff> cpmDiff;

    if (oldValid && newValid) {
        std::vector<std::int64_t> oldDurs(oldG.n, 0), newDurs(newG.n, 0);
        CpmDiff cd;
        for (std::size_t v = 0; v < oldG.n; ++v) {
            oldDurs[v] = oldG.taskPtr[v]->baseDuration();
            if (!checkedAdd(cd.oldTotalCost, oldG.taskPtr[v]->baseCost(), cd.oldTotalCost)) {
                say(err, "forge plan diff: integer overflow summing old total cost\n");
                return 1;
            }
        }
        for (std::size_t v = 0; v < newG.n; ++v) {
            newDurs[v] = newG.taskPtr[v]->baseDuration();
            if (!checkedAdd(cd.newTotalCost, newG.taskPtr[v]->baseCost(), cd.newTotalCost)) {
                say(err, "forge plan diff: integer overflow summing new total cost\n");
                return 1;
            }
        }
        auto oldCpm = computeCpm(oldG, oldDurs);
        if (!oldCpm) {
            say(err, "forge plan diff: old plan: " + oldCpm.error() + "\n");
            return 1;
        }
        auto newCpm = computeCpm(newG, newDurs);
        if (!newCpm) {
            say(err, "forge plan diff: new plan: " + newCpm.error() + "\n");
            return 1;
        }
        cd.oldMakespan = oldCpm->makespan;
        cd.newMakespan = newCpm->makespan;
        if (!checkedSub(cd.newMakespan, cd.oldMakespan, cd.makespanDelta)) {
            say(err, "forge plan diff: integer overflow computing makespanDelta\n");
            return 1;
        }
        if (!checkedSub(cd.newTotalCost, cd.oldTotalCost, cd.costDelta)) {
            say(err, "forge plan diff: integer overflow computing costDelta\n");
            return 1;
        }

        for (std::size_t v = 0; v < newG.n; ++v) {
            if (!newCpm->critical[v])
                continue;
            const std::string& id = newG.taskPtr[v]->id;
            auto oit = oldG.idToCanon.find(id);
            if (oit == oldG.idToCanon.end() || !oldCpm->critical[oit->second])
                cd.newlyCritical.push_back(id);
        }
        for (std::size_t u = 0; u < oldG.n; ++u) {
            if (!oldCpm->critical[u])
                continue;
            const std::string& id = oldG.taskPtr[u]->id;
            auto nit = newG.idToCanon.find(id);
            if (nit == newG.idToCanon.end() || !newCpm->critical[nit->second])
                cd.noLongerCritical.push_back(id);
        }
        for (std::size_t u = 0; u < oldG.n; ++u) {
            const std::string& id = oldG.taskPtr[u]->id;
            auto nit = newG.idToCanon.find(id);
            if (nit == newG.idToCanon.end())
                continue;
            std::size_t v = nit->second;
            if (oldCpm->es[u] != newCpm->es[v]) {
                std::int64_t delta = 0;
                if (!checkedSub(newCpm->es[v], oldCpm->es[u], delta)) {
                    say(err, "forge plan diff: integer overflow computing start shift for '" + id + "'\n");
                    return 1;
                }
                cd.startShifts.push_back({ id, oldCpm->es[u], newCpm->es[v], delta });
            }
            if (oldCpm->slack[u] != newCpm->slack[v]) {
                std::int64_t delta = 0;
                if (!checkedSub(newCpm->slack[v], oldCpm->slack[u], delta)) {
                    say(err, "forge plan diff: integer overflow computing slack delta for '" + id + "'\n");
                    return 1;
                }
                cd.slackChanges.push_back({ id, oldCpm->slack[u], newCpm->slack[v], delta });
            }
        }
        cd.churnCount = addedTasks.size() + removedTasks.size() + cd.startShifts.size();
        cpmDiff = std::move(cd);
    }

    // --- Optional scheduled diff ---
    struct MovedTask {
        std::string id;
        std::int64_t oldStart = 0;
        std::int64_t newStart = 0;
        std::int64_t startDelta = 0;
        std::int64_t oldEnd = 0;
        std::int64_t newEnd = 0;
    };
    struct ScheduleDiff {
        std::string oldStatus;
        std::string newStatus;
        std::string oldMethod;
        std::string newMethod;
        std::optional<std::int64_t> oldMakespan;
        std::optional<std::int64_t> newMakespan;
        std::optional<std::int64_t> makespanDelta;
        std::optional<std::string> newInfeasibleReason;
        std::vector<MovedTask> movedTasks;
        std::size_t churnCount = 0;
        std::vector<std::tuple<std::string, std::int64_t, std::int64_t>> pinned;
    };
    std::optional<ScheduleDiff> schedDiff;

    if (wantSchedule) {
        std::vector<std::pair<std::string, std::int64_t>> noPins;
        auto oldSched = solveScheduleCore(oldDoc, oldG, cliWorkers, std::nullopt, noPins, exactLimit, maxNodes);
        if (!oldSched) {
            say(err, "forge plan diff: old schedule: " + oldSched.error().second + "\n");
            return oldSched.error().first;
        }
        auto newSched = solveScheduleCore(newDoc, newG, cliWorkers, std::nullopt, rawPins, exactLimit, maxNodes);
        if (!newSched) {
            say(err, "forge plan diff: new schedule: " + newSched.error().second + "\n");
            return newSched.error().first;
        }
        ScheduleDiff sd;
        sd.oldStatus = oldSched->status;
        sd.newStatus = newSched->status;
        sd.oldMethod = oldSched->method;
        sd.newMethod = newSched->method;
        if (oldSched->sol)
            sd.oldMakespan = oldSched->sol->makespan;
        if (newSched->sol)
            sd.newMakespan = newSched->sol->makespan;
        if (sd.oldMakespan && sd.newMakespan) {
            std::int64_t d = 0;
            if (!checkedSub(*sd.newMakespan, *sd.oldMakespan, d)) {
                say(err, "forge plan diff: integer overflow computing scheduled makespanDelta\n");
                return 1;
            }
            sd.makespanDelta = d;
        }
        sd.newInfeasibleReason = newSched->infeasibleReason;
        if (newSched->pins.hasPins) {
            for (std::size_t v = 0; v < newG.n; ++v) {
                if (newSched->pins.pinStart[v].has_value()) {
                    std::int64_t s = *newSched->pins.pinStart[v];
                    sd.pinned.emplace_back(newG.taskPtr[v]->id, s, s + newSched->inst.dur[v]);
                }
            }
        }
        if (oldSched->sol && newSched->sol) {
            for (std::size_t u = 0; u < oldG.n; ++u) {
                const std::string& id = oldG.taskPtr[u]->id;
                auto nit = newG.idToCanon.find(id);
                if (nit == newG.idToCanon.end())
                    continue;
                std::size_t v = nit->second;
                std::int64_t os = oldSched->sol->starts[u];
                std::int64_t oe = oldSched->sol->ends[u];
                std::int64_t ns = newSched->sol->starts[v];
                std::int64_t ne = newSched->sol->ends[v];
                if (os != ns || oe != ne) {
                    std::int64_t d = 0;
                    if (!checkedSub(ns, os, d)) {
                        say(err, "forge plan diff: integer overflow computing scheduled startDelta for '" + id + "'\n");
                        return 1;
                    }
                    sd.movedTasks.push_back({ id, os, ns, d, oe, ne });
                }
            }
        }
        sd.churnCount = addedTasks.size() + removedTasks.size() + sd.movedTasks.size();
        schedDiff = std::move(sd);
    }

    if (flagText) {
        std::ostringstream oss;
        oss << "oldValid: " << (oldValid ? "true" : "false") << ", newValid: " << (newValid ? "true" : "false")
            << "\n";
        oss << "tasks: +" << addedTasks.size() << " -" << removedTasks.size() << " ~" << modifiedTasks.size()
            << ", edges: +" << addedEdges.size() << " -" << removedEdges.size() << "\n";
        if (cpmDiff) {
            oss << "cpm: makespan " << cpmDiff->oldMakespan << " -> " << cpmDiff->newMakespan << " ("
                << (cpmDiff->makespanDelta >= 0 ? "+" : "") << cpmDiff->makespanDelta << "), cost "
                << cpmDiff->oldTotalCost << " -> " << cpmDiff->newTotalCost << " ("
                << (cpmDiff->costDelta >= 0 ? "+" : "") << cpmDiff->costDelta << "), churn " << cpmDiff->churnCount
                << "\n";
            if (!cpmDiff->newlyCritical.empty()) {
                oss << "newlyCritical:";
                for (const auto& id : cpmDiff->newlyCritical)
                    oss << " " << id;
                oss << "\n";
            }
            if (!cpmDiff->noLongerCritical.empty()) {
                oss << "noLongerCritical:";
                for (const auto& id : cpmDiff->noLongerCritical)
                    oss << " " << id;
                oss << "\n";
            }
        }
        if (schedDiff) {
            oss << "schedule: " << schedDiff->oldStatus << " -> " << schedDiff->newStatus;
            if (schedDiff->oldMakespan && schedDiff->newMakespan) {
                oss << ", makespan " << *schedDiff->oldMakespan << " -> " << *schedDiff->newMakespan << " ("
                    << (*schedDiff->makespanDelta >= 0 ? "+" : "") << *schedDiff->makespanDelta << ")";
            }
            oss << ", moved " << schedDiff->movedTasks.size() << ", churn " << schedDiff->churnCount << "\n";
        }
        say(out, oss.str());
        return 0;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("oldValid").boolean(oldValid);
    jw.key("newValid").boolean(newValid);

    jw.key("addedTasks").beginArray();
    for (const auto& id : addedTasks)
        jw.string(id);
    jw.endArray();

    jw.key("removedTasks").beginArray();
    for (const auto& id : removedTasks)
        jw.string(id);
    jw.endArray();

    jw.key("modifiedTasks").beginArray();
    for (const auto& mt : modifiedTasks) {
        jw.beginObject();
        jw.key("id").string(mt.id);
        jw.key("changes").beginArray();
        for (const auto& ch : mt.changes)
            jw.string(ch);
        jw.endArray();
        if (mt.oldDuration) {
            jw.key("oldDuration").integer(*mt.oldDuration);
            jw.key("newDuration").integer(*mt.newDuration);
        }
        if (mt.oldCost) {
            jw.key("oldCost").integer(*mt.oldCost);
            jw.key("newCost").integer(*mt.newCost);
        }
        if (mt.oldGroup) {
            jw.key("oldGroup").string(*mt.oldGroup);
            jw.key("newGroup").string(*mt.newGroup);
        }
        if (!mt.addedAfter.empty()) {
            jw.key("addedAfter").beginArray();
            for (const auto& a : mt.addedAfter)
                jw.string(a);
            jw.endArray();
        }
        if (!mt.removedAfter.empty()) {
            jw.key("removedAfter").beginArray();
            for (const auto& a : mt.removedAfter)
                jw.string(a);
            jw.endArray();
        }
        if (!mt.addedLocks.empty()) {
            jw.key("addedLocks").beginArray();
            for (const auto& lk : mt.addedLocks)
                jw.string(lk);
            jw.endArray();
        }
        if (!mt.removedLocks.empty()) {
            jw.key("removedLocks").beginArray();
            for (const auto& lk : mt.removedLocks)
                jw.string(lk);
            jw.endArray();
        }
        if (mt.modesChanged)
            jw.key("modesChanged").boolean(true);
        jw.endObject();
    }
    jw.endArray();

    jw.key("addedEdges").beginArray();
    for (const auto& e : addedEdges)
        jw.beginObject().key("from").string(e.from).key("to").string(e.to).endObject();
    jw.endArray();

    jw.key("removedEdges").beginArray();
    for (const auto& e : removedEdges)
        jw.beginObject().key("from").string(e.from).key("to").string(e.to).endObject();
    jw.endArray();

    if (cpmDiff) {
        jw.key("oldMakespan").integer(cpmDiff->oldMakespan);
        jw.key("newMakespan").integer(cpmDiff->newMakespan);
        jw.key("makespanDelta").integer(cpmDiff->makespanDelta);
        jw.key("oldTotalCost").integer(cpmDiff->oldTotalCost);
        jw.key("newTotalCost").integer(cpmDiff->newTotalCost);
        jw.key("costDelta").integer(cpmDiff->costDelta);

        jw.key("newlyCritical").beginArray();
        for (const auto& id : cpmDiff->newlyCritical)
            jw.string(id);
        jw.endArray();

        jw.key("noLongerCritical").beginArray();
        for (const auto& id : cpmDiff->noLongerCritical)
            jw.string(id);
        jw.endArray();

        jw.key("startShifts").beginArray();
        for (const auto& sh : cpmDiff->startShifts) {
            jw.beginObject()
                .key("id")
                .string(sh.id)
                .key("oldEs")
                .integer(sh.oldEs)
                .key("newEs")
                .integer(sh.newEs)
                .key("delta")
                .integer(sh.delta)
                .endObject();
        }
        jw.endArray();

        jw.key("slackChanges").beginArray();
        for (const auto& sc : cpmDiff->slackChanges) {
            jw.beginObject()
                .key("id")
                .string(sc.id)
                .key("oldSlack")
                .integer(sc.oldSlack)
                .key("newSlack")
                .integer(sc.newSlack)
                .key("delta")
                .integer(sc.delta)
                .endObject();
        }
        jw.endArray();

        jw.key("churnCount").integer(cpmDiff->churnCount);
    }

    if (schedDiff) {
        jw.key("scheduleDiff").beginObject();
        jw.key("oldStatus").string(schedDiff->oldStatus);
        jw.key("newStatus").string(schedDiff->newStatus);
        jw.key("oldMethod").string(schedDiff->oldMethod);
        jw.key("newMethod").string(schedDiff->newMethod);
        if (schedDiff->oldMakespan)
            jw.key("oldMakespan").integer(*schedDiff->oldMakespan);
        else
            jw.key("oldMakespan").null();
        if (schedDiff->newMakespan)
            jw.key("newMakespan").integer(*schedDiff->newMakespan);
        else
            jw.key("newMakespan").null();
        if (schedDiff->makespanDelta)
            jw.key("makespanDelta").integer(*schedDiff->makespanDelta);
        else
            jw.key("makespanDelta").null();
        if (schedDiff->newInfeasibleReason)
            jw.key("newInfeasibleReason").string(*schedDiff->newInfeasibleReason);
        if (!schedDiff->pinned.empty()) {
            jw.key("pinned").beginArray();
            for (const auto& [id, s, f] : schedDiff->pinned)
                jw.beginObject().key("id").string(id).key("start").integer(s).key("end").integer(f).endObject();
            jw.endArray();
        }
        jw.key("movedTasks").beginArray();
        for (const auto& mv : schedDiff->movedTasks) {
            jw.beginObject()
                .key("id")
                .string(mv.id)
                .key("oldStart")
                .integer(mv.oldStart)
                .key("newStart")
                .integer(mv.newStart)
                .key("startDelta")
                .integer(mv.startDelta)
                .key("oldEnd")
                .integer(mv.oldEnd)
                .key("newEnd")
                .integer(mv.newEnd)
                .endObject();
        }
        jw.endArray();
        jw.key("churnCount").integer(schedDiff->churnCount);
        jw.endObject();
    }

    jw.endObject();
    say(out, jw.text() + "\n");
    return 0;
}

// --- 5.6 optimize (Precedence-only discrete mode optimization: SP-Poset DP + DTCTP BnB) ---

struct OptMode {
    std::size_t origModeIdx = 0; // index into PlanTask::modes (0 if task has no modes)
    std::string name;
    std::int64_t duration = 0;
    std::int64_t cost = 0;
    std::optional<std::int64_t> crashedBy; // set when expanded from crashable task in mixed plans
};

struct DiscreteParetoPoint {
    std::int64_t makespan = 0;
    std::int64_t totalCost = 0;
    std::vector<std::size_t> chosenMode; // index into non-dominated modes[v]
};

struct SpNode {
    enum class Kind { Leaf,
                      Series,
                      Parallel };
    Kind kind = Kind::Leaf;
    std::size_t taskIdx = 0;
    std::size_t left = 0;
    std::size_t right = 0;
};

// Exact activity-on-node twin-and-chain Series-Parallel poset recognition on the Hasse diagram.
std::optional<std::pair<std::vector<SpNode>, std::size_t>> recognizeSpPoset(const PlanGraph& g)
{
    const std::size_t n = g.n;
    if (n == 0)
        return std::nullopt;
    if (n == 1) {
        std::vector<SpNode> nodes(1);
        nodes[0] = { SpNode::Kind::Leaf, 0, 0, 0 };
        return std::make_pair(std::move(nodes), std::size_t{ 0 });
    }

    // Build Hasse diagram by dropping redundant transitive edges.
    auto redundant = computeRedundantEdges(g);
    std::set<std::pair<std::size_t, std::size_t>> redSet(redundant.begin(), redundant.end());

    std::vector<SpNode> tree;
    tree.reserve(2 * n);
    std::vector<bool> active;
    active.reserve(2 * n);
    std::vector<std::vector<std::size_t>> preds;
    std::vector<std::vector<std::size_t>> succs;
    preds.reserve(2 * n);
    succs.reserve(2 * n);

    for (std::size_t v = 0; v < n; ++v) {
        tree.push_back({ SpNode::Kind::Leaf, v, 0, 0 });
        active.push_back(true);
        preds.emplace_back();
        succs.emplace_back();
    }
    for (std::size_t u = 0; u < n; ++u) {
        for (std::size_t v : g.succs[u]) {
            if (!redSet.contains({ u, v })) {
                succs[u].push_back(v);
                preds[v].push_back(u);
            }
        }
    }
    for (std::size_t v = 0; v < n; ++v) {
        std::sort(preds[v].begin(), preds[v].end());
        std::sort(succs[v].begin(), succs[v].end());
    }

    auto replaceInVec = [](std::vector<std::size_t>& vec, std::size_t oldId, std::size_t newId) {
        for (std::size_t& x : vec) {
            if (x == oldId)
                x = newId;
        }
        std::sort(vec.begin(), vec.end());
        vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
    };
    auto eraseFromVec = [](std::vector<std::size_t>& vec, std::size_t oldId) {
        vec.erase(std::remove(vec.begin(), vec.end(), oldId), vec.end());
    };

    std::size_t activeCount = n;
    while (activeCount > 1) {
        bool merged = false;

        // 1. Series chain merge: edge (u -> v) with succs[u] == {v} and preds[v] == {u}.
        for (std::size_t u = 0; u < tree.size(); ++u) {
            if (!active[u] || succs[u].size() != 1)
                continue;
            std::size_t v = succs[u][0];
            if (!active[v] || preds[v].size() != 1 || preds[v][0] != u)
                continue;

            std::size_t w = tree.size();
            tree.push_back({ SpNode::Kind::Series, 0, u, v });
            active.push_back(true);
            preds.push_back(preds[u]);
            succs.push_back(succs[v]);

            for (std::size_t p : preds[w])
                replaceInVec(succs[p], u, w);
            for (std::size_t s : succs[w])
                replaceInVec(preds[s], v, w);

            active[u] = false;
            active[v] = false;
            --activeCount;
            merged = true;
            break;
        }
        if (merged)
            continue;

        // 2. Parallel twin merge: group active nodes with identical (preds, succs).
        std::map<std::pair<std::vector<std::size_t>, std::vector<std::size_t>>, std::vector<std::size_t>> groups;
        for (std::size_t x = 0; x < tree.size(); ++x) {
            if (active[x])
                groups[{ preds[x], succs[x] }].push_back(x);
        }
        for (auto& [sig, members] : groups) {
            if (members.size() < 2)
                continue;
            std::size_t cur = members[0];
            for (std::size_t k = 1; k < members.size(); ++k) {
                std::size_t rhs = members[k];
                std::size_t w = tree.size();
                tree.push_back({ SpNode::Kind::Parallel, 0, cur, rhs });
                active.push_back(false);
                preds.emplace_back();
                succs.emplace_back();
                cur = w;
            }
            std::size_t w = cur;
            active[w] = true;
            preds[w] = sig.first;
            succs[w] = sig.second;
            for (std::size_t p : preds[w]) {
                for (std::size_t k = 1; k < members.size(); ++k)
                    eraseFromVec(succs[p], members[k]);
                replaceInVec(succs[p], members[0], w);
            }
            for (std::size_t s : succs[w]) {
                for (std::size_t k = 1; k < members.size(); ++k)
                    eraseFromVec(preds[s], members[k]);
                replaceInVec(preds[s], members[0], w);
            }
            for (std::size_t m : members)
                active[m] = false;
            activeCount -= (members.size() - 1);
            merged = true;
            break;
        }
        if (!merged)
            return std::nullopt;
    }

    for (std::size_t i = 0; i < tree.size(); ++i) {
        if (active[i])
            return std::make_pair(std::move(tree), i);
    }
    return std::nullopt;
}

struct SpDpResult {
    bool hitMaxStates = false;
    bool infeasible = false;
    bool overflow = false;
    std::int64_t makespan = 0;
    std::int64_t totalCost = 0;
    std::vector<std::size_t> chosenMode; // index into non-dominated modes[v]
    std::size_t totalPoints = 0;
    std::vector<DiscreteParetoPoint> paretoPoints;
};

SpDpResult solveSpDp(const std::vector<SpNode>& tree, std::size_t root,
                     const std::vector<std::vector<OptMode>>& modes, std::optional<std::int64_t> deadline,
                     std::optional<std::int64_t> budget, std::int64_t maxStates, bool paretoMode = false,
                     std::int64_t maxPoints = 100)
{
    struct State {
        i128 dur = 0;
        i128 cost = 0;
        std::size_t leftIdx = 0;
        std::size_t rightIdx = 0;
    };

    std::vector<std::vector<State>> dp(tree.size());
    SpDpResult res;

    for (std::size_t id = 0; id < tree.size(); ++id) {
        const SpNode& nd = tree[id];
        auto& out = dp[id];

        if (nd.kind == SpNode::Kind::Leaf) {
            const auto& ms = modes[nd.taskIdx];
            for (std::size_t k = 0; k < ms.size(); ++k) {
                if (deadline && ms[k].duration > *deadline)
                    continue;
                if (budget && ms[k].cost > *budget)
                    continue;
                out.push_back({ static_cast<i128>(ms[k].duration), static_cast<i128>(ms[k].cost), k, 0 });
            }
            if (out.empty()) {
                res.infeasible = true;
                return res;
            }
            if (static_cast<std::int64_t>(out.size()) > maxStates) {
                res.hitMaxStates = true;
                return res;
            }
        } else if (nd.kind == SpNode::Kind::Parallel) {
            const auto& A = dp[nd.left];
            const auto& B = dp[nd.right];
            if (A.empty() || B.empty()) {
                res.infeasible = true;
                return res;
            }
            std::size_t i = 0, j = 0;
            i128 dMin = std::max(A[0].dur, B[0].dur);
            while (i + 1 < A.size() && A[i + 1].dur <= dMin)
                ++i;
            while (j + 1 < B.size() && B[j + 1].dur <= dMin)
                ++j;
            auto emit = [&](const i128& d, std::size_t ii, std::size_t jj) -> bool {
                if (deadline && d > static_cast<i128>(*deadline))
                    return false;
                i128 c = A[ii].cost + B[jj].cost;
                if (budget && c > static_cast<i128>(*budget))
                    return true;
                if (out.empty() || c < out.back().cost) {
                    if (!out.empty() && out.back().dur == d)
                        out.back() = { d, c, ii, jj };
                    else
                        out.push_back({ d, c, ii, jj });
                }
                return true;
            };
            if (emit(dMin, i, j)) {
                while (i + 1 < A.size() || j + 1 < B.size()) {
                    bool hasA = (i + 1 < A.size());
                    bool hasB = (j + 1 < B.size());
                    i128 nextD = 0;
                    if (hasA && hasB)
                        nextD = std::min(A[i + 1].dur, B[j + 1].dur);
                    else if (hasA)
                        nextD = A[i + 1].dur;
                    else
                        nextD = B[j + 1].dur;
                    if (hasA && A[i + 1].dur == nextD)
                        ++i;
                    if (hasB && B[j + 1].dur == nextD)
                        ++j;
                    if (!emit(nextD, i, j))
                        break;
                    if (static_cast<std::int64_t>(out.size()) > maxStates) {
                        res.hitMaxStates = true;
                        return res;
                    }
                }
            }
            if (out.empty()) {
                res.infeasible = true;
                return res;
            }
            if (static_cast<std::int64_t>(out.size()) > maxStates) {
                res.hitMaxStates = true;
                return res;
            }
        } else {
            // Series: Minkowski sum + Pareto prune
            const auto& A = dp[nd.left];
            const auto& B = dp[nd.right];
            if (A.empty() || B.empty()) {
                res.infeasible = true;
                return res;
            }
            std::uint64_t rawCap = static_cast<std::uint64_t>(maxStates) * 16ULL + 64ULL;
            std::vector<State> cands;
            std::uint64_t estSize = static_cast<std::uint64_t>(A.size()) * static_cast<std::uint64_t>(B.size());
            if (estSize <= rawCap)
                cands.reserve(static_cast<std::size_t>(estSize));
            for (std::size_t i = 0; i < A.size(); ++i) {
                for (std::size_t j = 0; j < B.size(); ++j) {
                    i128 d = A[i].dur + B[j].dur;
                    if (deadline && d > static_cast<i128>(*deadline))
                        break; // B is sorted by ascending dur
                    i128 c = A[i].cost + B[j].cost;
                    if (budget && c > static_cast<i128>(*budget))
                        continue;
                    cands.push_back({ d, c, i, j });
                    if (cands.size() > rawCap) {
                        res.hitMaxStates = true;
                        return res;
                    }
                }
            }
            std::sort(cands.begin(), cands.end(), [](const State& x, const State& y) {
                return std::tie(x.dur, x.cost, x.leftIdx, x.rightIdx) < std::tie(y.dur, y.cost, y.leftIdx, y.rightIdx);
            });
            for (const State& st : cands) {
                if (out.empty() || st.cost < out.back().cost) {
                    out.push_back(st);
                    if (static_cast<std::int64_t>(out.size()) > maxStates) {
                        res.hitMaxStates = true;
                        return res;
                    }
                }
            }
            if (out.empty()) {
                res.infeasible = true;
                return res;
            }
        }
    }

    const auto& rootStates = dp[root];
    if (rootStates.empty()) {
        res.infeasible = true;
        return res;
    }

    auto backtrack = [&](std::size_t winIdx) -> std::vector<std::size_t> {
        std::vector<std::size_t> chosen(modes.size(), 0);
        std::vector<std::pair<std::size_t, std::size_t>> btStack;
        btStack.emplace_back(root, winIdx);
        while (!btStack.empty()) {
            auto [nodeId, stateIdx] = btStack.back();
            btStack.pop_back();
            const SpNode& nd = tree[nodeId];
            const State& st = dp[nodeId][stateIdx];
            if (nd.kind == SpNode::Kind::Leaf) {
                chosen[nd.taskIdx] = st.leftIdx;
            } else {
                btStack.emplace_back(nd.right, st.rightIdx);
                btStack.emplace_back(nd.left, st.leftIdx);
            }
        }
        return chosen;
    };

    if (paretoMode) {
        res.totalPoints = rootStates.size();
        std::size_t limitPts = std::min<std::size_t>(rootStates.size(), static_cast<std::size_t>(maxPoints));
        res.paretoPoints.reserve(limitPts);
        for (std::size_t idx = 0; idx < limitPts; ++idx) {
            const State& st = rootStates[idx];
            if (st.dur > kI64Max || st.cost > kI64Max) {
                res.overflow = true;
                return res;
            }
            res.paretoPoints.push_back(
                { static_cast<std::int64_t>(st.dur), static_cast<std::int64_t>(st.cost), backtrack(idx) });
        }
        return res;
    }

    // Deadline mode: last state has min cost (all have dur <= T). Budget mode: first state has min
    // makespan (all have cost <= B).
    std::size_t winIdx = deadline ? (rootStates.size() - 1) : 0;
    const State& win = rootStates[winIdx];
    if (win.dur > kI64Max || win.cost > kI64Max) {
        res.overflow = true;
        return res;
    }
    res.makespan = static_cast<std::int64_t>(win.dur);
    res.totalCost = static_cast<std::int64_t>(win.cost);
    res.chosenMode = backtrack(winIdx);
    return res;
}

struct DtcBnbResult {
    std::int64_t makespan = 0;
    std::int64_t totalCost = 0;
    std::vector<std::size_t> chosenMode;
    std::int64_t nodesVisited = 0;
    bool budgetHit = false;
    bool overflow = false;
};

DtcBnbResult solveDtcBnb(const PlanGraph& g, const std::vector<std::vector<OptMode>>& modes,
                         std::optional<std::int64_t> deadline, std::optional<std::int64_t> budget,
                         std::int64_t maxNodes)
{
    const std::size_t n = g.n;
    DtcBnbResult res;

    auto evalCpmMs = [&](const std::vector<std::int64_t>& durs, std::vector<i128>& esOut) -> i128 {
        esOut.assign(n, 0);
        i128 ms = 0;
        for (std::size_t u : g.topoOrder) {
            i128 e = 0;
            for (std::size_t p : g.preds[u]) {
                i128 pf = esOut[p] + static_cast<i128>(durs[p]);
                if (pf > e)
                    e = pf;
            }
            esOut[u] = e;
            i128 ef = e + static_cast<i128>(durs[u]);
            if (ef > ms)
                ms = ef;
        }
        return ms;
    };

    // Seed feasible incumbent (refined greedily while preserving feasibility, using i128 makespan).
    std::vector<std::size_t> bestMode(n, 0);
    std::vector<std::int64_t> seedDurs(n, 0);
    i128 bestCost128 = 0;
    std::vector<i128> esTmp(n, 0), lfTmp(n, 0);
    if (deadline) {
        for (std::size_t v = 0; v < n; ++v) {
            bestMode[v] = 0; // fastest
            seedDurs[v] = modes[v][0].duration;
            bestCost128 += modes[v][0].cost;
        }
        // Greedy relaxation: slow down tasks that save the most cost while keeping makespan <= T.
        std::vector<std::size_t> order(n);
        std::iota(order.begin(), order.end(), 0);
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            std::int64_t saveA = modes[a][0].cost - modes[a].back().cost;
            std::int64_t saveB = modes[b][0].cost - modes[b].back().cost;
            return std::tie(saveB, a) < std::tie(saveA, b);
        });
        for (std::size_t v : order) {
            for (std::size_t m = modes[v].size(); m-- > 1;) {
                std::int64_t savedDur = seedDurs[v];
                seedDurs[v] = modes[v][m].duration;
                i128 ms = evalCpmMs(seedDurs, esTmp);
                if (ms <= static_cast<i128>(*deadline)) {
                    bestCost128 -= modes[v][bestMode[v]].cost;
                    bestCost128 += modes[v][m].cost;
                    bestMode[v] = m;
                    break;
                }
                seedDurs[v] = savedDur;
            }
        }
    } else {
        for (std::size_t v = 0; v < n; ++v) {
            bestMode[v] = modes[v].size() - 1; // cheapest
            seedDurs[v] = modes[v].back().duration;
            bestCost128 += modes[v].back().cost;
        }
        // Greedy critical-task speedup within budget (i128 CPM so overflowing seeds still optimize
        // cleanly).
        bool improved = true;
        while (improved) {
            improved = false;
            i128 curMs = evalCpmMs(seedDurs, esTmp);
            for (std::size_t i = n; i-- > 0;) {
                std::size_t u = g.topoOrder[i];
                i128 bestLf = curMs;
                for (std::size_t w : g.succs[u]) {
                    i128 lsW = lfTmp[w] - static_cast<i128>(seedDurs[w]);
                    if (lsW < bestLf)
                        bestLf = lsW;
                }
                lfTmp[u] = bestLf;
            }
            std::size_t bestV = n;
            std::size_t bestM = 0;
            i128 bestNewMs = curMs;
            i128 bestNewCost = bestCost128;
            for (std::size_t v = 0; v < n; ++v) {
                bool isCrit = (lfTmp[v] - static_cast<i128>(seedDurs[v]) == esTmp[v]);
                if (!isCrit || bestMode[v] == 0)
                    continue;
                for (std::size_t m = 0; m < bestMode[v]; ++m) {
                    i128 candCost = bestCost128 - modes[v][bestMode[v]].cost + modes[v][m].cost;
                    if (candCost > static_cast<i128>(*budget))
                        continue;
                    std::int64_t savedDur = seedDurs[v];
                    seedDurs[v] = modes[v][m].duration;
                    std::vector<i128> esCand;
                    i128 candMs = evalCpmMs(seedDurs, esCand);
                    seedDurs[v] = savedDur;
                    if (candMs < bestNewMs || (candMs == bestNewMs && candCost < bestNewCost)) {
                        bestNewMs = candMs;
                        bestNewCost = candCost;
                        bestV = v;
                        bestM = m;
                    }
                }
            }
            if (bestV != n && bestNewMs < curMs) {
                bestCost128 = bestNewCost;
                bestMode[bestV] = bestM;
                seedDurs[bestV] = modes[bestV][bestM].duration;
                improved = true;
            }
        }
    }

    i128 bestMs = evalCpmMs(seedDurs, esTmp);

    std::vector<std::size_t> multiTasks;
    for (std::size_t v = 0; v < n; ++v) {
        if (modes[v].size() > 1)
            multiTasks.push_back(v);
    }
    // Branch on highest cost-spread tasks first for stronger pruning near root.
    std::sort(multiTasks.begin(), multiTasks.end(), [&](std::size_t a, std::size_t b) {
        std::int64_t spA = modes[a][0].cost - modes[a].back().cost;
        std::int64_t spB = modes[b][0].cost - modes[b].back().cost;
        return std::tie(spB, a) < std::tie(spA, b);
    });

    std::vector<bool> assigned(n, false);
    std::vector<std::size_t> curMode(n, 0);
    std::vector<std::int64_t> effDur(n, 0);
    i128 fixedCost = 0;
    for (std::size_t v = 0; v < n; ++v) {
        if (modes[v].size() == 1) {
            assigned[v] = true;
            curMode[v] = 0;
            effDur[v] = modes[v][0].duration;
            fixedCost += modes[v][0].cost;
        } else {
            effDur[v] = modes[v][0].duration;
        }
    }

    std::vector<i128> suffixMinCost(multiTasks.size() + 1, 0);
    for (std::size_t i = multiTasks.size(); i-- > 0;)
        suffixMinCost[i] = suffixMinCost[i + 1] + static_cast<i128>(modes[multiTasks[i]].back().cost);

    std::vector<i128> es(n, 0), lf(n, 0);
    std::vector<std::int64_t> lbDurs(n, 0);

    // Iterative branch-and-bound stack (avoids call-stack overflow when V > 4096).
    struct BnbFrame {
        std::size_t depth = 0;
        i128 committedCost = 0;
        std::vector<std::size_t> candModes;
        std::size_t nextCand = 0;
        bool initialized = false;
        bool assignedHere = false;
    };
    std::vector<BnbFrame> frames;
    frames.reserve(multiTasks.size() + 1);
    frames.push_back({ 0, fixedCost, {}, 0, false, false });

    while (!frames.empty()) {
        BnbFrame& f = frames.back();
        if (!f.initialized) {
            f.initialized = true;
            if (res.nodesVisited >= maxNodes) {
                res.budgetHit = true;
                break;
            }
            ++res.nodesVisited;

            if (f.depth == multiTasks.size()) {
                i128 ms = evalCpmMs(effDur, es);
                if (deadline) {
                    if (ms <= static_cast<i128>(*deadline) &&
                        (f.committedCost < bestCost128 || (f.committedCost == bestCost128 && ms < bestMs))) {
                        bestCost128 = f.committedCost;
                        bestMs = ms;
                        bestMode = curMode;
                    }
                } else {
                    if (f.committedCost <= static_cast<i128>(*budget) &&
                        (ms < bestMs || (ms == bestMs && f.committedCost < bestCost128))) {
                        bestMs = ms;
                        bestCost128 = f.committedCost;
                        bestMode = curMode;
                    }
                }
                frames.pop_back();
                continue;
            }

            if (deadline) {
                if (f.committedCost + suffixMinCost[f.depth] >= bestCost128) {
                    frames.pop_back();
                    continue;
                }
                i128 minMs = evalCpmMs(effDur, es);
                if (minMs > static_cast<i128>(*deadline)) {
                    frames.pop_back();
                    continue;
                }
                for (std::size_t i = n; i-- > 0;) {
                    std::size_t u = g.topoOrder[i];
                    i128 bestLf = static_cast<i128>(*deadline);
                    for (std::size_t w : g.succs[u]) {
                        i128 lsW = lf[w] - static_cast<i128>(effDur[w]);
                        if (lsW < bestLf)
                            bestLf = lsW;
                    }
                    lf[u] = bestLf;
                }
                i128 lbCost = f.committedCost;
                bool pruned = false;
                for (std::size_t k = f.depth; k < multiTasks.size(); ++k) {
                    std::size_t v = multiTasks[k];
                    i128 maxDur = lf[v] - es[v];
                    std::size_t cheapestSurv = 0;
                    for (std::size_t m = modes[v].size(); m-- > 0;) {
                        if (static_cast<i128>(modes[v][m].duration) <= maxDur) {
                            cheapestSurv = m;
                            break;
                        }
                    }
                    lbCost += modes[v][cheapestSurv].cost;
                    if (lbCost >= bestCost128) {
                        pruned = true;
                        break;
                    }
                }
                if (pruned) {
                    frames.pop_back();
                    continue;
                }
                std::size_t u = multiTasks[f.depth];
                i128 maxDurU = lf[u] - es[u];
                for (std::size_t m = modes[u].size(); m-- > 0;) {
                    if (static_cast<i128>(modes[u][m].duration) <= maxDurU)
                        f.candModes.push_back(m);
                }
            } else {
                i128 minTotalCost = f.committedCost + suffixMinCost[f.depth];
                if (minTotalCost > static_cast<i128>(*budget)) {
                    frames.pop_back();
                    continue;
                }
                i128 remBudget = static_cast<i128>(*budget) - minTotalCost;
                for (std::size_t v = 0; v < n; ++v) {
                    if (assigned[v]) {
                        lbDurs[v] = effDur[v];
                    } else {
                        i128 maxAllowCost = static_cast<i128>(modes[v].back().cost) + remBudget;
                        std::int64_t dBest = modes[v].back().duration;
                        for (const OptMode& om : modes[v]) {
                            if (static_cast<i128>(om.cost) <= maxAllowCost) {
                                dBest = om.duration;
                                break;
                            }
                        }
                        lbDurs[v] = dBest;
                    }
                }
                i128 lbMs = evalCpmMs(lbDurs, es);
                if (lbMs >= bestMs) {
                    frames.pop_back();
                    continue;
                }
                std::size_t u = multiTasks[f.depth];
                i128 maxCostU = static_cast<i128>(modes[u].back().cost) + remBudget;
                for (std::size_t m = 0; m < modes[u].size(); ++m) {
                    if (static_cast<i128>(modes[u][m].cost) <= maxCostU)
                        f.candModes.push_back(m);
                }
            }
        }

        std::size_t u = multiTasks[f.depth];
        if (f.nextCand < f.candModes.size()) {
            std::size_t m = f.candModes[f.nextCand++];
            assigned[u] = true;
            curMode[u] = m;
            effDur[u] = modes[u][m].duration;
            f.assignedHere = true;
            std::size_t nextDepth = f.depth + 1;
            i128 nextCost = f.committedCost + modes[u][m].cost;
            frames.push_back({ nextDepth, nextCost, {}, 0, false, false });
        } else {
            if (f.assignedHere) {
                assigned[u] = false;
                effDur[u] = modes[u][0].duration;
            }
            frames.pop_back();
        }
    }

    if (bestCost128 > kI64Max || bestMs > kI64Max) {
        res.overflow = true;
        return res;
    }
    res.makespan = static_cast<std::int64_t>(bestMs);
    res.totalCost = static_cast<std::int64_t>(bestCost128);
    res.chosenMode = std::move(bestMode);
    return res;
}

struct DtcParetoBnbResult {
    std::vector<DiscreteParetoPoint> points;
    std::size_t totalPoints = 0;
    std::int64_t nodesVisited = 0;
    bool budgetHit = false;
    bool overflow = false;
};

DtcParetoBnbResult solveDtcBnbPareto(const PlanGraph& g, const std::vector<std::vector<OptMode>>& modes,
                                     std::optional<std::int64_t> deadline, std::optional<std::int64_t> budget,
                                     std::int64_t maxNodes, std::int64_t maxPoints)
{
    const std::size_t n = g.n;
    DtcParetoBnbResult res;

    auto evalCpmMs = [&](const std::vector<std::int64_t>& durs, std::vector<i128>& esOut) -> i128 {
        esOut.assign(n, 0);
        i128 ms = 0;
        for (std::size_t u : g.topoOrder) {
            i128 e = 0;
            for (std::size_t p : g.preds[u]) {
                i128 pf = esOut[p] + static_cast<i128>(durs[p]);
                if (pf > e)
                    e = pf;
            }
            esOut[u] = e;
            i128 ef = e + static_cast<i128>(durs[u]);
            if (ef > ms)
                ms = ef;
        }
        return ms;
    };

    // MSVC STL's vector::insert helper needs explicit alignment for Clang's __int128.
    struct alignas(i128) ArchiveEntry {
        i128 makespan = 0;
        i128 cost = 0;
        std::vector<std::size_t> chosenMode;
    };
    std::vector<ArchiveEntry> archive;

    auto isDominated = [&](const i128& ms, const i128& cost) -> bool {
        if (deadline && ms > static_cast<i128>(*deadline))
            return true;
        if (budget && cost > static_cast<i128>(*budget))
            return true;
        // archive is sorted by strictly increasing makespan, strictly decreasing cost.
        auto it = std::upper_bound(archive.begin(), archive.end(), ms,
                                   [](const i128& val, const ArchiveEntry& e) { return val < e.makespan; });
        if (it != archive.begin()) {
            const ArchiveEntry& prev = *std::prev(it);
            if (prev.cost <= cost)
                return true;
        }
        return false;
    };

    auto insertArchive = [&](const i128& ms, const i128& cost, const std::vector<std::size_t>& assign) {
        if (isDominated(ms, cost))
            return;
        auto it = std::lower_bound(archive.begin(), archive.end(), ms,
                                   [](const ArchiveEntry& e, const i128& val) { return e.makespan < val; });
        auto eraseEnd = it;
        while (eraseEnd != archive.end() && eraseEnd->cost >= cost)
            ++eraseEnd;
        it = archive.erase(it, eraseEnd);
        archive.insert(it, ArchiveEntry{ ms, cost, assign });
    };

    // Seed archive with all-fastest and all-cheapest (when feasible under optional filters).
    {
        std::vector<std::size_t> fastM(n, 0), cheapM(n, 0);
        std::vector<std::int64_t> fastD(n, 0), cheapD(n, 0);
        i128 fastC = 0, cheapC = 0;
        for (std::size_t v = 0; v < n; ++v) {
            fastM[v] = 0;
            fastD[v] = modes[v][0].duration;
            fastC += modes[v][0].cost;
            cheapM[v] = modes[v].size() - 1;
            cheapD[v] = modes[v].back().duration;
            cheapC += modes[v].back().cost;
        }
        std::vector<i128> esTmp;
        insertArchive(evalCpmMs(fastD, esTmp), fastC, fastM);
        insertArchive(evalCpmMs(cheapD, esTmp), cheapC, cheapM);
    }

    std::vector<std::size_t> multiTasks;
    for (std::size_t v = 0; v < n; ++v) {
        if (modes[v].size() > 1)
            multiTasks.push_back(v);
    }
    std::sort(multiTasks.begin(), multiTasks.end(), [&](std::size_t a, std::size_t b) {
        std::int64_t spA = modes[a][0].cost - modes[a].back().cost;
        std::int64_t spB = modes[b][0].cost - modes[b].back().cost;
        return std::tie(spB, a) < std::tie(spA, b);
    });

    std::vector<bool> assigned(n, false);
    std::vector<std::size_t> curMode(n, 0);
    std::vector<std::int64_t> effDur(n, 0);
    i128 fixedCost = 0;
    for (std::size_t v = 0; v < n; ++v) {
        if (modes[v].size() == 1) {
            assigned[v] = true;
            curMode[v] = 0;
            effDur[v] = modes[v][0].duration;
            fixedCost += modes[v][0].cost;
        } else {
            effDur[v] = modes[v][0].duration;
        }
    }

    std::vector<i128> suffixMinCost(multiTasks.size() + 1, 0);
    for (std::size_t i = multiTasks.size(); i-- > 0;)
        suffixMinCost[i] = suffixMinCost[i + 1] + static_cast<i128>(modes[multiTasks[i]].back().cost);

    std::vector<i128> es(n, 0), lf(n, 0);
    std::vector<std::int64_t> lbDurs(n, 0);

    struct BnbFrame {
        std::size_t depth = 0;
        i128 committedCost = 0;
        std::vector<std::size_t> candModes;
        std::size_t nextCand = 0;
        bool initialized = false;
        bool assignedHere = false;
    };
    std::vector<BnbFrame> frames;
    frames.reserve(multiTasks.size() + 1);
    frames.push_back({ 0, fixedCost, {}, 0, false, false });

    while (!frames.empty()) {
        BnbFrame& f = frames.back();
        if (!f.initialized) {
            f.initialized = true;
            if (res.nodesVisited >= maxNodes) {
                res.budgetHit = true;
                break;
            }
            ++res.nodesVisited;

            if (f.depth == multiTasks.size()) {
                i128 ms = evalCpmMs(effDur, es);
                insertArchive(ms, f.committedCost, curMode);
                frames.pop_back();
                continue;
            }

            i128 lbCost = f.committedCost + suffixMinCost[f.depth];
            if (budget && lbCost > static_cast<i128>(*budget)) {
                frames.pop_back();
                continue;
            }

            i128 lbMs = 0;
            if (budget) {
                i128 remBudget = static_cast<i128>(*budget) - lbCost;
                for (std::size_t v = 0; v < n; ++v) {
                    if (assigned[v]) {
                        lbDurs[v] = effDur[v];
                    } else {
                        i128 maxAllowCost = static_cast<i128>(modes[v].back().cost) + remBudget;
                        std::int64_t dBest = modes[v].back().duration;
                        for (const OptMode& om : modes[v]) {
                            if (static_cast<i128>(om.cost) <= maxAllowCost) {
                                dBest = om.duration;
                                break;
                            }
                        }
                        lbDurs[v] = dBest;
                    }
                }
                lbMs = evalCpmMs(lbDurs, es);
            } else {
                lbMs = evalCpmMs(effDur, es);
            }

            if (deadline && lbMs > static_cast<i128>(*deadline)) {
                frames.pop_back();
                continue;
            }

            if (deadline) {
                for (std::size_t i = n; i-- > 0;) {
                    std::size_t u = g.topoOrder[i];
                    i128 bestLf = static_cast<i128>(*deadline);
                    for (std::size_t w : g.succs[u]) {
                        i128 lsW = lf[w] - static_cast<i128>(budget ? lbDurs[w] : effDur[w]);
                        if (lsW < bestLf)
                            bestLf = lsW;
                    }
                    lf[u] = bestLf;
                }
                i128 tightLbCost = f.committedCost;
                bool impossible = false;
                for (std::size_t k = f.depth; k < multiTasks.size(); ++k) {
                    std::size_t v = multiTasks[k];
                    i128 maxDur = lf[v] - es[v];
                    bool foundSurv = false;
                    std::size_t cheapestSurv = 0;
                    for (std::size_t m = modes[v].size(); m-- > 0;) {
                        if (static_cast<i128>(modes[v][m].duration) <= maxDur) {
                            cheapestSurv = m;
                            foundSurv = true;
                            break;
                        }
                    }
                    if (!foundSurv) {
                        impossible = true;
                        break;
                    }
                    tightLbCost += modes[v][cheapestSurv].cost;
                }
                if (impossible) {
                    frames.pop_back();
                    continue;
                }
                if (tightLbCost > lbCost)
                    lbCost = tightLbCost;
            }

            if (isDominated(lbMs, lbCost)) {
                frames.pop_back();
                continue;
            }

            std::size_t u = multiTasks[f.depth];
            i128 maxCostU = budget ? (static_cast<i128>(modes[u].back().cost) +
                                      (static_cast<i128>(*budget) - (f.committedCost + suffixMinCost[f.depth])))
                                   : kPinInf;
            i128 maxDurU = deadline ? (lf[u] - es[u]) : kPinInf;
            for (std::size_t m = 0; m < modes[u].size(); ++m) {
                if (static_cast<i128>(modes[u][m].cost) <= maxCostU &&
                    static_cast<i128>(modes[u][m].duration) <= maxDurU) {
                    f.candModes.push_back(m);
                }
            }
        }

        std::size_t u = multiTasks[f.depth];
        if (f.nextCand < f.candModes.size()) {
            std::size_t m = f.candModes[f.nextCand++];
            assigned[u] = true;
            curMode[u] = m;
            effDur[u] = modes[u][m].duration;
            f.assignedHere = true;
            std::size_t nextDepth = f.depth + 1;
            i128 nextCost = f.committedCost + modes[u][m].cost;
            frames.push_back({ nextDepth, nextCost, {}, 0, false, false });
        } else {
            if (f.assignedHere) {
                assigned[u] = false;
                effDur[u] = modes[u][0].duration;
            }
            frames.pop_back();
        }
    }

    res.totalPoints = archive.size();
    std::size_t limitPts = std::min<std::size_t>(archive.size(), static_cast<std::size_t>(maxPoints));
    res.points.reserve(limitPts);
    for (std::size_t idx = 0; idx < limitPts; ++idx) {
        if (archive[idx].makespan > kI64Max || archive[idx].cost > kI64Max) {
            res.overflow = true;
            return res;
        }
        res.points.push_back({ static_cast<std::int64_t>(archive[idx].makespan),
                               static_cast<std::int64_t>(archive[idx].cost), std::move(archive[idx].chosenMode) });
    }
    return res;
}

// --- Exact Unit-Step Crashing via Primal-Dual Residual Min-Cost Flow (mcf-crash) ---

struct McfCrashPoint {
    std::int64_t makespan = 0;
    std::int64_t totalCost = 0;
    std::int64_t slope = 0;
    std::vector<std::int64_t> dur;
    std::vector<std::int64_t> cost;
    std::vector<std::int64_t> crashedBy;
};

struct McfCrashResult {
    bool infeasible = false;
    bool overflow = false;
    std::string errorMsg;
    std::vector<McfCrashPoint> points;
};

McfCrashResult solveMcfCrash(const PlanGraph& g, std::optional<std::int64_t> deadline,
                             std::optional<std::int64_t> budget, bool paretoMode)
{
    McfCrashResult res;
    const std::size_t n = g.n;
    const std::size_t S = 2 * n;
    const std::size_t T = 2 * n + 1;
    const std::size_t numNodes = 2 * n + 2;

    std::vector<std::int64_t> initDur(n, 0);
    i128 baseCostSum = 0;
    for (std::size_t v = 0; v < n; ++v) {
        initDur[v] = g.taskPtr[v]->duration;
        baseCostSum += static_cast<i128>(g.taskPtr[v]->cost);
        if (baseCostSum > kI64Max) {
            res.overflow = true;
            res.errorMsg = "integer overflow summing base costs";
            return res;
        }
    }

    auto initCpmExp = computeCpm(g, initDur);
    if (!initCpmExp) {
        res.overflow = true;
        res.errorMsg = initCpmExp.error();
        return res;
    }
    const CpmResult& initCpm = *initCpmExp;

    struct McfArc {
        std::size_t to;
        std::size_t rev;
        i128 cap;
        std::int64_t len;
        bool unlimited;
    };
    std::vector<std::vector<McfArc>> adj(numNodes);
    auto addArc = [&](std::size_t u, std::size_t v, std::int64_t len, std::int64_t cap, bool unlimited) {
        std::size_t a = adj[u].size();
        std::size_t b = adj[v].size();
        adj[u].push_back({ v, b, unlimited ? i128{ 0 } : static_cast<i128>(cap), len, unlimited });
        adj[v].push_back({ u, a, 0, -len, false });
    };

    for (std::size_t v = 0; v < n; ++v) {
        const PlanTask& task = *g.taskPtr[v];
        std::size_t inV = 2 * v;
        std::size_t outV = 2 * v + 1;
        if (g.preds[v].empty())
            addArc(S, inV, 0, 0, true);
        if (g.succs[v].empty())
            addArc(outV, T, 0, 0, true);
        for (std::size_t w : g.succs[v])
            addArc(outV, 2 * w, 0, 0, true);
        if (task.isCrashable() && task.minDuration < task.duration) {
            addArc(inV, outV, task.duration, task.crashCostPerUnit, false);
            addArc(inV, outV, task.minDuration, 0, true);
        } else {
            addArc(inV, outV, task.duration, 0, true);
        }
    }

    std::vector<std::int64_t> pot(numNodes, 0);
    pot[S] = 0;
    pot[T] = initCpm.makespan;
    for (std::size_t v = 0; v < n; ++v) {
        pot[2 * v] = initCpm.es[v];
        pot[2 * v + 1] = initCpm.ef[v];
    }

    auto reducedCost = [&](std::size_t u, const McfArc& e) -> i128 {
        return static_cast<i128>(pot[e.to]) - static_cast<i128>(pot[u]) - static_cast<i128>(e.len);
    };

    auto hasUnlimitedTightPath = [&]() -> bool {
        std::vector<bool> vis(numNodes, false);
        std::queue<std::size_t> q;
        vis[S] = true;
        q.push(S);
        while (!q.empty()) {
            std::size_t u = q.front();
            q.pop();
            if (u == T)
                return true;
            for (const McfArc& e : adj[u]) {
                if (e.unlimited && !vis[e.to] && reducedCost(u, e) == 0) {
                    vis[e.to] = true;
                    q.push(e.to);
                }
            }
        }
        return false;
    };

    std::vector<int> level(numNodes, -1);
    std::vector<std::size_t> ptr(numNodes, 0);

    auto tightBfs = [&]() -> bool {
        std::fill(level.begin(), level.end(), -1);
        std::queue<std::size_t> q;
        level[S] = 0;
        q.push(S);
        while (!q.empty()) {
            std::size_t u = q.front();
            q.pop();
            for (const McfArc& e : adj[u]) {
                if ((e.unlimited || e.cap > 0) && level[e.to] == -1 && reducedCost(u, e) == 0) {
                    level[e.to] = level[u] + 1;
                    q.push(e.to);
                }
            }
        }
        return level[T] != -1;
    };

    auto tightPushFlow = [&]() -> i128 {
        struct Frame {
            std::size_t u;
            std::size_t edgeIdx;
            i128 pushed;
            bool pushedUnlimited;
        };
        std::vector<Frame> st;
        st.push_back({ S, 0, 0, true });
        while (!st.empty()) {
            std::size_t u = st.back().u;
            if (u == T) {
                i128 tr = st.back().pushed;
                for (std::size_t k = 1; k < st.size(); ++k) {
                    std::size_t p = st[k - 1].u;
                    McfArc& e = adj[p][st[k].edgeIdx];
                    if (!e.unlimited)
                        e.cap -= tr;
                    McfArc& rev = adj[e.to][e.rev];
                    if (!rev.unlimited)
                        rev.cap += tr;
                }
                return tr;
            }
            bool advanced = false;
            while (ptr[u] < adj[u].size()) {
                std::size_t cid = ptr[u];
                const McfArc& e = adj[u][cid];
                if (level[e.to] != level[u] + 1 || (!e.unlimited && e.cap <= 0) || reducedCost(u, e) != 0) {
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
    };

    auto runTightDinic = [&]() -> i128 {
        i128 pushedTotal = 0;
        while (tightBfs()) {
            std::fill(ptr.begin(), ptr.end(), 0);
            while (true) {
                i128 pushed = tightPushFlow();
                if (pushed == 0)
                    break;
                pushedTotal += pushed;
            }
        }
        return pushedTotal;
    };

    constexpr std::uint64_t kInf64 = std::numeric_limits<std::uint64_t>::max();
    std::vector<std::uint64_t> dist(numNodes, kInf64);

    // Every finite shortest path to T has length <= pot[T] <= INT64_MAX < kInf64, and for any node
    // x with dist[x] >= kInf64, min(dist[x], step) == step since step <= dist[T] <= INT64_MAX.
    // Using uint64_t in the heap also keeps PqItem 8-byte aligned on Win64 clang-cl.
    auto runDijkstra = [&]() -> std::uint64_t {
        std::fill(dist.begin(), dist.end(), kInf64);
        using PqItem = std::pair<std::uint64_t, std::size_t>;
        std::priority_queue<PqItem, std::vector<PqItem>, std::greater<PqItem>> pq;
        dist[S] = 0;
        pq.emplace(0ULL, S);
        while (!pq.empty()) {
            auto [d, u] = pq.top();
            pq.pop();
            if (d != dist[u])
                continue;
            for (const McfArc& e : adj[u]) {
                if (!e.unlimited && e.cap <= 0)
                    continue;
                i128 w = reducedCost(u, e);
                i128 nd = static_cast<i128>(d) + w;
                if (nd >= static_cast<i128>(kInf64))
                    continue;
                std::uint64_t nd64 = static_cast<std::uint64_t>(nd);
                if (nd64 < dist[e.to]) {
                    dist[e.to] = nd64;
                    pq.emplace(nd64, e.to);
                }
            }
        }
        return dist[T];
    };

    auto extractPoint = [&](const i128& expectedT,
                            const i128& expectedCost) -> std::expected<McfCrashPoint, std::pair<bool, std::string>> {
        if (expectedT > kI64Max || expectedCost > kI64Max)
            return std::unexpected(std::make_pair(true, std::string("integer overflow computing crashed solution")));
        McfCrashPoint pt;
        pt.makespan = static_cast<std::int64_t>(expectedT);
        pt.totalCost = static_cast<std::int64_t>(expectedCost);
        pt.dur.resize(n);
        pt.cost.resize(n);
        pt.crashedBy.resize(n);
        i128 costSum = 0;
        for (std::size_t v = 0; v < n; ++v) {
            const PlanTask& task = *g.taskPtr[v];
            i128 span = static_cast<i128>(pot[2 * v + 1]) - static_cast<i128>(pot[2 * v]);
            i128 d128 = std::min<i128>(static_cast<i128>(task.duration), span);
            if (d128 < static_cast<i128>(task.minDuration) || d128 > static_cast<i128>(task.duration)) {
                return std::unexpected(
                    std::make_pair(false, std::string("internal error: mcf-crash duration out of bounds")));
            }
            pt.dur[v] = static_cast<std::int64_t>(d128);
            pt.crashedBy[v] = task.duration - pt.dur[v];
            i128 c128 = static_cast<i128>(task.cost) +
                        static_cast<i128>(pt.crashedBy[v]) * static_cast<i128>(task.crashCostPerUnit);
            if (c128 > kI64Max)
                return std::unexpected(std::make_pair(true, std::string("integer overflow computing crashed task cost")));
            pt.cost[v] = static_cast<std::int64_t>(c128);
            costSum += c128;
        }
        // Self-verification: CPM makespan and summed cost must match primal-dual objective exactly.
        auto verifyCpm = computeCpm(g, pt.dur);
        if (!verifyCpm || verifyCpm->makespan != pt.makespan || costSum != expectedCost) {
            return std::unexpected(
                std::make_pair(false, std::string("internal error: mcf-crash self-verification failed")));
        }
        return pt;
    };

    auto wouldOverflowCostAdd = [&](const i128& curCost, const i128& flow, const i128& step) -> bool {
        if (flow <= 0 || step <= 0)
            return false;
        if (curCost > kI64Max || flow > kI64Max)
            return true;
        std::uint64_t rem = static_cast<std::uint64_t>(kI64Max) - static_cast<std::uint64_t>(curCost);
        std::uint64_t maxStep = rem / static_cast<std::uint64_t>(flow);
        return step > static_cast<i128>(maxStep);
    };

    i128 curCost = baseCostSum;
    i128 totalFlow = 0;
    bool hasPrevSlope = false;
    i128 prevRecordedSlope = 0;

    auto recordParetoIfValid = [&](bool forceRecord) -> bool {
        i128 curT = static_cast<i128>(pot[T]) - static_cast<i128>(pot[S]);
        if (deadline && curT > static_cast<i128>(*deadline))
            return true;
        if (budget && curCost > static_cast<i128>(*budget))
            return true;
        if (!forceRecord && !res.points.empty() && hasPrevSlope && prevRecordedSlope == totalFlow)
            return true;
        if (!res.points.empty() && static_cast<i128>(res.points.back().makespan) == curT)
            return true;
        auto ptExp = extractPoint(curT, curCost);
        if (!ptExp) {
            res.overflow = ptExp.error().first;
            res.errorMsg = ptExp.error().second;
            return false;
        }
        // If new point has strictly smaller makespan at the exact same cost, replace dominated right point.
        if (!res.points.empty() && res.points.back().totalCost == ptExp->totalCost)
            res.points.back() = std::move(*ptExp);
        else
            res.points.push_back(std::move(*ptExp));
        hasPrevSlope = true;
        prevRecordedSlope = totalFlow;
        return true;
    };

    while (true) {
        i128 curT = static_cast<i128>(pot[T]) - static_cast<i128>(pot[S]);
        if (!paretoMode && deadline && curT <= static_cast<i128>(*deadline)) {
            auto ptExp = extractPoint(curT, curCost);
            if (!ptExp) {
                res.overflow = ptExp.error().first;
                res.errorMsg = ptExp.error().second;
                return res;
            }
            res.points.push_back(std::move(*ptExp));
            return res;
        }

        if (hasUnlimitedTightPath()) {
            if (paretoMode) {
                if (!recordParetoIfValid(true))
                    return res;
            } else {
                auto ptExp = extractPoint(curT, curCost);
                if (!ptExp) {
                    res.overflow = ptExp.error().first;
                    res.errorMsg = ptExp.error().second;
                    return res;
                }
                res.points.push_back(std::move(*ptExp));
            }
            break;
        }

        totalFlow += runTightDinic();
        std::uint64_t delta64 = runDijkstra();
        if (delta64 >= kInf64) {
            if (paretoMode) {
                if (!recordParetoIfValid(true))
                    return res;
            } else {
                auto ptExp = extractPoint(curT, curCost);
                if (!ptExp) {
                    res.overflow = ptExp.error().first;
                    res.errorMsg = ptExp.error().second;
                    return res;
                }
                res.points.push_back(std::move(*ptExp));
            }
            break;
        }
        i128 delta = static_cast<i128>(delta64);

        if (paretoMode) {
            if (totalFlow == 0) {
                for (std::size_t x = 0; x < numNodes; ++x)
                    pot[x] -= static_cast<std::int64_t>(std::min<i128>(static_cast<i128>(dist[x]), delta));
                continue;
            }
            if (budget && curCost > static_cast<i128>(*budget))
                break;
            if (!recordParetoIfValid(false))
                return res;

            i128 step = delta;
            if (deadline && curT > static_cast<i128>(*deadline) && curT - step < static_cast<i128>(*deadline))
                step = curT - static_cast<i128>(*deadline);

            bool stopAfterStep = false;
            if (budget) {
                i128 remB = static_cast<i128>(*budget) - curCost;
                i128 maxBStep = (totalFlow > remB)
                                    ? i128{ 0 }
                                    : static_cast<i128>(static_cast<std::uint64_t>(remB) /
                                                        static_cast<std::uint64_t>(totalFlow));
                if (maxBStep == 0)
                    break;
                if (maxBStep < step) {
                    step = maxBStep;
                    stopAfterStep = true;
                }
            }
            if (wouldOverflowCostAdd(curCost, totalFlow, step)) {
                res.overflow = true;
                res.errorMsg = "integer overflow computing crashed cost";
                return res;
            }
            for (std::size_t x = 0; x < numNodes; ++x)
                pot[x] -= static_cast<std::int64_t>(std::min<i128>(static_cast<i128>(dist[x]), step));
            curCost += totalFlow * step;
            if (stopAfterStep) {
                if (!recordParetoIfValid(true))
                    return res;
                break;
            }
        } else {
            i128 step = delta;
            if (deadline) {
                step = std::min(step, curT - static_cast<i128>(*deadline));
            } else if (budget && totalFlow > 0) {
                i128 remB = static_cast<i128>(*budget) - curCost;
                i128 maxBStep = (totalFlow > remB)
                                    ? i128{ 0 }
                                    : static_cast<i128>(static_cast<std::uint64_t>(remB) /
                                                        static_cast<std::uint64_t>(totalFlow));
                if (maxBStep == 0) {
                    auto ptExp = extractPoint(curT, curCost);
                    if (!ptExp) {
                        res.overflow = ptExp.error().first;
                        res.errorMsg = ptExp.error().second;
                        return res;
                    }
                    res.points.push_back(std::move(*ptExp));
                    return res;
                }
                step = std::min(step, maxBStep);
            }
            if (wouldOverflowCostAdd(curCost, totalFlow, step)) {
                res.overflow = true;
                res.errorMsg = "integer overflow computing crashed cost";
                return res;
            }
            for (std::size_t x = 0; x < numNodes; ++x)
                pot[x] -= static_cast<std::int64_t>(std::min<i128>(static_cast<i128>(dist[x]), step));
            curCost += totalFlow * step;
        }
    }

    if (paretoMode) {
        if (res.points.empty()) {
            res.infeasible = true;
            return res;
        }
        std::reverse(res.points.begin(), res.points.end());
        for (std::size_t i = 0; i + 1 < res.points.size(); ++i) {
            std::int64_t dCost = res.points[i].totalCost - res.points[i + 1].totalCost;
            std::int64_t dTime = res.points[i + 1].makespan - res.points[i].makespan;
            res.points[i].slope = (dTime > 0) ? (dCost / dTime) : 0;
        }
        res.points.back().slope = 0;
    }

    return res;
}

int cmdOptimize(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::optional<std::int64_t> deadline;
    std::optional<std::int64_t> budget;
    bool flagPareto = false;
    std::int64_t maxPoints = 100;
    std::int64_t maxStates = 100000;
    std::int64_t maxNodes = 200000;
    std::vector<std::string> reachIds;
    bool flagEmitPlan = false;
    bool flagText = false;
    std::optional<std::string_view> fileArg;
    bool endOfFlags = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out,
                    "usage: forge plan optimize (--deadline T | --budget B | --pareto)\n"
                    "                           [--max-points N] [--max-states N] [--max-nodes N]\n"
                    "                           [--reach <id>...] [--emit-plan|--text] [file|-]\n"
                    "Precedence-only time-cost optimization: discrete modes (SP-poset DP + DTCTP\n"
                    "BnB), exact unit-step crashing (mcf-crash), and --pareto frontier.\n");
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            std::string_view val;
            std::string ferr;
            if (matchFlagValue(args, i, "--deadline", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan optimize: " + ferr + "\n");
                    return 2;
                }
                auto d = parseCliInt64(val, "--deadline", 0);
                if (!d) {
                    say(err, "forge plan optimize: " + d.error() + "\n");
                    return 2;
                }
                deadline = *d;
            } else if (matchFlagValue(args, i, "--budget", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan optimize: " + ferr + "\n");
                    return 2;
                }
                auto b = parseCliInt64(val, "--budget", 0);
                if (!b) {
                    say(err, "forge plan optimize: " + b.error() + "\n");
                    return 2;
                }
                budget = *b;
            } else if (a == "--pareto") {
                flagPareto = true;
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--max-points", 1, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan optimize: " + ferr + "\n");
                    return 2;
                }
                maxPoints = parsed;
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--max-states", 1, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan optimize: " + ferr + "\n");
                    return 2;
                }
                maxStates = parsed;
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--max-nodes", 1, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan optimize: " + ferr + "\n");
                    return 2;
                }
                maxNodes = parsed;
            } else if (matchFlagValue(args, i, "--reach", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan optimize: " + ferr + "\n");
                    return 2;
                }
                reachIds.emplace_back(val);
            } else if (a == "--emit-plan") {
                flagEmitPlan = true;
            } else if (a == "--text") {
                flagText = true;
            } else {
                say(err, "forge plan optimize: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        if (fileArg) {
            say(err, "forge plan optimize: unexpected extra argument '" + std::string(a) + "'\n");
            return 2;
        }
        fileArg = a;
    }

    if (flagPareto && flagEmitPlan) {
        say(err, "forge plan optimize: --pareto cannot be combined with --emit-plan\n");
        return 2;
    }
    if (!flagPareto && (deadline.has_value() == budget.has_value())) {
        say(err, "forge plan optimize: specify exactly one of --deadline T or --budget B (or use --pareto)\n");
        return 2;
    }
    if (flagEmitPlan && flagText) {
        say(err, "forge plan optimize: --emit-plan cannot be combined with --text\n");
        return 2;
    }

    auto loaded = loadValidatedPlan(fileArg, io, true, reachIds);
    if (!loaded) {
        say(err, loaded.error().second);
        return loaded.error().first;
    }
    const PlanDocument& doc = loaded->doc;
    const PlanGraph& g = loaded->graph;
    const std::size_t n = g.n;

    bool anyModes = false;
    bool anyCrash = false;
    for (std::size_t v = 0; v < n; ++v) {
        if (g.taskPtr[v]->hasModes)
            anyModes = true;
        if (g.taskPtr[v]->isCrashable())
            anyCrash = true;
    }

    // --- Pure unit-step crashing path: exact primal-dual residual min-cost flow (mcf-crash) ---
    if (anyCrash && !anyModes) {
        std::vector<std::int64_t> minDurs(n, 0);
        std::int64_t minCost = 0;
        for (std::size_t v = 0; v < n; ++v) {
            const PlanTask& t = *g.taskPtr[v];
            minDurs[v] = t.isCrashable() ? t.minDuration : t.duration;
            if (!checkedAdd(minCost, t.cost, minCost)) {
                say(err, "forge plan optimize: integer overflow computing minimum achievable cost\n");
                return 1;
            }
        }
        auto minCpmExp = computeCpm(g, minDurs);
        if (!minCpmExp) {
            say(err, "forge plan optimize: " + minCpmExp.error() + "\n");
            return 1;
        }
        std::int64_t minMakespan = minCpmExp->makespan;

        bool preInfeasible = (deadline && *deadline < minMakespan) || (budget && *budget < minCost);
        if (preInfeasible) {
            if (flagEmitPlan)
                return 1;
            if (flagText) {
                std::ostringstream oss;
                oss << "status: infeasible, method: feasibility-check, minMakespan: " << minMakespan
                    << ", minCost: " << minCost << "\n";
                say(out, oss.str());
                return 1;
            }
            JsonWriter jw;
            jw.beginObject();
            jw.key("objectiveScope").string("precedence-only");
            jw.key("status").string("infeasible");
            jw.key("method").string("feasibility-check");
            if (flagPareto) {
                jw.key("frontierKind").string("breakpoints");
                jw.key("complete").boolean(true);
                jw.key("totalPoints").integer(0);
                jw.key("truncated").boolean(false);
            }
            if (deadline)
                jw.key("deadline").integer(*deadline);
            if (budget)
                jw.key("budget").integer(*budget);
            jw.key("minMakespan").integer(minMakespan);
            jw.key("minCost").integer(minCost);
            if (flagPareto)
                jw.key("points").beginArray().endArray();
            jw.endObject();
            say(out, jw.text() + "\n");
            return 1;
        }

        auto mcf = solveMcfCrash(g, deadline, budget, flagPareto);
        if (mcf.overflow || !mcf.errorMsg.empty()) {
            say(err, "forge plan optimize: " + mcf.errorMsg + "\n");
            return 1;
        }

        if (flagPareto) {
            if (mcf.infeasible || mcf.points.empty()) {
                if (flagText) {
                    say(out, "status: infeasible, method: mcf-crash, points: 0\n");
                    return 1;
                }
                JsonWriter jw;
                jw.beginObject();
                jw.key("objectiveScope").string("precedence-only");
                jw.key("status").string("infeasible");
                jw.key("method").string("mcf-crash");
                jw.key("frontierKind").string("breakpoints");
                jw.key("complete").boolean(true);
                jw.key("totalPoints").integer(0);
                jw.key("truncated").boolean(false);
                if (deadline)
                    jw.key("deadline").integer(*deadline);
                if (budget)
                    jw.key("budget").integer(*budget);
                jw.key("minMakespan").integer(minMakespan);
                jw.key("minCost").integer(minCost);
                jw.key("points").beginArray().endArray();
                jw.endObject();
                say(out, jw.text() + "\n");
                return 1;
            }
            std::size_t totalPts = mcf.points.size();
            std::size_t emitPts = std::min<std::size_t>(totalPts, static_cast<std::size_t>(maxPoints));
            bool truncated = totalPts > emitPts;

            if (flagText) {
                std::ostringstream oss;
                oss << "status: optimal, method: mcf-crash, frontierKind: breakpoints, points: " << emitPts << "/"
                    << totalPts << "\n";
                oss << "MAKESPAN\tCOST\tSLOPE\n";
                for (std::size_t i = 0; i < emitPts; ++i)
                    oss << mcf.points[i].makespan << "\t" << mcf.points[i].totalCost << "\t" << mcf.points[i].slope
                        << "\n";
                say(out, oss.str());
                return 0;
            }

            JsonWriter jw;
            jw.beginObject();
            jw.key("objectiveScope").string("precedence-only");
            jw.key("status").string("optimal");
            jw.key("method").string("mcf-crash");
            jw.key("frontierKind").string("breakpoints");
            jw.key("complete").boolean(true);
            jw.key("totalPoints").integer(totalPts);
            jw.key("truncated").boolean(truncated);
            if (deadline)
                jw.key("deadline").integer(*deadline);
            if (budget)
                jw.key("budget").integer(*budget);
            jw.key("minMakespan").integer(minMakespan);
            jw.key("minCost").integer(minCost);
            jw.key("points").beginArray();
            for (std::size_t i = 0; i < emitPts; ++i) {
                const McfCrashPoint& pt = mcf.points[i];
                jw.beginObject();
                jw.key("makespan").integer(pt.makespan);
                jw.key("totalCost").integer(pt.totalCost);
                jw.key("slope").integer(pt.slope);
                jw.key("assignments").beginArray();
                for (std::size_t v = 0; v < n; ++v) {
                    jw.beginObject();
                    jw.key("id").string(g.taskPtr[v]->id);
                    jw.key("duration").integer(pt.dur[v]);
                    jw.key("cost").integer(pt.cost[v]);
                    if (g.taskPtr[v]->isCrashable())
                        jw.key("crashedBy").integer(pt.crashedBy[v]);
                    jw.endObject();
                }
                jw.endArray();
                jw.endObject();
            }
            jw.endArray();
            jw.endObject();
            say(out, jw.text() + "\n");
            return 0;
        }

        const McfCrashPoint& pt = mcf.points[0];
        if (flagEmitPlan) {
            JsonValue concrete = buildPlanJson(
                doc, [](const PlanTask& t) { return t.after; },
                [&](const PlanTask& t) -> std::optional<ConcreteTaskOverride> {
                    std::size_t v = g.idToCanon.at(t.id);
                    ConcreteTaskOverride ov;
                    ov.durCost = std::make_pair(pt.dur[v], pt.cost[v]);
                    return ov;
                });
            say(out, formatJsonValue(concrete, 0) + "\n");
            return 0;
        }

        if (flagText) {
            std::ostringstream oss;
            oss << "status: optimal, method: mcf-crash, makespan: " << pt.makespan << ", totalCost: " << pt.totalCost
                << "\n";
            oss << "ID\tDUR\tCRASHED\tCOST\n";
            for (std::size_t v = 0; v < n; ++v) {
                oss << g.taskPtr[v]->id << "\t" << pt.dur[v] << "\t" << pt.crashedBy[v] << "\t" << pt.cost[v] << "\n";
            }
            say(out, oss.str());
            return 0;
        }

        JsonWriter jw;
        jw.beginObject();
        jw.key("objectiveScope").string("precedence-only");
        jw.key("status").string("optimal");
        jw.key("method").string("mcf-crash");
        if (deadline)
            jw.key("deadline").integer(*deadline);
        if (budget)
            jw.key("budget").integer(*budget);
        jw.key("minMakespan").integer(minMakespan);
        jw.key("minCost").integer(minCost);
        jw.key("makespan").integer(pt.makespan);
        jw.key("totalCost").integer(pt.totalCost);
        jw.key("assignments").beginArray();
        for (std::size_t v = 0; v < n; ++v) {
            jw.beginObject();
            jw.key("id").string(g.taskPtr[v]->id);
            jw.key("duration").integer(pt.dur[v]);
            jw.key("cost").integer(pt.cost[v]);
            if (g.taskPtr[v]->isCrashable())
                jw.key("crashedBy").integer(pt.crashedBy[v]);
            jw.endObject();
        }
        jw.endArray();
        jw.endObject();
        say(out, jw.text() + "\n");
        return 0;
    }

    // --- Discrete modes (and mixed modes + small-range crashing <= 64 units) ---
    std::vector<std::vector<OptMode>> modes(n);
    std::vector<std::int64_t> minDurs(n, 0);
    std::int64_t minCost = 0;

    for (std::size_t v = 0; v < n; ++v) {
        const PlanTask& t = *g.taskPtr[v];
        std::vector<OptMode> raw;
        if (t.hasModes) {
            raw.reserve(t.modes.size());
            for (std::size_t m = 0; m < t.modes.size(); ++m)
                raw.push_back({ m, t.modes[m].name, t.modes[m].duration, t.modes[m].cost, std::nullopt });
        } else if (t.isCrashable()) {
            std::int64_t span = t.duration - t.minDuration;
            if (span > 64) {
                say(err, "forge plan optimize: mixed 'modes' and large-range crashing (> 64 units) on task '" + t.id +
                             "' is unsupported\n");
                return 2;
            }
            raw.reserve(static_cast<std::size_t>(span + 1));
            for (std::int64_t d = t.minDuration; d <= t.duration; ++d) {
                std::int64_t crashed = t.duration - d;
                i128 c128 = static_cast<i128>(t.cost) +
                            static_cast<i128>(crashed) * static_cast<i128>(t.crashCostPerUnit);
                if (c128 > kI64Max) {
                    say(err, "forge plan optimize: integer overflow expanding crash cost for task '" + t.id + "'\n");
                    return 1;
                }
                raw.push_back(
                    { 0, "crash-" + std::to_string(crashed), d, static_cast<std::int64_t>(c128), crashed });
            }
        } else {
            raw.push_back({ 0, "default", t.duration, t.cost, std::nullopt });
        }
        std::sort(raw.begin(), raw.end(), [](const OptMode& a, const OptMode& b) {
            return std::tie(a.duration, a.cost, a.origModeIdx) < std::tie(b.duration, b.cost, b.origModeIdx);
        });
        auto& kept = modes[v];
        for (const OptMode& m : raw) {
            if (kept.empty() || m.cost < kept.back().cost)
                kept.push_back(m);
        }
        minDurs[v] = kept[0].duration;
        if (!checkedAdd(minCost, kept.back().cost, minCost)) {
            say(err, "forge plan optimize: integer overflow computing minimum achievable cost\n");
            return 1;
        }
    }

    auto minCpmExp = computeCpm(g, minDurs);
    if (!minCpmExp) {
        say(err, "forge plan optimize: " + minCpmExp.error() + "\n");
        return 1;
    }
    std::int64_t minMakespan = minCpmExp->makespan;

    // Exact feasibility pre-check
    bool infeasible = (deadline && *deadline < minMakespan) || (budget && *budget < minCost);
    if (infeasible) {
        if (flagEmitPlan)
            return 1;
        if (flagText) {
            std::ostringstream oss;
            oss << "status: infeasible, method: feasibility-check, minMakespan: " << minMakespan
                << ", minCost: " << minCost << "\n";
            say(out, oss.str());
            return 1;
        }
        JsonWriter jw;
        jw.beginObject();
        jw.key("objectiveScope").string("precedence-only");
        jw.key("status").string("infeasible");
        jw.key("method").string("feasibility-check");
        if (flagPareto) {
            jw.key("frontierKind").string("discrete");
            jw.key("complete").boolean(true);
            jw.key("totalPoints").integer(0);
            jw.key("truncated").boolean(false);
        }
        if (deadline)
            jw.key("deadline").integer(*deadline);
        if (budget)
            jw.key("budget").integer(*budget);
        jw.key("minMakespan").integer(minMakespan);
        jw.key("minCost").integer(minCost);
        if (flagPareto)
            jw.key("points").beginArray().endArray();
        jw.endObject();
        say(out, jw.text() + "\n");
        return 1;
    }

    // --- Discrete --pareto frontier ---
    if (flagPareto) {
        std::string status;
        std::string method;
        bool complete = true;
        std::size_t totalPts = 0;
        std::vector<DiscreteParetoPoint> pts;
        std::optional<std::int64_t> nodesVisited;

        if (n == 0) {
            status = "optimal";
            method = "sp-dp";
            complete = true;
            totalPts = 1;
            pts.push_back({ 0, 0, {} });
        } else {
            bool solvedBySp = false;
            if (n <= kAutoBitsetLimit) {
                if (auto sp = recognizeSpPoset(g)) {
                    auto dpRes = solveSpDp(sp->first, sp->second, modes, deadline, budget, maxStates, true, maxPoints);
                    if (dpRes.overflow) {
                        say(err, "forge plan optimize: integer overflow computing Pareto frontier\n");
                        return 1;
                    }
                    if (!dpRes.hitMaxStates) {
                        solvedBySp = true;
                        method = "sp-dp";
                        complete = true;
                        if (dpRes.infeasible || dpRes.paretoPoints.empty()) {
                            status = "infeasible";
                            totalPts = 0;
                        } else {
                            status = "optimal";
                            totalPts = dpRes.totalPoints;
                            pts = std::move(dpRes.paretoPoints);
                        }
                    }
                }
            }
            if (!solvedBySp) {
                auto bnbRes = solveDtcBnbPareto(g, modes, deadline, budget, maxNodes, maxPoints);
                if (bnbRes.overflow) {
                    say(err, "forge plan optimize: integer overflow computing Pareto frontier\n");
                    return 1;
                }
                method = "dtctp-bnb";
                nodesVisited = bnbRes.nodesVisited;
                complete = !bnbRes.budgetHit;
                totalPts = bnbRes.totalPoints;
                pts = std::move(bnbRes.points);
                if (pts.empty())
                    status = complete ? "infeasible" : "unknown";
                else
                    status = complete ? "optimal" : "feasible";
            }
        }

        int exitCode = (status == "optimal" || status == "feasible") ? 0 : 1;
        bool truncated = totalPts > pts.size();

        if (flagText) {
            std::ostringstream oss;
            oss << "status: " << status << ", method: " << method << ", frontierKind: discrete, complete: "
                << (complete ? "true" : "false") << ", points: " << pts.size() << "/" << totalPts << "\n";
            oss << "MAKESPAN\tCOST\n";
            for (const auto& pt : pts)
                oss << pt.makespan << "\t" << pt.totalCost << "\n";
            say(out, oss.str());
            return exitCode;
        }

        JsonWriter jw;
        jw.beginObject();
        jw.key("objectiveScope").string("precedence-only");
        jw.key("status").string(status);
        jw.key("method").string(method);
        jw.key("frontierKind").string("discrete");
        jw.key("complete").boolean(complete);
        jw.key("totalPoints").integer(totalPts);
        jw.key("truncated").boolean(truncated);
        if (deadline)
            jw.key("deadline").integer(*deadline);
        if (budget)
            jw.key("budget").integer(*budget);
        jw.key("minMakespan").integer(minMakespan);
        jw.key("minCost").integer(minCost);
        if (nodesVisited)
            jw.key("nodesVisited").integer(*nodesVisited);
        jw.key("points").beginArray();
        for (const auto& pt : pts) {
            jw.beginObject();
            jw.key("makespan").integer(pt.makespan);
            jw.key("totalCost").integer(pt.totalCost);
            jw.key("assignments").beginArray();
            for (std::size_t v = 0; v < n; ++v) {
                const OptMode& m = modes[v][pt.chosenMode[v]];
                jw.beginObject();
                jw.key("id").string(g.taskPtr[v]->id);
                if (!m.crashedBy)
                    jw.key("mode").string(m.name);
                jw.key("duration").integer(m.duration);
                jw.key("cost").integer(m.cost);
                if (m.crashedBy)
                    jw.key("crashedBy").integer(*m.crashedBy);
                jw.endObject();
            }
            jw.endArray();
            jw.endObject();
        }
        jw.endArray();
        jw.endObject();
        say(out, jw.text() + "\n");
        return exitCode;
    }

    // --- Single-point discrete optimization (--deadline or --budget) ---
    std::string status;
    std::string method;
    std::int64_t optMakespan = 0;
    std::int64_t optCost = 0;
    std::vector<std::size_t> chosenMode(n, 0);
    std::optional<std::int64_t> nodesVisited;

    if (n == 0) {
        status = "optimal";
        method = "sp-dp";
    } else {
        bool solvedBySp = false;
        if (n <= kAutoBitsetLimit) {
            if (auto sp = recognizeSpPoset(g)) {
                auto dpRes = solveSpDp(sp->first, sp->second, modes, deadline, budget, maxStates, false, maxPoints);
                if (dpRes.overflow) {
                    say(err, "forge plan optimize: integer overflow computing optimal objective\n");
                    return 1;
                }
                if (!dpRes.hitMaxStates) {
                    solvedBySp = true;
                    status = "optimal";
                    method = "sp-dp";
                    optMakespan = dpRes.makespan;
                    optCost = dpRes.totalCost;
                    chosenMode = std::move(dpRes.chosenMode);
                }
            }
        }
        if (!solvedBySp) {
            auto bnbRes = solveDtcBnb(g, modes, deadline, budget, maxNodes);
            if (bnbRes.overflow) {
                say(err, "forge plan optimize: integer overflow computing optimal objective\n");
                return 1;
            }
            method = "dtctp-bnb";
            status = bnbRes.budgetHit ? "feasible" : "optimal";
            optMakespan = bnbRes.makespan;
            optCost = bnbRes.totalCost;
            chosenMode = std::move(bnbRes.chosenMode);
            nodesVisited = bnbRes.nodesVisited;
        }
    }

    if (flagEmitPlan) {
        JsonValue concrete = buildPlanJson(
            doc, [](const PlanTask& t) { return t.after; },
            [&](const PlanTask& t) -> std::optional<ConcreteTaskOverride> {
                std::size_t v = g.idToCanon.at(t.id);
                const OptMode& m = modes[v][chosenMode[v]];
                ConcreteTaskOverride ov;
                if (t.hasModes)
                    ov.modeIdx = m.origModeIdx;
                else
                    ov.durCost = std::make_pair(m.duration, m.cost);
                return ov;
            });
        say(out, formatJsonValue(concrete, 0) + "\n");
        return 0;
    }

    if (flagText) {
        std::ostringstream oss;
        oss << "status: " << status << ", method: " << method << ", makespan: " << optMakespan
            << ", totalCost: " << optCost << "\n";
        oss << "ID\tMODE\tDUR\tCOST\n";
        for (std::size_t v = 0; v < n; ++v) {
            const OptMode& m = modes[v][chosenMode[v]];
            oss << g.taskPtr[v]->id << "\t" << m.name << "\t" << m.duration << "\t" << m.cost << "\n";
        }
        say(out, oss.str());
        return 0;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("objectiveScope").string("precedence-only");
    jw.key("status").string(status);
    jw.key("method").string(method);
    if (deadline)
        jw.key("deadline").integer(*deadline);
    if (budget)
        jw.key("budget").integer(*budget);
    jw.key("minMakespan").integer(minMakespan);
    jw.key("minCost").integer(minCost);
    jw.key("makespan").integer(optMakespan);
    jw.key("totalCost").integer(optCost);
    if (nodesVisited)
        jw.key("nodesVisited").integer(*nodesVisited);
    jw.key("assignments").beginArray();
    for (std::size_t v = 0; v < n; ++v) {
        const OptMode& m = modes[v][chosenMode[v]];
        jw.beginObject();
        jw.key("id").string(g.taskPtr[v]->id);
        if (!m.crashedBy)
            jw.key("mode").string(m.name);
        jw.key("duration").integer(m.duration);
        jw.key("cost").integer(m.cost);
        if (m.crashedBy)
            jw.key("crashedBy").integer(*m.crashedBy);
        jw.endObject();
    }
    jw.endArray();
    jw.endObject();
    say(out, jw.text() + "\n");
    return 0;
}

// --- 5.9 whatif (Counterfactual replay, bottleneck chain, and leverage ranking) ---

struct LimitingStep {
    std::string id;
    std::int64_t start = 0;
    std::int64_t end = 0;
    std::int64_t duration = 0;
    std::string blockedBy = "none"; // "none", "pinned", "dependency", "resource", "workers", "ready"
    std::optional<std::string> afterTask;
    std::optional<std::string> resource;
};

std::vector<LimitingStep> traceLimitingChain(const PlanGraph& g, const ScheduleCoreResult& res)
{
    std::vector<LimitingStep> rev;
    if (!res.sol || g.n == 0 || res.sol->makespan <= 0)
        return rev;

    const auto& starts = res.sol->starts;
    const auto& ends = res.sol->ends;
    const auto& dur = res.inst.dur;

    std::optional<std::size_t> curOpt;
    for (std::size_t v = 0; v < g.n; ++v) {
        if (dur[v] > 0 && ends[v] == res.sol->makespan) {
            curOpt = v;
            break;
        }
    }
    if (!curOpt)
        return rev;

    auto sharesResource = [&](std::size_t u, std::size_t v, bool wantWorkers, std::string& outName) -> bool {
        for (const auto& [rIdxV, amtV] : res.inst.taskRes[v]) {
            (void)amtV;
            const auto& rInfo = res.inst.resources[rIdxV];
            if (rInfo.isWorkers != wantWorkers)
                continue;
            for (const auto& [rIdxU, amtU] : res.inst.taskRes[u]) {
                (void)amtU;
                if (rIdxU == rIdxV) {
                    outName = rInfo.name;
                    return true;
                }
            }
        }
        return false;
    };

    // Transitive predecessor lookup across zero-duration milestones ending at `targetTime`.
    auto findDepEndingAt = [&](std::size_t v, std::int64_t targetTime) -> std::optional<std::size_t> {
        for (std::size_t u : g.preds[v]) {
            if (dur[u] > 0 && ends[u] == targetTime)
                return u;
        }
        std::queue<std::size_t> q;
        std::vector<bool> seen(g.n, false);
        for (std::size_t u : g.preds[v]) {
            if (dur[u] == 0 && ends[u] == targetTime && !seen[u]) {
                seen[u] = true;
                q.push(u);
            }
        }
        while (!q.empty()) {
            std::size_t m = q.front();
            q.pop();
            for (std::size_t u : g.preds[m]) {
                if (dur[u] > 0 && ends[u] == targetTime)
                    return u;
                if (dur[u] == 0 && ends[u] == targetTime && !seen[u]) {
                    seen[u] = true;
                    q.push(u);
                }
            }
        }
        return std::nullopt;
    };

    std::vector<bool> visited(g.n, false);
    std::size_t cur = *curOpt;
    while (!visited[cur]) {
        visited[cur] = true;
        LimitingStep step;
        step.id = g.taskPtr[cur]->id;
        step.start = starts[cur];
        step.end = ends[cur];
        step.duration = dur[cur];

        std::int64_t t = starts[cur];
        if (t == 0) {
            step.blockedBy = "none";
            rev.push_back(std::move(step));
            break;
        }
        if (res.pins.hasPins && res.pins.pinStart[cur].has_value() && *res.pins.pinStart[cur] == t) {
            step.blockedBy = "pinned";
            rev.push_back(std::move(step));
            break;
        }
        if (auto depPred = findDepEndingAt(cur, t)) {
            step.blockedBy = "dependency";
            step.afterTask = g.taskPtr[*depPred]->id;
            rev.push_back(std::move(step));
            cur = *depPred;
            continue;
        }

        std::optional<std::size_t> lockPred;
        std::string lockName;
        for (std::size_t u = 0; u < g.n; ++u) {
            if (u != cur && dur[u] > 0 && ends[u] == t && sharesResource(u, cur, false, lockName)) {
                lockPred = u;
                break;
            }
        }
        if (lockPred) {
            step.blockedBy = "resource";
            step.afterTask = g.taskPtr[*lockPred]->id;
            step.resource = lockName;
            rev.push_back(std::move(step));
            cur = *lockPred;
            continue;
        }

        std::optional<std::size_t> workerPred;
        std::string workerResName;
        for (std::size_t u = 0; u < g.n; ++u) {
            if (u != cur && dur[u] > 0 && ends[u] == t && sharesResource(u, cur, true, workerResName)) {
                workerPred = u;
                break;
            }
        }
        if (workerPred) {
            step.blockedBy = "workers";
            step.afterTask = g.taskPtr[*workerPred]->id;
            step.resource = "workers";
            rev.push_back(std::move(step));
            cur = *workerPred;
            continue;
        }

        step.blockedBy = "ready";
        rev.push_back(std::move(step));
        break;
    }

    std::reverse(rev.begin(), rev.end());
    return rev;
}

void setTaskBaseDuration(PlanTask& t, std::int64_t d)
{
    if (t.hasModes && !t.modes.empty()) {
        t.modes[0].duration = d;
        if (d == 0) {
            t.modes[0].locks.clear();
            t.modes[0].uses.clear();
        }
    } else {
        t.duration = d;
        t.hasDuration = true;
        if (d == 0) {
            t.locks.clear();
            t.uses.clear();
            t.hasLocks = false;
            t.hasUses = false;
        }
    }
}

void removeResourceFromDocument(PlanDocument& doc, std::string_view resName)
{
    doc.capacities.erase(std::string(resName));
    auto eraseFromVec = [&](std::vector<std::string>& v) {
        v.erase(std::remove_if(v.begin(), v.end(), [&](const std::string& s) { return s == resName; }), v.end());
    };
    for (PlanTask& t : doc.tasks) {
        eraseFromVec(t.locks);
        t.uses.erase(std::string(resName));
        for (PlanMode& m : t.modes) {
            eraseFromVec(m.locks);
            m.uses.erase(std::string(resName));
        }
    }
}

std::expected<std::unordered_map<std::string, std::int64_t>, std::pair<int, std::string>>
loadTraceDurations(std::string_view tracePath)
{
    auto mapped = mapFile(tracePath);
    if (!mapped)
        return std::unexpected(std::make_pair(1, "forge plan whatif: " + mapped.error() + "\n"));
    std::string_view bytes = mapped->bytes();
    if (bytes.starts_with("\xEF\xBB\xBF"))
        bytes.remove_prefix(3);
    if (auto valid = validateUtf8(bytes); !valid)
        return std::unexpected(
            std::make_pair(2, "forge plan whatif: " + std::string(tracePath) + ": " + valid.error() + "\n"));

    std::unordered_map<std::string, std::int64_t> out;
    auto recordEntry = [&](const std::string& id, const JsonValue& durVal, std::string_view where) -> std::string {
        if (id.empty())
            return std::string(where) + ": task id must not be empty";
        auto d = parseStrictInt64(durVal, std::string(where) + " duration", 0);
        if (!d)
            return d.error();
        if (!out.emplace(id, *d).second)
            return std::string(where) + ": duplicate duration for task '" + id + "'";
        return {};
    };

    std::string_view trimmed = trim(bytes);
    if (trimmed.empty())
        return std::unexpected(
            std::make_pair(2, "forge plan whatif: trace file '" + std::string(tracePath) + "' is empty\n"));

    // Try single JSON document first (`{"durations":{...}}` or `{"entries":[...]}` /
    // `{"tasks":[...]}`).
    if (auto doc = parseJsonDetailed(trimmed); doc && doc->isObject()) {
        const JsonValue* durObj = doc->get("durations");
        const JsonValue* arrObj = doc->get("entries");
        if (!arrObj)
            arrObj = doc->get("tasks");
        if (durObj || arrObj) {
            if (durObj) {
                if (!durObj->isObject())
                    return std::unexpected(std::make_pair(
                        2, "forge plan whatif: " + std::string(tracePath) + ": 'durations' must be an object\n"));
                std::unordered_set<std::string_view> seen;
                for (std::size_t i = 0; i < durObj->objKeys.size(); ++i) {
                    if (!seen.insert(durObj->objKeys[i]).second) {
                        return std::unexpected(std::make_pair(2, "forge plan whatif: " + std::string(tracePath) +
                                                                     ": duplicate key '" + durObj->objKeys[i] +
                                                                     "' in durations\n"));
                    }
                    std::string errMsg = recordEntry(durObj->objKeys[i], durObj->objVals[i], tracePath);
                    if (!errMsg.empty())
                        return std::unexpected(std::make_pair(2, "forge plan whatif: " + errMsg + "\n"));
                }
            }
            if (arrObj) {
                if (!arrObj->isArray())
                    return std::unexpected(std::make_pair(2, "forge plan whatif: " + std::string(tracePath) +
                                                                 ": trace task list must be an array\n"));
                for (std::size_t i = 0; i < arrObj->arrVal.size(); ++i) {
                    const JsonValue& item = arrObj->arrVal[i];
                    std::string ctx = std::string(tracePath) + "[" + std::to_string(i) + "]";
                    if (!item.isObject())
                        return std::unexpected(
                            std::make_pair(2, "forge plan whatif: " + ctx + ": expected object\n"));
                    const JsonValue* idV = item.get("id");
                    const JsonValue* dV = item.get("duration");
                    if (!idV || !idV->isString() || !dV)
                        return std::unexpected(std::make_pair(
                            2, "forge plan whatif: " + ctx + ": expected string 'id' and integer 'duration'\n"));
                    std::string errMsg = recordEntry(idV->strVal, *dV, ctx);
                    if (!errMsg.empty())
                        return std::unexpected(std::make_pair(2, "forge plan whatif: " + errMsg + "\n"));
                }
            }
            return out;
        }
    }

    // Otherwise parse as JSONL: one `{"id":"...","duration":N}` object per non-blank line.
    auto lines = splitLines(bytes);
    for (std::size_t idx = 0; idx < lines.size(); ++idx) {
        std::string_view line = trim(lines[idx]);
        if (line.empty())
            continue;
        std::string ctx = std::string(tracePath) + ":" + std::to_string(idx + 1);
        auto row = parseJsonDetailed(line);
        if (!row || !row->isObject())
            return std::unexpected(
                std::make_pair(2, "forge plan whatif: " + ctx + ": expected JSON object with 'id' and 'duration'\n"));
        const JsonValue* idV = nullptr;
        const JsonValue* dV = nullptr;
        for (std::size_t k = 0; k < row->objKeys.size(); ++k) {
            if (row->objKeys[k] == "id") {
                if (idV)
                    return std::unexpected(std::make_pair(2, "forge plan whatif: " + ctx + ": duplicate key 'id'\n"));
                idV = &row->objVals[k];
            } else if (row->objKeys[k] == "duration") {
                if (dV)
                    return std::unexpected(
                        std::make_pair(2, "forge plan whatif: " + ctx + ": duplicate key 'duration'\n"));
                dV = &row->objVals[k];
            }
        }
        if (!idV || !idV->isString() || !dV)
            return std::unexpected(
                std::make_pair(2, "forge plan whatif: " + ctx + ": expected string 'id' and integer 'duration'\n"));
        std::string errMsg = recordEntry(idV->strVal, *dV, ctx);
        if (!errMsg.empty())
            return std::unexpected(std::make_pair(2, "forge plan whatif: " + errMsg + "\n"));
    }
    if (out.empty())
        return std::unexpected(
            std::make_pair(2, "forge plan whatif: trace file '" + std::string(tracePath) + "' has no durations\n"));
    return out;
}

std::optional<std::int64_t> computeIdleWorkerTime(const ScheduleCoreResult& res)
{
    if (!res.effWorkers || !res.sol)
        return std::nullopt;
    i128 prod = static_cast<i128>(*res.effWorkers) * static_cast<i128>(res.sol->makespan);
    if (prod > kI64Max || prod < 0)
        return std::nullopt;
    std::int64_t cap = static_cast<std::int64_t>(prod);
    return cap > res.totalWork ? (cap - res.totalWork) : 0;
}

void writeLimitingChainJson(JsonWriter& jw, const std::vector<LimitingStep>& chain)
{
    jw.beginArray();
    for (const LimitingStep& s : chain) {
        jw.beginObject()
            .key("id")
            .string(s.id)
            .key("start")
            .integer(s.start)
            .key("end")
            .integer(s.end)
            .key("duration")
            .integer(s.duration)
            .key("blockedBy")
            .string(s.blockedBy);
        if (s.afterTask)
            jw.key("afterTask").string(*s.afterTask);
        if (s.resource)
            jw.key("resource").string(*s.resource);
        jw.endObject();
    }
    jw.endArray();
}

int cmdWhatif(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::optional<std::int64_t> cliWorkers;
    std::optional<bool> scenarioUnboundedWorkers;
    std::optional<std::int64_t> scenarioWorkers;
    std::vector<std::pair<std::string, std::int64_t>> rawPins;
    std::optional<std::string> tracePath;
    std::vector<std::pair<std::string, std::int64_t>> scaleEdits;
    std::vector<std::pair<std::string, std::int64_t>> setEdits;
    std::vector<std::string> dropLocks;
    std::vector<std::pair<std::string, std::string>> dropEdges;
    std::vector<std::optional<std::int64_t>> customWorkerSweep;
    bool hasCustomSweep = false;
    std::int64_t topLimit = 20;
    std::int64_t exactLimit = 24;
    std::int64_t maxNodes = 200000;
    std::vector<std::string> reachIds;
    bool flagText = false;
    std::optional<std::string_view> fileArg;
    bool endOfFlags = false;

    auto parseTaskNumPair = [&](std::string_view spec, std::string_view flag,
                                std::int64_t minNum, std::int64_t maxNum)
        -> std::expected<std::pair<std::string, std::int64_t>, std::string> {
        std::size_t colon = spec.rfind(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= spec.size())
            return std::unexpected("invalid " + std::string(flag) + " '" + std::string(spec) +
                                   "': expected <id>:<integer>");
        auto num = parseCliInt64(spec.substr(colon + 1), flag, minNum);
        if (!num)
            return std::unexpected(num.error());
        if (*num > maxNum)
            return std::unexpected(std::string(flag) + " must be <= " + std::to_string(maxNum));
        return std::make_pair(std::string(spec.substr(0, colon)), *num);
    };

    auto parseEdgePair = [&](std::string_view spec) -> std::expected<std::pair<std::string, std::string>, std::string> {
        std::size_t arrow = spec.find("->");
        if (arrow != std::string_view::npos) {
            std::string_view u = spec.substr(0, arrow);
            std::string_view v = spec.substr(arrow + 2);
            if (!u.empty() && !v.empty())
                return std::make_pair(std::string(u), std::string(v));
        } else {
            std::size_t colon = spec.find(':');
            if (colon != std::string_view::npos && colon > 0 && colon + 1 < spec.size() &&
                spec.find(':', colon + 1) == std::string_view::npos) {
                return std::make_pair(std::string(spec.substr(0, colon)), std::string(spec.substr(colon + 1)));
            }
        }
        return std::unexpected("invalid --drop-edge '" + std::string(spec) + "': expected <pred>-><succ> or <pred>:<succ>");
    };

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out,
                    "usage: forge plan whatif [-j|--jobs N] [--pin <id>:<start>...] [--trace <file>]\n"
                    "                         [--scale <id>:<pct>...] [--set <id>:<dur>...]\n"
                    "                         [--drop-lock <name>...] [--drop-edge <pred>-><succ>...]\n"
                    "                         [--workers-to <N|unbounded>]\n"
                    "                         [--sweep-workers <w1,w2,...>] [--top N]\n"
                    "                         [--exact-limit N] [--max-nodes N] [--reach <id>...]\n"
                    "                         [--text] [file|-]\n"
                    "\n"
                    "Replay counterfactual changes on a plan DAG (with optional measured durations)\n"
                    "to rank tasks, locks, and worker counts by actual makespan saved.\n"
                    "  --trace <file>              Overlay measured durations from JSON or JSONL\n"
                    "  --scale <id>:<pct>          Scale task duration to floor(dur * pct / 100)\n"
                    "                              (0..10000)\n"
                    "  --set <id>:<dur>            Override task duration to exact integer >= 0\n"
                    "  --drop-lock <name>          Remove lock/resource constraint in scenario\n"
                    "  --drop-edge <pred>-><succ>  Remove dependency edge in scenario\n"
                    "  --workers-to <N|unbounded>  Change worker limit in scenario\n"
                    "  --sweep-workers <list>      Comma-separated worker counts or 'unbounded'\n"
                    "  --top N                     Max ranked tasks in taskLeverage (default 20;\n"
                    "                              0 skips auto-ranking)\n");
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            std::string_view val;
            std::string ferr;
            if (a == "-j") {
                if (i + 1 >= args.size()) {
                    say(err, "forge plan whatif: missing value for -j\n");
                    return 2;
                }
                auto w = parseCliInt64(args[++i], "-j", 1);
                if (!w) {
                    say(err, "forge plan whatif: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (a.size() > 2 && a.starts_with("-j")) {
                auto w = parseCliInt64(a.substr(2), "-j", 1);
                if (!w) {
                    say(err, "forge plan whatif: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (matchFlagValue(args, i, "--jobs", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                auto w = parseCliInt64(val, "--jobs", 1);
                if (!w) {
                    say(err, "forge plan whatif: " + w.error() + "\n");
                    return 2;
                }
                cliWorkers = *w;
            } else if (matchFlagValue(args, i, "--pin", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                auto p = parsePinSpec(val);
                if (!p) {
                    say(err, "forge plan whatif: " + p.error() + "\n");
                    return 2;
                }
                rawPins.push_back(std::move(*p));
            } else if (matchFlagValue(args, i, "--trace", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                tracePath = std::string(val);
            } else if (matchFlagValue(args, i, "--scale", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                auto p = parseTaskNumPair(val, "--scale", 0, 10000);
                if (!p) {
                    say(err, "forge plan whatif: " + p.error() + "\n");
                    return 2;
                }
                scaleEdits.push_back(std::move(*p));
            } else if (matchFlagValue(args, i, "--set", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                auto p = parseTaskNumPair(val, "--set", 0, kI64Max);
                if (!p) {
                    say(err, "forge plan whatif: " + p.error() + "\n");
                    return 2;
                }
                setEdits.push_back(std::move(*p));
            } else if (matchFlagValue(args, i, "--drop-lock", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                if (val.empty()) {
                    say(err, "forge plan whatif: --drop-lock must not be empty\n");
                    return 2;
                }
                dropLocks.emplace_back(val);
            } else if (matchFlagValue(args, i, "--drop-edge", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                auto e = parseEdgePair(val);
                if (!e) {
                    say(err, "forge plan whatif: " + e.error() + "\n");
                    return 2;
                }
                dropEdges.push_back(std::move(*e));
            } else if (matchFlagValue(args, i, "--workers-to", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                if (val == "unbounded") {
                    scenarioUnboundedWorkers = true;
                    scenarioWorkers.reset();
                } else {
                    auto w = parseCliInt64(val, "--workers-to", 1);
                    if (!w) {
                        say(err, "forge plan whatif: " + w.error() + "\n");
                        return 2;
                    }
                    scenarioUnboundedWorkers = false;
                    scenarioWorkers = *w;
                }
            } else if (matchFlagValue(args, i, "--sweep-workers", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                if (val.empty()) {
                    say(err, "forge plan whatif: --sweep-workers must not be empty\n");
                    return 2;
                }
                hasCustomSweep = true;
                customWorkerSweep.clear();
                std::size_t pos = 0;
                while (pos <= val.size()) {
                    std::size_t comma = val.find(',', pos);
                    std::string_view part = comma == std::string_view::npos ? val.substr(pos) : val.substr(pos, comma - pos);
                    if (part == "unbounded") {
                        customWorkerSweep.push_back(std::nullopt);
                    } else {
                        auto w = parseCliInt64(part, "--sweep-workers", 1);
                        if (!w) {
                            say(err, "forge plan whatif: " + w.error() + "\n");
                            return 2;
                        }
                        customWorkerSweep.push_back(*w);
                    }
                    if (comma == std::string_view::npos)
                        break;
                    pos = comma + 1;
                }
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--top", 0, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                topLimit = parsed;
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--exact-limit", 0, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                exactLimit = parsed;
            } else if (std::int64_t parsed = 0; matchIntFlag(args, i, "--max-nodes", 1, parsed, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                maxNodes = parsed;
            } else if (matchFlagValue(args, i, "--reach", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan whatif: " + ferr + "\n");
                    return 2;
                }
                reachIds.emplace_back(val);
            } else if (a == "--text") {
                flagText = true;
            } else if (auto retired = retiredOption("plan whatif", a)) {
                say(err, "forge plan whatif: " + *retired + "\n");
                return 2;
            } else {
                say(err, "forge plan whatif: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        if (fileArg) {
            say(err, "forge plan whatif: unexpected extra argument '" + std::string(a) + "'\n");
            return 2;
        }
        fileArg = a;
    }

    // Load full validated DAG before --reach so --trace can validate task IDs against the full
    // plan.
    auto fullLoaded = loadValidatedPlan(fileArg, io, true);
    if (!fullLoaded) {
        say(err, fullLoaded.error().second);
        return fullLoaded.error().first;
    }

    std::size_t traceAppliedCount = 0;
    if (tracePath) {
        auto traceMap = loadTraceDurations(*tracePath);
        if (!traceMap) {
            say(err, traceMap.error().second);
            return traceMap.error().first;
        }
        std::unordered_map<std::string, std::size_t> fullIdx;
        for (std::size_t idx = 0; idx < fullLoaded->doc.tasks.size(); ++idx)
            fullIdx.emplace(fullLoaded->doc.tasks[idx].id, idx);
        for (const auto& [tid, dur] : *traceMap) {
            auto it = fullIdx.find(tid);
            if (it == fullIdx.end()) {
                say(err, "forge plan whatif: trace references unknown task '" + tid + "'\n");
                return 2;
            }
            setTaskBaseDuration(fullLoaded->doc.tasks[it->second], dur);
        }
        fullLoaded->graph = buildGraph(fullLoaded->doc);
    }

    PlanDocument baseDoc = std::move(fullLoaded->doc);
    PlanGraph baseG = std::move(fullLoaded->graph);
    if (!reachIds.empty()) {
        auto subDoc = applyReachFilter(baseDoc, baseG, reachIds);
        if (!subDoc) {
            say(err, "forge plan whatif: " + subDoc.error() + "\n");
            return 2;
        }
        baseDoc = std::move(*subDoc);
        baseG = buildGraph(baseDoc);
    }
    if (tracePath) {
        // Count how many active tasks in baseDoc exist (all active tasks carry valid durations).
        traceAppliedCount = baseDoc.tasks.size();
    }

    auto baseExp = solveScheduleCore(baseDoc, baseG, cliWorkers, std::nullopt, rawPins, exactLimit, maxNodes);
    if (!baseExp) {
        say(err, "forge plan whatif: " + baseExp.error().second + "\n");
        return baseExp.error().first;
    }
    const ScheduleCoreResult& baseRes = *baseExp;
    if (baseRes.status != "optimal" && baseRes.status != "feasible") {
        say(err, "forge plan whatif: baseline schedule is " + baseRes.status +
                     (baseRes.infeasibleReason ? " (" + *baseRes.infeasibleReason + ")" : "") + "\n");
        return 1;
    }
    const std::int64_t baseMakespan = baseRes.sol->makespan;
    auto baseCpmExp = computeCpm(baseG, baseRes.inst.dur);
    if (!baseCpmExp) {
        say(err, "forge plan whatif: " + baseCpmExp.error() + "\n");
        return 1;
    }
    const std::int64_t baseCpmMakespan = baseCpmExp->makespan;
    const std::int64_t baseContentionDelay =
        baseMakespan > baseCpmMakespan ? (baseMakespan - baseCpmMakespan) : 0;
    const auto baseIdle = computeIdleWorkerTime(baseRes);
    const auto baseChain = traceLimitingChain(baseG, baseRes);

    // Collect distinct non-worker resources present in baseDoc.
    std::set<std::string> knownResources;
    for (const auto& [k, v] : baseDoc.capacities) {
        (void)v;
        knownResources.insert(k);
    }
    for (const PlanTask& t : baseDoc.tasks) {
        for (const std::string& lk : t.baseLocks())
            knownResources.insert(lk);
        for (const auto& [rName, amt] : t.baseUses()) {
            (void)amt;
            knownResources.insert(rName);
        }
    }

    const bool hasScenario = !scaleEdits.empty() || !setEdits.empty() || !dropLocks.empty() ||
                             !dropEdges.empty() || scenarioUnboundedWorkers.has_value();

    struct ShiftedTask {
        std::string id;
        std::int64_t baseStart = 0;
        std::int64_t scenStart = 0;
        std::int64_t baseEnd = 0;
        std::int64_t scenEnd = 0;
    };
    struct ScenarioSummary {
        ScheduleCoreResult res;
        std::int64_t cpmMakespan = 0;
        std::int64_t contentionDelay = 0;
        std::int64_t makespanSaved = 0;
        double savedPercent = 0.0;
        std::optional<std::int64_t> idleWorkerTime;
        std::vector<LimitingStep> chain;
        std::vector<ShiftedTask> shifted;
    };
    std::optional<ScenarioSummary> scenarioOut;

    if (hasScenario) {
        PlanDocument scenDoc = baseDoc;
        std::unordered_map<std::string, std::size_t> docIdx;
        for (std::size_t idx = 0; idx < scenDoc.tasks.size(); ++idx)
            docIdx.emplace(scenDoc.tasks[idx].id, idx);

        for (const auto& [tid, pct] : scaleEdits) {
            auto it = docIdx.find(tid);
            if (it == docIdx.end()) {
                say(err, "forge plan whatif: --scale references unknown task '" + tid + "'\n");
                return 2;
            }
            std::int64_t curDur = scenDoc.tasks[it->second].baseDuration();
            u128 scaled = u128DivU64(static_cast<u128>(curDur) * static_cast<u128>(pct), 100);
            if (scaled > static_cast<u128>(kI64Max)) {
                say(err, "forge plan whatif: integer overflow scaling task '" + tid + "'\n");
                return 1;
            }
            setTaskBaseDuration(scenDoc.tasks[it->second], static_cast<std::int64_t>(scaled));
        }
        for (const auto& [tid, dur] : setEdits) {
            auto it = docIdx.find(tid);
            if (it == docIdx.end()) {
                say(err, "forge plan whatif: --set references unknown task '" + tid + "'\n");
                return 2;
            }
            setTaskBaseDuration(scenDoc.tasks[it->second], dur);
        }
        for (const std::string& lk : dropLocks) {
            if (!knownResources.contains(lk)) {
                say(err, "forge plan whatif: --drop-lock references unknown lock/resource '" + lk + "'\n");
                return 2;
            }
            removeResourceFromDocument(scenDoc, lk);
        }
        for (const auto& [pred, succ] : dropEdges) {
            if (!docIdx.contains(pred)) {
                say(err, "forge plan whatif: --drop-edge references unknown predecessor '" + pred + "'\n");
                return 2;
            }
            auto sit = docIdx.find(succ);
            if (sit == docIdx.end()) {
                say(err, "forge plan whatif: --drop-edge references unknown successor '" + succ + "'\n");
                return 2;
            }
            auto& afterVec = scenDoc.tasks[sit->second].after;
            auto eit = std::find(afterVec.begin(), afterVec.end(), pred);
            if (eit == afterVec.end()) {
                say(err, "forge plan whatif: edge '" + pred + " -> " + succ + "' does not exist\n");
                return 2;
            }
            afterVec.erase(eit);
        }
        std::optional<std::int64_t> scenCliWorkers = cliWorkers;
        if (scenarioUnboundedWorkers.has_value()) {
            if (*scenarioUnboundedWorkers) {
                scenDoc.workers.reset();
                scenCliWorkers.reset();
            } else {
                scenCliWorkers = scenarioWorkers;
            }
        }

        PlanGraph scenG = buildGraph(scenDoc);
        auto scenExp = solveScheduleCore(scenDoc, scenG, scenCliWorkers, std::nullopt, rawPins, exactLimit, maxNodes);
        if (!scenExp) {
            say(err, "forge plan whatif: " + scenExp.error().second + "\n");
            return scenExp.error().first;
        }
        if (scenExp->status != "optimal" && scenExp->status != "feasible") {
            say(err, "forge plan whatif: scenario schedule is " + scenExp->status +
                         (scenExp->infeasibleReason ? " (" + *scenExp->infeasibleReason + ")" : "") + "\n");
            return 1;
        }
        auto scenCpm = computeCpm(scenG, scenExp->inst.dur);
        if (!scenCpm) {
            say(err, "forge plan whatif: " + scenCpm.error() + "\n");
            return 1;
        }
        ScenarioSummary sum;
        sum.cpmMakespan = scenCpm->makespan;
        sum.makespanSaved = baseMakespan - scenExp->sol->makespan;
        sum.savedPercent =
            baseMakespan > 0 ? (100.0 * static_cast<double>(sum.makespanSaved) / static_cast<double>(baseMakespan)) : 0.0;
        sum.contentionDelay =
            scenExp->sol->makespan > sum.cpmMakespan ? (scenExp->sol->makespan - sum.cpmMakespan) : 0;
        sum.idleWorkerTime = computeIdleWorkerTime(*scenExp);
        sum.chain = traceLimitingChain(scenG, *scenExp);
        for (std::size_t v = 0; v < baseG.n; ++v) {
            std::int64_t bs = baseRes.sol->starts[v];
            std::int64_t be = baseRes.sol->ends[v];
            std::int64_t ss = scenExp->sol->starts[v];
            std::int64_t se = scenExp->sol->ends[v];
            if (bs != ss || be != se)
                sum.shifted.push_back({ baseG.taskPtr[v]->id, bs, ss, be, se });
        }
        sum.res = std::move(*scenExp);
        scenarioOut = std::move(sum);
    }

    struct TaskLeverageRow {
        std::string id;
        std::int64_t duration = 0;
        std::int64_t halveDuration = 0;
        std::int64_t halveMakespan = 0;
        std::int64_t halveSaved = 0;
        std::int64_t zeroMakespan = 0;
        std::int64_t zeroSaved = 0;
        bool falseBottleneck = false;
    };
    std::vector<TaskLeverageRow> taskLeverage;
    bool taskLeverageTruncated = false;

    struct LockLeverageRow {
        std::string name;
        std::int64_t capacity = 1;
        std::int64_t holderTasks = 0;
        std::int64_t makespanWithout = 0;
        std::int64_t makespanSaved = 0;
    };
    std::vector<LockLeverageRow> lockLeverage;

    if (topLimit > 0) {
        PlanDocument probeDoc = baseDoc;
        std::unordered_map<std::string, std::size_t> docIdx;
        for (std::size_t idx = 0; idx < probeDoc.tasks.size(); ++idx)
            docIdx.emplace(probeDoc.tasks[idx].id, idx);

        for (std::size_t v = 0; v < baseG.n; ++v) {
            std::int64_t origDur = baseRes.inst.dur[v];
            if (origDur <= 0)
                continue;
            const std::string& tid = baseG.taskPtr[v]->id;
            std::size_t dIdx = docIdx.at(tid);
            PlanTask savedTask = probeDoc.tasks[dIdx];

            std::int64_t halfDur = origDur / 2;
            setTaskBaseDuration(probeDoc.tasks[dIdx], halfDur);
            PlanGraph gHalf = buildGraph(probeDoc);
            auto rHalf = solveScheduleCore(probeDoc, gHalf, cliWorkers, std::nullopt, rawPins, exactLimit, maxNodes);

            std::int64_t zeroMakespan = baseMakespan;
            if (halfDur == 0 && rHalf && rHalf->sol) {
                zeroMakespan = rHalf->sol->makespan;
            } else {
                setTaskBaseDuration(probeDoc.tasks[dIdx], 0);
                PlanGraph gZero = buildGraph(probeDoc);
                auto rZero = solveScheduleCore(probeDoc, gZero, cliWorkers, std::nullopt, rawPins, exactLimit, maxNodes);
                if (rZero && rZero->sol)
                    zeroMakespan = rZero->sol->makespan;
            }
            probeDoc.tasks[dIdx] = std::move(savedTask);

            std::int64_t halveMakespan = (rHalf && rHalf->sol) ? rHalf->sol->makespan : baseMakespan;
            TaskLeverageRow row;
            row.id = tid;
            row.duration = origDur;
            row.halveDuration = halfDur;
            row.halveMakespan = halveMakespan;
            row.halveSaved = baseMakespan - halveMakespan;
            row.zeroMakespan = zeroMakespan;
            row.zeroSaved = baseMakespan - zeroMakespan;
            row.falseBottleneck = (row.halveSaved <= 0 && row.zeroSaved <= 0);
            taskLeverage.push_back(std::move(row));
        }

        std::sort(taskLeverage.begin(), taskLeverage.end(), [](const TaskLeverageRow& a, const TaskLeverageRow& b) {
            if (a.halveSaved != b.halveSaved)
                return a.halveSaved > b.halveSaved;
            if (a.zeroSaved != b.zeroSaved)
                return a.zeroSaved > b.zeroSaved;
            if (a.duration != b.duration)
                return a.duration > b.duration;
            return a.id < b.id;
        });
        if (taskLeverage.size() > static_cast<std::size_t>(topLimit)) {
            taskLeverage.resize(static_cast<std::size_t>(topLimit));
            taskLeverageTruncated = true;
        }

        for (const std::string& rName : knownResources) {
            std::int64_t holders = 0;
            for (std::size_t v = 0; v < baseG.n; ++v) {
                if (baseRes.inst.dur[v] <= 0)
                    continue;
                const auto& lks = baseG.taskPtr[v]->baseLocks();
                const auto& us = baseG.taskPtr[v]->baseUses();
                if (std::find(lks.begin(), lks.end(), rName) != lks.end() || us.contains(rName))
                    ++holders;
            }
            std::int64_t cap = 1;
            if (auto it = baseDoc.capacities.find(rName); it != baseDoc.capacities.end())
                cap = it->second;
            // A resource held by at most `cap` tasks in the entire graph can never serialize two
            // tasks.
            if (holders <= cap)
                continue;

            PlanDocument noLockDoc = baseDoc;
            removeResourceFromDocument(noLockDoc, rName);
            PlanGraph noLockG = buildGraph(noLockDoc);
            auto rNoLock =
                solveScheduleCore(noLockDoc, noLockG, cliWorkers, std::nullopt, rawPins, exactLimit, maxNodes);
            std::int64_t mWithout = (rNoLock && rNoLock->sol) ? rNoLock->sol->makespan : baseMakespan;
            lockLeverage.push_back({ rName, cap, holders, mWithout, baseMakespan - mWithout });
        }
        std::sort(lockLeverage.begin(), lockLeverage.end(), [](const LockLeverageRow& a, const LockLeverageRow& b) {
            if (a.makespanSaved != b.makespanSaved)
                return a.makespanSaved > b.makespanSaved;
            return a.name < b.name;
        });
    }

    struct WorkerSweepRow {
        std::optional<std::int64_t> workers;
        std::int64_t makespan = 0;
        std::int64_t makespanSaved = 0;
        double utilization = 0.0;
        std::optional<std::int64_t> idleWorkerTime;
        std::optional<std::string> bottleneck;
    };
    std::vector<WorkerSweepRow> workerSweep;
    {
        std::vector<std::optional<std::int64_t>> candidates;
        if (hasCustomSweep) {
            candidates = customWorkerSweep;
        } else if (baseG.n > 0) {
            std::int64_t maxFinite = std::max<std::int64_t>(
                static_cast<std::int64_t>(baseG.n), baseRes.effWorkers.value_or(1));
            std::set<std::int64_t> finiteSet;
            for (std::int64_t w : { std::int64_t{ 1 }, std::int64_t{ 2 }, std::int64_t{ 4 }, std::int64_t{ 8 }, std::int64_t{ 16 } }) {
                if (w <= maxFinite)
                    finiteSet.insert(w);
            }
            if (baseRes.effWorkers)
                finiteSet.insert(*baseRes.effWorkers);
            for (std::int64_t w : finiteSet)
                candidates.push_back(w);
            candidates.push_back(std::nullopt);
        }

        for (const auto& wOpt : candidates) {
            PlanDocument wDoc = baseDoc;
            std::optional<std::int64_t> wCli = wOpt;
            if (!wOpt)
                wDoc.workers.reset();
            auto rW = solveScheduleCore(wDoc, baseG, wCli, std::nullopt, rawPins, exactLimit, maxNodes);
            if (!rW || !rW->sol)
                continue;
            WorkerSweepRow row;
            row.workers = wOpt;
            row.makespan = rW->sol->makespan;
            row.makespanSaved = baseMakespan - rW->sol->makespan;
            row.utilization = rW->utilization;
            row.idleWorkerTime = computeIdleWorkerTime(*rW);
            row.bottleneck = rW->bottleneck;
            workerSweep.push_back(std::move(row));
        }
    }

    if (flagText) {
        std::ostringstream oss;
        oss << "baseline: makespan=" << baseMakespan << " cpm=" << baseCpmMakespan
            << " contentionDelay=" << baseContentionDelay << " totalWork=" << baseRes.totalWork;
        if (baseRes.effWorkers)
            oss << " workers=" << *baseRes.effWorkers;
        else
            oss << " workers=unbounded";
        if (baseIdle)
            oss << " idleWorkerTime=" << *baseIdle;
        if (baseRes.bottleneck)
            oss << " bottleneck=" << *baseRes.bottleneck;
        oss << "\n";

        if (!baseChain.empty()) {
            oss << "limitingChain: ";
            for (std::size_t i = 0; i < baseChain.size(); ++i) {
                if (i)
                    oss << " -> ";
                oss << baseChain[i].id << "[" << baseChain[i].start << ".." << baseChain[i].end << "]";
                if (baseChain[i].blockedBy == "resource" && baseChain[i].resource)
                    oss << "(lock:" << *baseChain[i].resource << ")";
                else if (baseChain[i].blockedBy == "workers")
                    oss << "(workers)";
            }
            oss << "\n";
        }
        if (scenarioOut) {
            oss << "scenario: makespan=" << scenarioOut->res.sol->makespan
                << " saved=" << scenarioOut->makespanSaved << "\n";
        }
        if (!taskLeverage.empty()) {
            oss << "TASK\tDUR\tHALVE_SAVED\tZERO_SAVED\tFALSE_BOTTLENECK\n";
            for (const auto& r : taskLeverage) {
                oss << r.id << "\t" << r.duration << "\t" << r.halveSaved << "\t" << r.zeroSaved << "\t"
                    << (r.falseBottleneck ? "yes" : "no") << "\n";
            }
        }
        if (!lockLeverage.empty()) {
            oss << "LOCK\tCAP\tHOLDERS\tSAVED_IF_REMOVED\n";
            for (const auto& r : lockLeverage)
                oss << r.name << "\t" << r.capacity << "\t" << r.holderTasks << "\t" << r.makespanSaved << "\n";
        }
        say(out, oss.str());
        return 0;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("baseline").beginObject();
    jw.key("status").string(baseRes.status);
    jw.key("method").string(baseRes.method);
    jw.key("makespan").integer(baseMakespan);
    jw.key("cpmMakespan").integer(baseCpmMakespan);
    jw.key("contentionDelay").integer(baseContentionDelay);
    jw.key("totalWork").integer(baseRes.totalWork);
    if (baseRes.effWorkers)
        jw.key("workers").integer(*baseRes.effWorkers);
    else
        jw.key("workers").null();
    jw.key("utilization").number(baseRes.utilization, 4);
    if (baseIdle)
        jw.key("idleWorkerTime").integer(*baseIdle);
    else
        jw.key("idleWorkerTime").null();
    if (baseRes.bottleneck)
        jw.key("bottleneckResource").string(*baseRes.bottleneck);
    else
        jw.key("bottleneckResource").null();
    if (tracePath)
        jw.key("traceTasks").integer(static_cast<std::int64_t>(traceAppliedCount));
    jw.key("limitingChain");
    writeLimitingChainJson(jw, baseChain);
    jw.endObject();

    if (scenarioOut) {
        jw.key("scenario").beginObject();
        jw.key("status").string(scenarioOut->res.status);
        jw.key("method").string(scenarioOut->res.method);
        jw.key("makespan").integer(scenarioOut->res.sol->makespan);
        jw.key("makespanSaved").integer(scenarioOut->makespanSaved);
        jw.key("savedPercent").number(scenarioOut->savedPercent, 2);
        jw.key("cpmMakespan").integer(scenarioOut->cpmMakespan);
        jw.key("contentionDelay").integer(scenarioOut->contentionDelay);
        if (scenarioOut->res.effWorkers)
            jw.key("workers").integer(*scenarioOut->res.effWorkers);
        else
            jw.key("workers").null();
        jw.key("utilization").number(scenarioOut->res.utilization, 4);
        if (scenarioOut->idleWorkerTime)
            jw.key("idleWorkerTime").integer(*scenarioOut->idleWorkerTime);
        else
            jw.key("idleWorkerTime").null();
        if (scenarioOut->res.bottleneck)
            jw.key("bottleneckResource").string(*scenarioOut->res.bottleneck);
        else
            jw.key("bottleneckResource").null();
        jw.key("limitingChain");
        writeLimitingChainJson(jw, scenarioOut->chain);
        jw.key("shiftedTasks").beginArray();
        for (const ShiftedTask& st : scenarioOut->shifted) {
            jw.beginObject()
                .key("id")
                .string(st.id)
                .key("baselineStart")
                .integer(st.baseStart)
                .key("scenarioStart")
                .integer(st.scenStart)
                .key("deltaStart")
                .integer(st.scenStart - st.baseStart)
                .key("baselineEnd")
                .integer(st.baseEnd)
                .key("scenarioEnd")
                .integer(st.scenEnd)
                .endObject();
        }
        jw.endArray();
        jw.endObject();
    } else {
        jw.key("scenario").null();
    }

    jw.key("taskLeverageTruncated").boolean(taskLeverageTruncated);
    jw.key("taskLeverage").beginArray();
    for (const TaskLeverageRow& r : taskLeverage) {
        jw.beginObject()
            .key("id")
            .string(r.id)
            .key("duration")
            .integer(r.duration)
            .key("halveDuration")
            .integer(r.halveDuration)
            .key("halveMakespan")
            .integer(r.halveMakespan)
            .key("halveSaved")
            .integer(r.halveSaved)
            .key("zeroMakespan")
            .integer(r.zeroMakespan)
            .key("zeroSaved")
            .integer(r.zeroSaved)
            .key("falseBottleneck")
            .boolean(r.falseBottleneck)
            .endObject();
    }
    jw.endArray();

    jw.key("lockLeverage").beginArray();
    for (const LockLeverageRow& r : lockLeverage) {
        jw.beginObject()
            .key("name")
            .string(r.name)
            .key("capacity")
            .integer(r.capacity)
            .key("holderTasks")
            .integer(r.holderTasks)
            .key("makespanWithout")
            .integer(r.makespanWithout)
            .key("makespanSaved")
            .integer(r.makespanSaved)
            .endObject();
    }
    jw.endArray();

    jw.key("workerSweep").beginArray();
    for (const WorkerSweepRow& r : workerSweep) {
        jw.beginObject();
        if (r.workers)
            jw.key("workers").integer(*r.workers);
        else
            jw.key("workers").null();
        jw.key("makespan").integer(r.makespan);
        jw.key("makespanSaved").integer(r.makespanSaved);
        jw.key("utilization").number(r.utilization, 4);
        if (r.idleWorkerTime)
            jw.key("idleWorkerTime").integer(*r.idleWorkerTime);
        else
            jw.key("idleWorkerTime").null();
        if (r.bottleneck)
            jw.key("bottleneckResource").string(*r.bottleneck);
        else
            jw.key("bottleneckResource").null();
        jw.endObject();
    }
    jw.endArray();

    jw.endObject();
    say(out, jw.text() + "\n");
    return 0;
}

// --- run: execute each task's command in dependency order ---

constexpr std::string_view kRunUsage =
    "usage: forge plan run [-j|--jobs N] [--keep-going] [--apply] [--trace <file>]\n"
    "                      [--json] [--state-dir <dir>] [--cache <dir>]\n"
    "                      [--cache-max-bytes N] [--reach <id>...] [file|-]\n"
    "\n"
    "Run each task's \"run\" argv (no shell) in the plan file's directory, in\n"
    "dependency order.\n"
    "  -j, --jobs N       at most N tasks at once (default: plan.workers, else\n"
    "                     the logical CPU count)\n"
    "  --keep-going       after a failure, still run every task that does\n"
    "                     not depend on it\n"
    "  --apply            run the tasks; without it, print dispatch order, waves\n"
    "                     and skip decisions, and run and write nothing\n"
    "  --trace <file>     write observed durations in ms as JSONL, read by\n"
    "                     'forge plan whatif --trace'\n"
    "  --json             JSON summary on stdout: status, exitCode,\n"
    "                     durationMs, log, reason per task\n"
    "  --state-dir <dir>  skip state and logs (default: <plan file>.run;\n"
    "                     required for stdin)\n"
    "  --cache <dir>      copy outputs from, and store them in, a cache that every\n"
    "                     plan naming <dir> shares (see the README)\n"
    "  --cache-max-bytes N\n"
    "                     after storing, delete the least recently used cache\n"
    "                     entries beyond N bytes (default 2147483648, 2 GiB)\n"
    "  --reach <id>       run only <id> and its predecessors (repeatable)\n"
    "\n"
    "Task processes die with forge: killing forge kills the running tasks and\n"
    "their descendants (Windows Job Object; Linux process group and PDEATHSIG, see\n"
    "the README).\n"
    "\n"
    "Task fields only run reads: \"run\": [argv...]; \"timeoutMs\": N kills the task's\n"
    "    whole process tree after N ms; \"inputs\" and \"outputs\": [path or glob...],\n"
    "    both or neither, relative to the plan's directory (* ? [set] within a\n"
    "    segment, ** across segments, a directory means every file below it). Such a\n"
    "    task is skipped when a hash of its argv, its input and output patterns, its\n"
    "    depfile and each matched input file's path and bytes equals the hash stored\n"
    "    after its last successful run, every output pattern matches a file, and\n"
    "    every file its depfile named still has the bytes it had. \"depfile\": path\n"
    "    is the Make-format dependency file the command writes (clang -MD -MF path);\n"
    "    \"cache\": false keeps the task out of --cache. A task without \"run\" is a\n"
    "    no-op. Locks, uses and capacities bind as in schedule. Ready tasks start by\n"
    "    least CPM latest start (declared durations, else each task's duration in\n"
    "    its last successful run), then task id. One status line per task goes to\n"
    "    stderr, a failed task's log after it; a task's stdout and stderr go to\n"
    "    <state-dir>/logs/<id>-<hash>.log.\n"
    "Statuses: ok, failed, timeout, skipped, restored (outputs copied from the\n"
    "          cache), noop, blocked (a predecessor failed), not-run (stopped).\n"
    "exit codes: 0 every task ok, skipped, restored or noop; 1 invalid graph or I/O\n"
    "            error; 2 invalid arguments or schema; 3 a task failed, timed out,\n"
    "            was blocked or was not run.\n";

// Files with the FNV-1a hash (Hasher) of their bytes, each named as the plan's directory sees it:
// relative when under it, else absolute.
using HashedFiles = std::vector<std::pair<std::string, std::uint64_t>>;

// The stored result of a task's last successful run with inputs and outputs: its content key, how
// long it took, and each file its depfile named with the bytes the run read.
struct RunStateEntry {
    std::string key;
    std::int64_t durationMs = 0;
    HashedFiles depfile;
};
using RunState = std::map<std::string, RunStateEntry>;

// A hash as Hasher::hex writes it.
std::string hashHex(std::uint64_t hash)
{
    Hasher h;
    h.value = hash;
    return h.hex();
}

// The hash a hashHex string holds; nullopt for any other value.
std::optional<std::uint64_t> parseHashHex(const JsonValue& v)
{
    std::uint64_t hash = 0;
    const std::string& text = v.strVal;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), hash, 16);
    if (!v.isString() || text.size() != 16 || ec != std::errc() || end != text.data() + text.size())
        return std::nullopt;
    return hash;
}

// Reads {"path": "<hashHex>", ...} into files; false when v is anything else.
bool readHashedFiles(const JsonValue& v, HashedFiles& files)
{
    if (!v.isObject())
        return false;
    for (std::size_t i = 0; i < v.objKeys.size(); ++i) {
        auto hash = parseHashHex(v.objVals[i]);
        if (!hash)
            return false;
        files.emplace_back(v.objKeys[i], *hash);
    }
    return true;
}

// Writes files as readHashedFiles reads them.
void writeHashedFiles(JsonWriter& jw, const HashedFiles& files)
{
    jw.beginObject();
    for (const auto& [path, hash] : files)
        jw.key(path).string(hashHex(hash));
    jw.endObject();
}

// Reads <state-dir>/state.json ({"version":1,"tasks":{id:{"key","durationMs","depfile"}}}, depfile
// as readHashedFiles reads it and only for a task that has one); a missing file is an empty state,
// a malformed one a named error.
std::expected<RunState, std::string> loadRunState(const std::string& path)
{
    RunState state;
    std::error_code ec;
    if (!std::filesystem::exists(pathFromUtf8(path), ec))
        return state;
    auto bytes = readFile(path);
    if (!bytes)
        return std::unexpected(bytes.error());
    auto bad = [&](const std::string& why) {
        return std::unexpected(path + ": " + why + " (delete it to run every task again)");
    };
    auto root = parseJsonDetailed(*bytes);
    if (!root || !root->isObject())
        return bad("not a JSON object");
    const JsonValue* version = root->get("version");
    if (!version || !version->isNumber() || version->intOr(0) != 1)
        return bad("unknown state version");
    const JsonValue* tasks = root->get("tasks");
    if (!tasks || !tasks->isObject())
        return bad("'tasks' must be an object");
    for (std::size_t i = 0; i < tasks->objKeys.size(); ++i) {
        const JsonValue& entry = tasks->objVals[i];
        const JsonValue* key = entry.isObject() ? entry.get("key") : nullptr;
        const JsonValue* duration = entry.isObject() ? entry.get("durationMs") : nullptr;
        const JsonValue* depfile = entry.isObject() ? entry.get("depfile") : nullptr;
        RunStateEntry loaded;
        if (!key || !key->isString() || !duration || !duration->isNumber() ||
            (depfile && !readHashedFiles(*depfile, loaded.depfile)))
            return bad("malformed entry for task '" + tasks->objKeys[i] + "'");
        loaded.key = key->strVal;
        loaded.durationMs = duration->intOr(0);
        state[tasks->objKeys[i]] = std::move(loaded);
    }
    return state;
}

std::expected<void, std::string> saveRunState(const std::string& path, const RunState& state)
{
    JsonWriter jw;
    jw.beginObject().key("version").integer(1).key("tasks").beginObject();
    for (const auto& [id, entry] : state) {
        jw.key(id).beginObject().key("key").string(entry.key).key("durationMs").integer(entry.durationMs);
        if (!entry.depfile.empty()) {
            jw.key("depfile");
            writeHashedFiles(jw, entry.depfile);
        }
        jw.endObject();
    }
    jw.endObject().endObject();
    return writeFileAtomically(path, jw.text() + "\n");
}

std::string resolveRunPath(std::string_view base, std::string_view path)
{
    return isAbsolutePath(path) ? std::string(path) : joinPath(base, path);
}

// Every regular file a path or glob names, as the pattern's literal leading segments followed by
// the path below them, sorted bytewise. A pattern without * ? [ names a file, or every file below a
// directory; otherwise the segments from the first one holding a glob character on are matched
// (anchored, ** across segments) against every file below the literal prefix. Directories behind a
// symbolic link are not followed. Nothing matched is an empty list; a listing failure is an error.
std::expected<std::vector<std::string>, std::string> expandRunPattern(std::string_view base, std::string_view pattern)
{
    namespace fs = std::filesystem;
    std::size_t cut = 0;
    bool glob = false;
    for (std::size_t pos = 0;;) {
        std::size_t slash = pattern.find('/', pos);
        std::size_t end = slash == std::string_view::npos ? pattern.size() : slash;
        if (pattern.substr(pos, end - pos).find_first_of("*?[") != std::string_view::npos) {
            glob = true;
            break;
        }
        if (slash == std::string_view::npos)
            break;
        pos = cut = slash + 1;
    }
    std::vector<std::string> found;
    std::string_view prefix = glob ? pattern.substr(0, cut) : pattern;
    fs::path root = pathFromUtf8(prefix.empty() ? std::string(base) : resolveRunPath(base, prefix));
    std::error_code ec;
    fs::file_status status = fs::status(root, ec);
    if (!glob && fs::is_regular_file(status))
        return std::vector<std::string>{ std::string(pattern) };
    if (!fs::is_directory(status))
        return found;

    GrepIgnoreRule rule;
    rule.anchored = true;
    for (std::size_t pos = cut; glob && pos < pattern.size();) {
        std::size_t slash = pattern.find('/', pos);
        std::size_t end = slash == std::string_view::npos ? pattern.size() : slash;
        if (end > pos)
            rule.segments.emplace_back(pattern.substr(pos, end - pos));
        pos = end + 1;
    }
    std::string shown(prefix);
    if (!shown.empty() && shown.back() != '/' && shown.back() != '\\')
        shown += '/';
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code fileEc;
        if (!it->is_regular_file(fileEc))
            continue;
        std::string rel = pathToUtf8(it->path().lexically_relative(root));
        if (glob && grepIgnoreDecision(std::span<const GrepIgnoreRule>(&rule, 1), rel, false) != true)
            continue;
        found.push_back(shown + rel);
    }
    if (ec)
        return std::unexpected("cannot list " + pathToUtf8(root) + ": " + ec.message());
    std::sort(found.begin(), found.end());
    return found;
}

// What a run knows of one file: the FNV-1a hash (Hasher) of its bytes, and its size and last write
// time just before they were read.
struct RunFileRecord {
    std::string error; // why the file could not be read; the other fields mean nothing then
    FileStatMeta stat;
    std::uint64_t hash = 0;
    // The last write time is in an earlier clock tick than the read, so any later write changes it:
    // while the file's size and write time equal stat's, it holds the bytes hashed.
    bool settled = false;
};

// How long a read waits for a file's last write time to fall in an earlier clock tick than now, and
// a task's start for the last write forge knows of: six ticks of Windows' default 15.6 ms clock
// (Linux ticks at 1 to 10 ms). Only a write time ahead of the clock, as after the clock was set
// back, makes the wait run out; the file then reads as unsettled.
constexpr std::chrono::milliseconds kClockTickWait{ 100 };

// Reads and hashes the file at path (absolute, UTF-8) once its last write time is in an earlier
// clock tick than now. mapped: when not null, receives the bytes.
RunFileRecord readRunFile(const std::string& path, MappedFile* mapped = nullptr)
{
    RunFileRecord r;
    const auto deadline = std::chrono::steady_clock::now() + kClockTickWait;
    while (true) {
        const std::int64_t now = currentFileTimeTicks();
        r.stat = statFileMeta(path);
        if (!r.stat.exists) {
            r.error = "does not exist";
            return r;
        }
        r.settled = r.stat.mtimeTicks < now;
        if (r.settled || std::chrono::steady_clock::now() >= deadline)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto bytes = mapFile(path);
    if (!bytes) {
        r.error = bytes.error();
        return r;
    }
    Hasher h;
    h.add(bytes->bytes());
    r.hash = h.value;
    if (mapped != nullptr)
        *mapped = std::move(*bytes);
    return r;
}

// Whether the file at path (absolute) still holds the bytes record hashed and was last written
// before since (a currentFileTimeTicks reading): then a command started at since read those bytes.
bool runFileHeld(const RunFileRecord& record, const std::string& path, std::int64_t since)
{
    if (!record.error.empty() || !record.settled)
        return false;
    const FileStatMeta now = statFileMeta(path);
    return now.exists && now.size == record.stat.size && now.mtimeTicks == record.stat.mtimeTicks &&
           now.mtimeTicks < since;
}

// The files one run reads, each read and hashed at most once however many tasks name it (a header
// that sixty compiles include is read once), until a task of the run writes it. Thread safe: a
// second caller for a file waits for the first one's read.
class RunFiles
{
public:
    // base: the plan's directory, which relative paths are resolved against.
    explicit RunFiles(std::string base) : base_(std::move(base)) {}

    // path (relative to the plan's directory, or absolute) resolved and lexically normalized.
    std::string absolute(std::string_view path) const
    {
        return pathToUtf8(pathFromUtf8(resolveRunPath(base_, path)).lexically_normal());
    }

    // path as the plan's directory sees it: relative with '/' separators when under it, else
    // absolute. The same file in two checkouts thus has one name when it belongs to the checkout.
    std::string shown(std::string_view path) const
    {
        std::string full = absolute(path);
        if (!isPathUnderRoot(full, base_))
            return full;
        std::string root = base_;
        while (root.size() > 1 && (root.back() == '/' || root.back() == '\\'))
            root.pop_back();
        std::string relative = full.size() > root.size() ? full.substr(root.size() + 1) : ".";
        std::replace(relative.begin(), relative.end(), static_cast<char>(std::filesystem::path::preferred_separator), '/');
        return relative;
    }

    // The record of path (relative to the plan's directory, or absolute), read on first use.
    RunFileRecord get(std::string_view path)
    {
        const std::string full = absolute(path);
        std::shared_ptr<Slot> slot;
        {
            std::lock_guard lock(mutex_);
            std::shared_ptr<Slot>& found = slots_[normalizedPath(full)];
            if (!found)
                found = std::make_shared<Slot>();
            slot = found;
        }
        std::call_once(slot->once, [&] { slot->record = readRunFile(full); });
        return slot->record;
    }

    // A task of this run wrote path: the next get reads it again, or returns record when given (the
    // hash of bytes forge has just copied).
    void wrote(std::string_view path, std::optional<RunFileRecord> record = std::nullopt)
    {
        auto slot = std::make_shared<Slot>();
        if (record)
            std::call_once(slot->once, [&] { slot->record = std::move(*record); });
        std::lock_guard lock(mutex_);
        slots_[normalizedPath(absolute(path))] = std::move(slot);
    }

private:
    struct Slot {
        std::once_flag once;
        RunFileRecord record;
    };
    std::string base_;
    std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<Slot>> slots_;
};

// A task's content key, and the input files hashed into it, as expandRunPattern shows them.
struct RunKey {
    std::string key;
    std::vector<std::string> inputs;
};

// A task's content key: Hasher (FNV-1a 64) over a format tag, the argv, the input and output
// patterns, the depfile path, and for each input pattern its matched files' paths (as
// expandRunPattern shows them, relative when the pattern is) and the hashes of their bytes. The
// working directory, environment and the program's own binary are not hashed unless listed as
// inputs, so a plan whose argv and patterns are relative has one key in every checkout of the same
// files. An input pattern that matches no file is an error: a mistyped input would otherwise never
// invalidate the skip.
std::expected<RunKey, std::string> runTaskKey(std::string_view base, const PlanTask& t, RunFiles& files)
{
    Hasher h;
    auto addList = [&](const std::vector<std::string>& items) {
        h.add(static_cast<std::uint64_t>(items.size()));
        for (const std::string& item : items)
            h.add(std::string_view(item));
    };
    h.add(std::string_view("forge plan run key 2"));
    addList(t.run);
    addList(t.inputs);
    addList(t.outputs);
    h.add(std::string_view(t.depfile));
    RunKey result;
    for (const std::string& pattern : t.inputs) {
        auto matched = expandRunPattern(base, pattern);
        if (!matched)
            return std::unexpected(matched.error());
        if (matched->empty())
            return std::unexpected("input '" + pattern + "' matches no file");
        addList(*matched);
        for (std::string& file : *matched) {
            RunFileRecord record = files.get(file);
            if (!record.error.empty())
                return std::unexpected("cannot read input '" + file + "': " + record.error);
            h.add(record.hash);
            result.inputs.push_back(std::move(file));
        }
    }
    result.key = h.hex();
    return result;
}

// Why the first of recorded whose file no longer has its recorded bytes makes a task run; "" when
// every one has them.
std::string changedDepfileReason(const HashedFiles& recorded, RunFiles& files)
{
    for (const auto& [path, hash] : recorded) {
        RunFileRecord now = files.get(path);
        if (!now.error.empty())
            return "depfile prerequisite '" + path + "': " + now.error;
        if (now.hash != hash)
            return "depfile prerequisite '" + path + "' changed";
    }
    return {};
}

// The first output pattern that matches no file; empty when every one matches.
std::expected<std::string, std::string> missingRunOutput(std::string_view base, const PlanTask& t)
{
    for (const std::string& pattern : t.outputs) {
        auto files = expandRunPattern(base, pattern);
        if (!files)
            return std::unexpected(files.error());
        if (files->empty())
            return pattern;
    }
    return std::string();
}

// <id, unsafe bytes as '_', first 48 bytes>-<Hasher of the whole id>.log: distinct for distinct ids
// even where the file system folds case, and never a reserved device name such as con or nul.
std::string runLogName(std::string_view id)
{
    std::string name;
    for (char c : id.substr(0, 48)) {
        bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                    c == '_' || c == '.';
        name += safe ? c : '_';
    }
    Hasher h;
    h.add(id);
    return name + "-" + h.hex() + ".log";
}

// Why a task with a stored entry must run again, or "" when its last successful run still holds:
// the same key, every output pattern matching a file, and every depfile prerequisite with its
// recorded bytes.
std::expected<std::string, std::string> runStaleReason(std::string_view base, const PlanTask& t,
                                                       const RunStateEntry& stored, const std::string& key, RunFiles& files)
{
    if (stored.key != key)
        return std::string("argv or inputs changed since the last successful run");
    auto missing = missingRunOutput(base, t);
    if (!missing)
        return std::unexpected(missing.error());
    if (!missing->empty())
        return "output '" + *missing + "' matches no file";
    return changedDepfileReason(stored.depfile, files);
}

// Writes bytes to the file at path (UTF-8), replacing any there.
std::expected<void, std::string> writeWholeFile(const std::string& path, std::string_view bytes)
{
    std::ofstream out(pathFromUtf8(path), std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out)
        return std::unexpected("cannot write " + path);
    return {};
}

// One entry of a --cache store, <cache>/<key>/<variant>/: each output in a file named by its index,
// and entry.json, which lists them (path as the plan's directory sees it, hash, last write time)
// with the run's duration and the depfile prerequisites the outputs were built from. variant is the
// hash of those prerequisites, so a key holds one entry for each set of header contents it was
// built with.
struct CacheEntry {
    struct Output {
        std::string path;
        std::uint64_t hash = 0;
        std::int64_t mtimeTicks = 0;
    };
    std::string dir;
    std::int64_t durationMs = 0;
    std::vector<Output> outputs;
    HashedFiles depfile;
};

// The entry in dir, or nullopt when its entry.json is missing or malformed.
std::optional<CacheEntry> readCacheEntry(const std::string& dir)
{
    auto text = readFile(joinPath(dir, "entry.json"));
    if (!text)
        return std::nullopt;
    auto root = parseJsonDetailed(*text);
    if (!root || !root->isObject())
        return std::nullopt;
    const JsonValue* version = root->get("version");
    const JsonValue* duration = root->get("durationMs");
    const JsonValue* outputs = root->get("outputs");
    const JsonValue* depfile = root->get("depfile");
    CacheEntry entry;
    entry.dir = dir;
    if (!version || version->intOr(0) != 1 || !duration || !duration->isNumber() || !outputs || !outputs->isArray() ||
        !depfile || !readHashedFiles(*depfile, entry.depfile))
        return std::nullopt;
    entry.durationMs = duration->intOr(0);
    for (const JsonValue& output : outputs->arrVal) {
        const JsonValue* path = output.isObject() ? output.get("path") : nullptr;
        const JsonValue* hash = output.isObject() ? output.get("hash") : nullptr;
        const JsonValue* mtime = output.isObject() ? output.get("mtime") : nullptr;
        auto parsed = hash ? parseHashHex(*hash) : std::nullopt;
        if (!path || !path->isString() || !parsed || !mtime || !mtime->isNumber())
            return std::nullopt;
        entry.outputs.push_back({ path->strVal, *parsed, mtime->intOr(0) });
    }
    return entry;
}

// Moves the entry directory dir out of the store, then deletes it, so a reader finds all of it or
// none; then the key's directory, once empty. Returns false when dir could not be moved (Windows: a
// file in it is open).
bool removeCacheEntry(const std::string& cacheDir, const std::string& dir)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path doomed = pathFromUtf8(joinPath(joinPath(cacheDir, "tmp"), uniqueSuffix()));
    fs::create_directories(doomed.parent_path(), ec);
    fs::rename(pathFromUtf8(dir), doomed, ec);
    if (ec)
        return false;
    fs::remove_all(doomed, ec);
    fs::remove(pathFromUtf8(dir).parent_path(), ec);
    return true;
}

// The entry stored under key whose depfile prerequisites all have their recorded bytes here.
std::optional<CacheEntry> findCacheEntry(const std::string& cacheDir, const std::string& key, RunFiles& files)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    for (fs::directory_iterator it(pathFromUtf8(joinPath(cacheDir, key)), ec), end; !ec && it != end; it.increment(ec)) {
        auto entry = readCacheEntry(pathToUtf8(it->path()));
        if (entry && changedDepfileReason(entry->depfile, files).empty())
            return entry;
    }
    return std::nullopt;
}

// Copies entry's outputs into place, each through a temporary file beside it that is checked
// against its stored hash and given its stored last write time before the rename, so an output is
// either whole or untouched. An output that would land outside the plan's directory (base) is an
// error.
std::expected<void, std::string> restoreCacheEntry(const CacheEntry& entry, const std::string& base, RunFiles& files)
{
    namespace fs = std::filesystem;
    for (std::size_t i = 0; i < entry.outputs.size(); ++i) {
        const CacheEntry::Output& output = entry.outputs[i];
        const std::string target = files.absolute(output.path);
        if (isAbsolutePath(output.path) || !isPathUnderRoot(target, base))
            return std::unexpected("stored output '" + output.path + "' is outside the plan's directory");
        auto bytes = mapFile(joinPath(entry.dir, std::to_string(i)));
        if (!bytes)
            return std::unexpected(bytes.error());
        Hasher h;
        h.add(bytes->bytes());
        if (h.value != output.hash)
            return std::unexpected("stored output '" + output.path + "' lost its recorded bytes");
        std::error_code ec;
        fs::create_directories(pathFromUtf8(target).parent_path(), ec);
        const std::string temp = target + ".forge-" + uniqueSuffix() + ".tmp";
        auto written = writeWholeFile(temp, bytes->bytes());
        if (written)
            fs::last_write_time(pathFromUtf8(temp), fs::file_time_type(fs::file_time_type::duration(output.mtimeTicks)), ec);
        if (written && !ec)
            fs::rename(pathFromUtf8(temp), pathFromUtf8(target), ec);
        if (!written || ec) {
            std::error_code ignored;
            fs::remove(pathFromUtf8(temp), ignored);
            return std::unexpected("cannot restore '" + output.path + "': " + (written ? ec.message() : written.error()));
        }
        RunFileRecord record;
        record.stat = statFileMeta(target);
        record.hash = output.hash;
        record.settled = record.stat.exists && record.stat.mtimeTicks < currentFileTimeTicks();
        files.wrote(output.path, std::move(record));
    }
    return {};
}

// Stores t's outputs under key with the run's duration and the depfile prerequisites it read,
// unless an entry for those prerequisites is there already (then only marks it used): written under
// <cache>/tmp/ and renamed into place, so no reader sees part of an entry, and never changed after.
// Returns whether it added an entry; an output outside the plan's directory (base) is an error.
std::expected<bool, std::string> storeCacheEntry(const std::string& cacheDir, const std::string& key,
                                                 const std::string& base, const PlanTask& t, std::int64_t durationMs,
                                                 const HashedFiles& depfile, RunFiles& files)
{
    namespace fs = std::filesystem;
    std::vector<std::string> outputs;
    for (const std::string& pattern : t.outputs) {
        auto matched = expandRunPattern(base, pattern);
        if (!matched)
            return std::unexpected(matched.error());
        for (const std::string& file : *matched) {
            if (isAbsolutePath(file) || !isPathUnderRoot(files.absolute(file), base))
                return std::unexpected("output '" + file + "' is outside the plan's directory");
            outputs.push_back(files.shown(file));
        }
    }
    Hasher variant;
    for (const auto& [path, hash] : depfile) {
        variant.add(std::string_view(path));
        variant.add(hash);
    }
    const std::string keyDir = joinPath(cacheDir, key);
    const std::string entryDir = joinPath(keyDir, variant.hex());
    std::error_code ec;
    if (fs::exists(pathFromUtf8(joinPath(entryDir, "entry.json")), ec)) {
        fs::last_write_time(pathFromUtf8(joinPath(entryDir, "entry.json")), fs::file_time_type::clock::now(), ec);
        return false;
    }
    const std::string temp = joinPath(joinPath(cacheDir, "tmp"), uniqueSuffix());
    const std::string tempEntry = joinPath(temp, variant.hex());
    // The temporary directory must be new: a store sharing it would mix its files into this entry.
    fs::create_directories(pathFromUtf8(joinPath(cacheDir, "tmp")), ec);
    if (ec || !fs::create_directory(pathFromUtf8(temp), ec))
        return std::unexpected("cannot create " + temp + ": " + (ec ? ec.message() : "it already exists"));
    auto fail = [&](std::string why) -> std::expected<bool, std::string> {
        std::error_code ignored;
        fs::remove_all(pathFromUtf8(temp), ignored);
        return std::unexpected(std::move(why));
    };
    if (!fs::create_directory(pathFromUtf8(tempEntry), ec))
        return fail("cannot create " + tempEntry + ": " + ec.message());
    JsonWriter jw;
    jw.beginObject().key("version").integer(1).key("durationMs").integer(durationMs).key("outputs").beginArray();
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        MappedFile bytes;
        RunFileRecord record = readRunFile(files.absolute(outputs[i]), &bytes);
        if (!record.error.empty())
            return fail("cannot read output '" + outputs[i] + "': " + record.error);
        if (auto written = writeWholeFile(joinPath(tempEntry, std::to_string(i)), bytes.bytes()); !written)
            return fail(written.error());
        jw.beginObject().key("path").string(outputs[i]).key("hash").string(hashHex(record.hash));
        jw.key("mtime").integer(record.stat.mtimeTicks).endObject();
        files.wrote(outputs[i], std::move(record));
    }
    jw.endArray().key("depfile");
    writeHashedFiles(jw, depfile);
    jw.endObject();
    if (auto written = writeWholeFile(joinPath(tempEntry, "entry.json"), jw.text() + "\n"); !written)
        return fail(written.error());
    // The key's directory appears whole with its first entry; a later entry is moved in beside it.
    // A rename that fails stores nothing: another run stored the entry first, or evicted the key
    // meanwhile.
    fs::rename(pathFromUtf8(temp), pathFromUtf8(keyDir), ec);
    if (ec) {
        ec.clear();
        fs::rename(pathFromUtf8(tempEntry), pathFromUtf8(entryDir), ec);
    }
    std::error_code ignored;
    fs::remove_all(pathFromUtf8(temp), ignored);
    return !ec;
}

// While the store holds more than maxBytes, deletes the entries least recently stored or restored
// (entry.json's last write time). Also deletes what runs killed over a day ago left in
// <cache>/tmp/: a store takes seconds, so no live one is that old.
void evictCache(const std::string& cacheDir, std::int64_t maxBytes)
{
    namespace fs = std::filesystem;
    struct Found {
        fs::file_time_type used;
        std::uintmax_t bytes = 0;
        std::string dir;
    };
    std::vector<Found> entries;
    std::uintmax_t total = 0;
    std::error_code ec;
    for (fs::directory_iterator key(pathFromUtf8(cacheDir), ec), end; !ec && key != end; key.increment(ec)) {
        std::error_code listEc;
        if (key->path().filename() == "tmp") {
            for (fs::directory_iterator left(key->path(), listEc), none; !listEc && left != none; left.increment(listEc)) {
                std::error_code oldEc;
                auto written = fs::last_write_time(left->path(), oldEc);
                if (!oldEc && fs::file_time_type::clock::now() - written > std::chrono::hours(24))
                    fs::remove_all(left->path(), oldEc);
            }
            continue;
        }
        for (fs::directory_iterator variant(key->path(), listEc), none; !listEc && variant != none; variant.increment(listEc)) {
            std::error_code fileEc;
            Found found{ fs::last_write_time(variant->path() / "entry.json", fileEc), 0, pathToUtf8(variant->path()) };
            if (fileEc)
                continue; // being stored or removed
            for (fs::directory_iterator file(variant->path(), fileEc), last; !fileEc && file != last; file.increment(fileEc)) {
                std::error_code sizeEc;
                const std::uintmax_t size = file->file_size(sizeEc);
                found.bytes += sizeEc ? 0 : size;
            }
            total += found.bytes;
            entries.push_back(std::move(found));
        }
    }
    std::sort(entries.begin(), entries.end(), [](const Found& a, const Found& b) { return a.used < b.used; });
    for (const Found& entry : entries) {
        if (total <= static_cast<std::uintmax_t>(maxBytes))
            break;
        if (removeCacheEntry(cacheDir, entry.dir))
            total -= entry.bytes;
    }
}

// What every task of one run shares.
struct RunShared {
    std::string base; // the plan's directory, every task's working directory
    RunFiles files;
    std::optional<std::string> cacheDir;
    std::atomic<bool> stored = false; // a store added an entry, so the cache may be over its cap
    // The clock after the latest write forge knows of: the run's start, then each run task's exit.
    // A task starts in a later clock tick, so a file last written at or after its start was written
    // while it ran (currentFileTimeTicks: no write has an earlier time than a reading before it).
    std::atomic<std::int64_t> lastWrite = 0;

    RunShared(std::string dir, std::optional<std::string> cache)
        : base(dir), files(std::move(dir)), cacheDir(std::move(cache)), lastWrite(currentFileTimeTicks())
    {
    }

    // Waits until the clock is in a later tick than lastWrite (kClockTickWait at most) and returns
    // it.
    std::int64_t startTick() const
    {
        const auto deadline = std::chrono::steady_clock::now() + kClockTickWait;
        std::int64_t now = currentFileTimeTicks();
        while (now <= lastWrite.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            now = currentFileTimeTicks();
        }
        return now;
    }

    void wroteUntil(std::int64_t tick)
    {
        std::int64_t seen = lastWrite.load();
        while (seen < tick && !lastWrite.compare_exchange_weak(seen, tick)) {
        }
    }
};

// The files t's depfile names, each with the hash of its bytes, as the plan's directory sees them,
// sorted; then the depfile is deleted, as ninja does. A missing or malformed depfile, or a named
// file that does not exist, is an error.
std::expected<HashedFiles, std::string> readRunDepfile(const PlanTask& t, RunFiles& files)
{
    const std::string path = files.absolute(t.depfile);
    auto text = readFile(path);
    if (!text)
        return std::unexpected("depfile '" + t.depfile + "' was not written: " + text.error());
    auto names = parseDependencyFile(*text);
    if (!names)
        return std::unexpected("depfile '" + t.depfile + "': " + names.error());
    std::error_code ec;
    std::filesystem::remove(pathFromUtf8(path), ec);
    HashedFiles recorded;
    for (const std::string& name : *names) {
        std::string shown = files.shown(name);
        RunFileRecord record = files.get(shown);
        if (!record.error.empty())
            return std::unexpected("depfile '" + t.depfile + "' names '" + name + "': " + record.error);
        recorded.emplace_back(std::move(shown), record.hash);
    }
    std::sort(recorded.begin(), recorded.end());
    recorded.erase(std::unique(recorded.begin(), recorded.end()), recorded.end());
    return recorded;
}

// The first of inputs and depfile's files that no longer holds the bytes this run hashed, or was
// written at or after since; "" when every one holds.
std::string firstUnheldFile(const std::vector<std::string>& inputs, const HashedFiles& depfile, RunFiles& files,
                            std::int64_t since)
{
    for (const std::string& name : inputs) {
        if (!runFileHeld(files.get(name), files.absolute(name), since))
            return name;
    }
    for (const auto& [name, hash] : depfile) {
        if (!runFileHeld(files.get(name), files.absolute(name), since))
            return name;
    }
    return {};
}

struct RunOutcome {
    std::string status; // empty until decided
    std::optional<int> exitCode;
    std::optional<std::int64_t> durationMs;
    std::string reason;
    std::string key; // content key computed this run; empty without inputs/outputs
    bool hasLog = false;
    // ok or restored, and every file read still holds the bytes hashed: the state records key,
    // durationMs and depfile.
    bool record = false;
    HashedFiles depfile;
};

// One task on its worker thread: skip it when its last successful run still holds, else restore its
// outputs when the cache has an entry for them, else run its argv with stdout and stderr going to
// logPath. A successful run is recorded, and stored, only when every file it read still holds the
// bytes hashed and was not written while it ran. Durations are wall time from spawn to exit,
// rounded up to whole ms. A relative program path holding a separator is resolved against the
// plan's directory (CreateProcessW and posix_spawnp would otherwise disagree on what it is relative
// to).
RunOutcome executeRunTask(const PlanTask& t, RunShared& run, const std::optional<RunStateEntry>& stored,
                          const std::string& logPath)
{
    RunOutcome o;
    std::error_code ec;
    std::vector<std::string> inputs;
    if (t.hasIo) {
        auto key = runTaskKey(run.base, t, run.files);
        if (!key) {
            o.status = "failed";
            o.reason = key.error();
            return o;
        }
        o.key = key->key;
        inputs = std::move(key->inputs);
        if (stored) {
            auto stale = runStaleReason(run.base, t, *stored, o.key, run.files);
            if (!stale) {
                o.status = "failed";
                o.reason = stale.error();
                return o;
            }
            if (stale->empty()) {
                o.status = "skipped";
                o.reason = "argv, inputs and outputs unchanged";
                o.durationMs = stored->durationMs;
                o.hasLog = std::filesystem::exists(pathFromUtf8(logPath), ec);
                return o;
            }
        }
        if (run.cacheDir && t.cache) {
            if (auto entry = findCacheEntry(*run.cacheDir, o.key, run.files)) {
                if (restoreCacheEntry(*entry, run.base, run.files)) {
                    std::filesystem::last_write_time(pathFromUtf8(joinPath(entry->dir, "entry.json")),
                                                     std::filesystem::file_time_type::clock::now(), ec);
                    o.status = "restored";
                    o.reason = "outputs copied from the cache";
                    o.durationMs = entry->durationMs;
                    o.depfile = std::move(entry->depfile);
                    o.record = firstUnheldFile(inputs, o.depfile, run.files, std::numeric_limits<std::int64_t>::max()).empty();
                    return o;
                }
                // An output could not be restored (a stored one lost its recorded bytes, or its
                // target could not be replaced): the entry goes, and the task runs and stores it
                // again.
                removeCacheEntry(*run.cacheDir, entry->dir);
            }
        }
    }
    // A depfile left by an earlier run would name another run's files.
    if (!t.depfile.empty())
        std::filesystem::remove(pathFromUtf8(run.files.absolute(t.depfile)), ec);

    std::string program = t.run[0];
    if (program.find_first_of("/\\") != std::string::npos && !isAbsolutePath(program))
        program = joinPath(run.base, program);
    ProcessControl control;
    control.outputPath = logPath;
    control.killWithParent = true;
    if (t.timeoutMs)
        control.timeoutMs = static_cast<std::uint64_t>(*t.timeoutMs);
    const std::int64_t started = run.startTick();
    auto start = std::chrono::steady_clock::now();
    auto result = runProcess(program, std::span<const std::string>(t.run).subspan(1), {}, run.base, {}, control);
    run.wroteUntil(currentFileTimeTicks());
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
    o.durationMs = (us + 999) / 1000;
    o.hasLog = std::filesystem::exists(pathFromUtf8(logPath), ec);
    for (const std::string& pattern : t.outputs) {
        if (auto matched = expandRunPattern(run.base, pattern)) {
            for (const std::string& file : *matched)
                run.files.wrote(file);
        }
    }
    if (!result) {
        o.status = "failed";
        o.reason = result.error();
        return o;
    }
    if (result->timedOut) {
        o.status = "timeout";
        o.reason = "process tree killed after timeoutMs " + std::to_string(*t.timeoutMs);
        return o;
    }
    o.exitCode = result->exitCode;
    if (result->exitCode != 0) {
        o.status = "failed";
        o.reason = "exit code " + std::to_string(result->exitCode);
        return o;
    }
    if (t.hasIo) {
        auto missing = missingRunOutput(run.base, t);
        if (!missing || !missing->empty()) {
            o.status = "failed";
            o.reason = missing ? "declared output '" + *missing + "' matches no file after the run" : missing.error();
            return o;
        }
        if (!t.depfile.empty()) {
            auto read = readRunDepfile(t, run.files);
            if (!read) {
                o.status = "failed";
                o.reason = read.error();
                return o;
            }
            o.depfile = std::move(*read);
        }
        if (std::string unheld = firstUnheldFile(inputs, o.depfile, run.files, started); !unheld.empty()) {
            o.reason = "not recorded: '" + unheld + "' changed while the task ran or after forge hashed it";
        } else {
            o.record = true;
            if (run.cacheDir && t.cache) {
                auto added = storeCacheEntry(*run.cacheDir, o.key, run.base, t, *o.durationMs, o.depfile, run.files);
                if (!added)
                    o.reason = "not stored in the cache: " + added.error();
                else if (*added)
                    run.stored = true;
            }
        }
    }
    o.status = "ok";
    return o;
}

bool runSucceeded(const RunOutcome& o)
{
    return o.status == "ok" || o.status == "skipped" || o.status == "restored" || o.status == "noop";
}

// Without --apply: the serial dispatch order (the exact start order at -j 1 when every task
// succeeds), the waves, and each task's decision from the files as they are now: run, skip, restore
// (from the cache), noop, error, or pending (a predecessor will run first and may change its
// inputs).
int runPlanDry(const PlanGraph& g, const std::vector<std::size_t>& order, RunShared& run, const RunState& state,
               bool json, Sink out)
{
    const std::size_t n = g.n;
    std::vector<std::string> decision(n);
    std::vector<std::string> reason(n);
    for (std::size_t v : g.topoOrder) {
        const PlanTask& t = *g.taskPtr[v];
        if (t.run.empty()) {
            decision[v] = "noop";
            continue;
        }
        if (!t.hasIo) {
            decision[v] = "run";
            reason[v] = "no inputs/outputs declared";
            continue;
        }
        std::optional<std::size_t> upstream;
        for (std::size_t p : g.preds[v]) {
            if (decision[p] != "skip" && decision[p] != "noop") {
                upstream = p;
                break;
            }
        }
        auto stored = state.find(t.id);
        const bool cached = run.cacheDir && t.cache;
        if (stored == state.end() && !cached) {
            decision[v] = "run";
            reason[v] = "no previous successful run";
        } else if (upstream) {
            decision[v] = "pending";
            reason[v] = "decided after predecessor '" + g.taskPtr[*upstream]->id + "' runs";
        } else if (auto key = runTaskKey(run.base, t, run.files); !key) {
            decision[v] = "error";
            reason[v] = key.error();
        } else {
            auto stale = stored == state.end() ? std::string("no previous successful run")
                                               : runStaleReason(run.base, t, stored->second, key->key, run.files);
            if (!stale) {
                decision[v] = "error";
                reason[v] = stale.error();
            } else if (stale->empty()) {
                decision[v] = "skip";
                reason[v] = "argv, inputs and outputs unchanged";
            } else if (cached && findCacheEntry(*run.cacheDir, key->key, run.files)) {
                decision[v] = "restore";
                reason[v] = "the cache holds outputs built from these files";
            } else {
                decision[v] = "run";
                reason[v] = *stale;
            }
        }
    }
    WaveLayout layout = computeWaves(g, std::vector<bool>(n, false));

    if (!json) {
        std::string text = "order:";
        for (std::size_t v : order)
            text += " " + g.taskPtr[v]->id;
        text += "\n";
        for (std::size_t w = 0; w < layout.waves.size(); ++w) {
            text += "wave " + std::to_string(w) + ":";
            for (std::size_t v : layout.waves[w])
                text += " " + g.taskPtr[v]->id;
            text += "\n";
        }
        for (std::size_t v : order)
            text += g.taskPtr[v]->id + "  " + decision[v] + (reason[v].empty() ? "" : "  " + reason[v]) + "\n";
        say(out, text);
        return 0;
    }
    JsonWriter jw;
    jw.beginObject().key("dryRun").boolean(true).key("order").beginArray();
    for (std::size_t v : order)
        jw.string(g.taskPtr[v]->id);
    jw.endArray().key("waves").beginArray();
    for (const auto& wave : layout.waves) {
        jw.beginArray();
        for (std::size_t v : wave)
            jw.string(g.taskPtr[v]->id);
        jw.endArray();
    }
    jw.endArray().key("tasks").beginArray();
    for (std::size_t v : order)
        jw.beginObject().key("id").string(g.taskPtr[v]->id).key("decision").string(decision[v]).key("reason").string(reason[v]).endObject();
    jw.endArray().endObject();
    say(out, jw.text() + "\n");
    return 0;
}

int cmdRun(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    std::optional<std::int64_t> cliJobs;
    bool keepGoing = false;
    bool apply = false;
    bool json = false;
    std::optional<std::string> tracePath;
    std::optional<std::string> stateDirArg;
    std::optional<std::string> cacheArg;
    // 2 GiB: about seven of Forge's own builds (README "forge plan", --cache).
    std::int64_t cacheMaxBytes = std::int64_t{ 2 } << 30;
    std::vector<std::string> reachIds;
    std::optional<std::string_view> fileArg;
    bool endOfFlags = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out, std::string(kRunUsage));
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.starts_with("-") && a != "-") {
            std::string_view val;
            std::string ferr;
            if (a == "-j" || (a.size() > 2 && a.starts_with("-j"))) {
                if (a == "-j" && i + 1 >= args.size()) {
                    say(err, "forge plan run: missing value for -j\n");
                    return 2;
                }
                auto j = parseCliInt64(a == "-j" ? args[++i] : a.substr(2), "-j", 1);
                if (!j) {
                    say(err, "forge plan run: " + j.error() + "\n");
                    return 2;
                }
                cliJobs = *j;
            } else if (matchFlagValue(args, i, "--jobs", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan run: " + ferr + "\n");
                    return 2;
                }
                auto j = parseCliInt64(val, "--jobs", 1);
                if (!j) {
                    say(err, "forge plan run: " + j.error() + "\n");
                    return 2;
                }
                cliJobs = *j;
            } else if (a == "--keep-going") {
                keepGoing = true;
            } else if (a == "--apply") {
                apply = true;
            } else if (a == "--json") {
                json = true;
            } else if (matchIntFlag(args, i, "--cache-max-bytes", 1, cacheMaxBytes, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan run: " + ferr + "\n");
                    return 2;
                }
            } else if (matchFlagValue(args, i, "--trace", val, ferr) || matchFlagValue(args, i, "--state-dir", val, ferr) ||
                       matchFlagValue(args, i, "--cache", val, ferr) || matchFlagValue(args, i, "--reach", val, ferr)) {
                if (!ferr.empty()) {
                    say(err, "forge plan run: " + ferr + "\n");
                    return 2;
                }
                if (val.empty()) {
                    say(err, "forge plan run: empty value for " + std::string(a.substr(0, a.find('='))) + "\n");
                    return 2;
                }
                if (a.starts_with("--trace"))
                    tracePath = std::string(val);
                else if (a.starts_with("--state-dir"))
                    stateDirArg = std::string(val);
                else if (a.starts_with("--cache"))
                    cacheArg = std::string(val);
                else
                    reachIds.emplace_back(val);
            } else if (auto retired = retiredOption("plan run", a)) {
                say(err, "forge plan run: " + *retired + "\n");
                return 2;
            } else {
                say(err, "forge plan run: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        if (fileArg) {
            say(err, "forge plan run: unexpected extra argument '" + std::string(a) + "'\n");
            return 2;
        }
        fileArg = a;
    }
    const bool fromStdin = !fileArg || *fileArg == "-";
    if (fromStdin && !stateDirArg) {
        say(err, "forge plan run: a plan read from stdin needs --state-dir\n");
        return 2;
    }

    auto loaded = loadValidatedPlan(fileArg, io, true, reachIds);
    if (!loaded) {
        say(err, loaded.error().second);
        return loaded.error().first;
    }
    const PlanDocument& doc = loaded->doc;
    const PlanGraph& g = loaded->graph;
    const std::size_t n = g.n;

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path planDir = fromStdin ? fs::current_path(ec) : fs::absolute(pathFromUtf8(*fileArg), ec).parent_path();
    std::optional<std::string> cacheDir;
    if (cacheArg && !ec)
        cacheDir = pathToUtf8(fs::absolute(pathFromUtf8(*cacheArg), ec).lexically_normal());
    if (ec) {
        say(err, "forge plan run: cannot resolve the plan's or the cache's directory: " + ec.message() + "\n");
        return 1;
    }
    RunShared run(pathToUtf8(planDir.lexically_normal()), cacheDir);
    const std::string stateDir = stateDirArg ? *stateDirArg : std::string(*fileArg) + ".run";
    const std::string statePath = joinPath(stateDir, "state.json");
    const std::string logDir = joinPath(stateDir, "logs");
    auto state = loadRunState(statePath);
    if (!state) {
        say(err, "forge plan run: " + state.error() + "\n");
        return 1;
    }
    const std::int64_t jobs =
        cliJobs ? *cliJobs : doc.workers ? *doc.workers
                                         : static_cast<std::int64_t>(std::max(1u, std::thread::hardware_concurrency()));

    // Dispatch priority among ready tasks: least CPM latest start (the task with the least slack
    // before it delays the whole plan), then canonical index (task id). The durations are the
    // declared ones; when no task declares one, each task's duration in its last successful run, a
    // task without one counting as the longest and a task without a command as 0, so the longest
    // compiles start first.
    std::vector<std::int64_t> durations(n);
    bool declared = false;
    std::int64_t longest = 1;
    for (std::size_t v = 0; v < n; ++v) {
        declared = declared || g.taskPtr[v]->hasDuration || g.taskPtr[v]->hasModes;
        if (auto s = state->find(g.taskPtr[v]->id); s != state->end())
            longest = std::max(longest, s->second.durationMs);
    }
    for (std::size_t v = 0; v < n; ++v) {
        const PlanTask& t = *g.taskPtr[v];
        auto s = state->find(t.id);
        durations[v] = declared            ? t.baseDuration()
                       : t.run.empty()     ? 0
                       : s != state->end() ? std::max<std::int64_t>(1, s->second.durationMs)
                                           : longest;
    }
    auto cpm = computeCpm(g, durations);
    if (!cpm) {
        say(err, "forge plan run: " + cpm.error() + "\n");
        return 1;
    }
    auto before = [&](std::size_t a, std::size_t b) { return std::tie(cpm->ls[a], a) < std::tie(cpm->ls[b], b); };
    std::vector<std::size_t> remPreds(n);
    std::set<std::size_t, decltype(before)> ready(before);
    auto resetReady = [&] {
        ready.clear();
        for (std::size_t v = 0; v < n; ++v) {
            remPreds[v] = g.preds[v].size();
            if (remPreds[v] == 0)
                ready.insert(v);
        }
    };

    if (!apply) {
        resetReady();
        std::vector<std::size_t> order;
        while (!ready.empty()) {
            std::size_t v = *ready.begin();
            ready.erase(ready.begin());
            order.push_back(v);
            for (std::size_t w : g.succs[v]) {
                if (--remPreds[w] == 0)
                    ready.insert(w);
            }
        }
        int code = runPlanDry(g, order, run, *state, json, out);
        say(err, "forge plan run: preview, nothing run; --apply runs the tasks\n");
        return code;
    }

    fs::create_directories(pathFromUtf8(logDir), ec);
    if (ec) {
        say(err, "forge plan run: cannot create " + logDir + ": " + ec.message() + "\n");
        return 1;
    }

    ScheduleInstance model;
    model.g = &g;
    std::vector<bool> holds(n);
    for (std::size_t v = 0; v < n; ++v)
        holds[v] = !g.taskPtr[v]->run.empty();
    fillResourceModel(model, doc, g, jobs, holds);
    std::vector<std::int64_t> inUse(model.resources.size(), 0);
    auto fits = [&](std::size_t v) {
        for (auto [r, req] : model.taskRes[v]) {
            if (inUse[r] + req > model.resources[r].cap)
                return false;
        }
        return true;
    };
    auto take = [&](std::size_t v, std::int64_t sign) {
        for (auto [r, req] : model.taskRes[v])
            inUse[r] += sign * req;
    };

    std::vector<RunOutcome> outcome(n);
    std::vector<std::string> logPath(n);
    for (std::size_t v = 0; v < n; ++v)
        logPath[v] = joinPath(logDir, runLogName(g.taskPtr[v]->id));
    std::mutex mutex;
    std::condition_variable finishedChanged;
    std::vector<std::pair<std::size_t, RunOutcome>> finished;
    std::vector<std::thread> threads(n);
    std::size_t running = 0;
    std::size_t completed = 0;
    bool stop = false;
    std::string stateError;
    const auto wallStart = std::chrono::steady_clock::now();

    auto report = [&](std::size_t v) {
        const RunOutcome& o = outcome[v];
        std::string details = o.reason;
        if (o.durationMs && o.status != "skipped" && o.status != "restored" && o.status != "noop")
            details += (details.empty() ? "" : ", ") + std::to_string(*o.durationMs) + " ms";
        std::string line = "forge plan run: [" + std::to_string(completed) + "/" + std::to_string(n) + "] " + o.status +
                           " " + g.taskPtr[v]->id + (details.empty() ? "" : " (" + details + ")") + "\n";
        if ((o.status == "failed" || o.status == "timeout") && o.hasLog) {
            line.insert(line.size() - 1, "; log: " + logPath[v]);
            if (auto log = readFile(logPath[v]); log && !log->empty())
                line += *log + (log->ends_with('\n') ? "" : "\n");
        }
        say(err, line);
    };
    auto complete = [&](std::size_t v, RunOutcome o) {
        if (threads[v].joinable())
            threads[v].join();
        if (holds[v])
            take(v, -1);
        const PlanTask& t = *g.taskPtr[v];
        const bool success = runSucceeded(o);
        bool stateChanged = false;
        if (o.record) {
            (*state)[t.id] = { o.key, *o.durationMs, o.depfile };
            stateChanged = true;
        } else if (!success || o.status == "ok" || o.status == "restored") {
            stateChanged = state->erase(t.id) > 0;
        }
        if (stateChanged) {
            if (auto saved = saveRunState(statePath, *state); !saved && stateError.empty())
                stateError = saved.error();
        }
        outcome[v] = std::move(o);
        ++completed;
        report(v);
        if (success) {
            for (std::size_t w : g.succs[v]) {
                if (--remPreds[w] == 0 && outcome[w].status.empty())
                    ready.insert(w);
            }
            return;
        }
        if (!keepGoing)
            stop = true;
        std::vector<std::size_t> pending(g.succs[v].begin(), g.succs[v].end());
        while (!pending.empty()) {
            std::size_t w = pending.back();
            pending.pop_back();
            if (!outcome[w].status.empty())
                continue;
            outcome[w].status = "blocked";
            outcome[w].reason = "after failed '" + t.id + "'";
            ++completed;
            report(w);
            pending.insert(pending.end(), g.succs[w].begin(), g.succs[w].end());
        }
    };

    resetReady();
    while (true) {
        // Start ready tasks in priority order while their worker slot, locks and uses fit; a task
        // without a command completes at once. Scan again from the front after each start, since a
        // completed no-op can make a higher-priority task ready.
        bool started = true;
        while (!stop && started) {
            started = false;
            for (auto it = ready.begin(); it != ready.end(); ++it) {
                std::size_t v = *it;
                if (holds[v] && !fits(v))
                    continue;
                ready.erase(it);
                started = true;
                if (!holds[v]) {
                    RunOutcome o;
                    o.status = "noop";
                    o.durationMs = 0;
                    complete(v, std::move(o));
                    break;
                }
                take(v, 1);
                ++running;
                std::optional<RunStateEntry> stored;
                if (auto s = state->find(g.taskPtr[v]->id); s != state->end())
                    stored = s->second;
                threads[v] = std::thread([&, v, stored] {
                    RunOutcome o = executeRunTask(*g.taskPtr[v], run, stored, logPath[v]);
                    {
                        std::lock_guard lock(mutex);
                        finished.emplace_back(v, std::move(o));
                    }
                    finishedChanged.notify_one();
                });
                break;
            }
        }
        if (running == 0)
            break;
        std::vector<std::pair<std::size_t, RunOutcome>> batch;
        {
            std::unique_lock lock(mutex);
            finishedChanged.wait(lock, [&] { return !finished.empty(); });
            batch.swap(finished);
        }
        for (auto& [v, o] : batch) {
            --running;
            complete(v, std::move(o));
        }
    }
    if (run.stored)
        evictCache(*run.cacheDir, cacheMaxBytes);
    const std::int64_t wallMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wallStart).count();

    std::map<std::string, std::size_t> counts;
    bool allOk = true;
    for (std::size_t v = 0; v < n; ++v) {
        if (outcome[v].status.empty()) {
            outcome[v].status = "not-run";
            outcome[v].reason = "dispatch stopped after a failure (--keep-going runs independent tasks)";
        }
        allOk = allOk && runSucceeded(outcome[v]);
        ++counts[outcome[v].status];
    }
    std::string summary = "forge plan run: " + std::to_string(n) + " tasks in " + std::to_string(wallMs) + " ms:";
    bool firstCount = true;
    for (const auto& [status, count] : counts) {
        summary += (firstCount ? " " : ", ") + std::to_string(count) + " " + status;
        firstCount = false;
    }
    say(err, summary + "\n");

    if (tracePath) {
        // Only durations of runs that completed their work: ok, skipped (the stored duration of its
        // last successful run) and noop (0). Failed and timed-out runs measure the failure.
        std::string lines;
        for (std::size_t v = 0; v < n; ++v) {
            if (!runSucceeded(outcome[v]) || !outcome[v].durationMs)
                continue;
            JsonWriter jw;
            jw.beginObject().key("id").string(g.taskPtr[v]->id).key("duration").integer(*outcome[v].durationMs).endObject();
            lines += jw.text() + "\n";
        }
        if (auto written = writeFileAtomically(*tracePath, lines); !written && stateError.empty())
            stateError = written.error();
    }

    if (json) {
        JsonWriter jw;
        jw.beginObject().key("ok").boolean(allOk).key("jobs").integer(jobs).key("durationMs").integer(wallMs);
        jw.key("stateDir").string(stateDir).key("tasks").beginArray();
        for (std::size_t v = 0; v < n; ++v) {
            const RunOutcome& o = outcome[v];
            jw.beginObject().key("id").string(g.taskPtr[v]->id).key("status").string(o.status).key("exitCode");
            if (o.exitCode)
                jw.integer(*o.exitCode);
            else
                jw.null();
            jw.key("durationMs");
            if (o.durationMs)
                jw.integer(*o.durationMs);
            else
                jw.null();
            jw.key("log");
            if (o.hasLog)
                jw.string(logPath[v]);
            else
                jw.null();
            jw.key("reason").string(o.reason).endObject();
        }
        jw.endArray().endObject();
        say(out, jw.text() + "\n");
    }
    if (!stateError.empty()) {
        say(err, "forge plan run: " + stateError + "\n");
        return 1;
    }
    return allOk ? 0 : 3;
}

} // namespace

int runPlanWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    if (args.empty()) {
        sayHelp(err, planUsage());
        return 2;
    }
    std::string_view sub = args[0];
    if (sub == "--help" || sub == "-h" || sub == "help") {
        sayHelp(out, planUsage());
        return 0;
    }
    auto rest = args.subspan(1);
    if (sub == "check")
        return cmdCheck(rest, out, err, io);
    if (sub == "waves")
        return cmdWaves(rest, out, err, io);
    if (sub == "critical")
        return cmdCritical(rest, out, err, io);
    if (sub == "cut")
        return cmdCut(rest, out, err, io);
    if (sub == "schedule")
        return cmdSchedule(rest, out, err, io);
    if (sub == "optimize")
        return cmdOptimize(rest, out, err, io);
    if (sub == "diff")
        return cmdDiff(rest, out, err, io);
    if (sub == "whatif")
        return cmdWhatif(rest, out, err, io);
    if (sub == "run")
        return cmdRun(rest, out, err, io);
    say(err, "forge plan: unknown subcommand '" + std::string(sub) + "'\n");
    sayHelp(err, planUsage());
    return 2;
}

int planCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    JsonIo io{ readRealStdin, realStdinIsTty };
    return runPlanWithIo(args, out, err, io);
}
