// forge eval: paired JSONL evaluation comparison, slice breakdown, cluster bootstrap CI, and
// regression gate.
#include "forge.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

constexpr std::string_view evalUsage =
    "usage: forge eval [diff] [--id FIELD] [--score FIELD] [--group FIELD]\n"
    "                  [--slice FIELD] [--higher-is-better | --lower-is-better]\n"
    "                  [--tie-eps EPS] [--max-regression DELTA]\n"
    "                  [--max-drop-pct PERCENT] [--top N] [--text]\n"
    "                  <baseline.jsonl|-> <candidate.jsonl|->\n"
    "\n"
    "  --id FIELD                example ID field: nonempty string or int64\n"
    "                            (default id)\n"
    "  --score FIELD             finite numeric score field (default score)\n"
    "  --group FIELD             cluster-bootstrap whole groups (document/author ID)\n"
    "  --slice FIELD             report per-slice breakdowns by string or int64\n"
    "                            field\n"
    "  --higher-is-better        candidate > baseline is a win (default)\n"
    "  --lower-is-better         candidate < baseline is a win (loss, error,\n"
    "                            latency)\n"
    "  --tie-eps EPS             treat |candidate - baseline| <= EPS as a tie\n"
    "                            (default 0)\n"
    "  --max-regression DELTA    exit 3 if lower 95% CI bound of regression\n"
    "                            loss > DELTA\n"
    "  --max-drop-pct PERCENT    exit 3 if lower 95% CI bound of relative drop %\n"
    "                            > PERCENT\n"
    "  --top N                   max changed case IDs listed per side (default 20)\n"
    "  --text                    human-readable summary instead of compact JSON\n"
    "\n"
    "Joins baseline and candidate JSONL runs by exact ID; duplicate or missing IDs\n"
    "fail without partial output. Uses 2,000 fixed-seed paired or group-cluster\n"
    "bootstrap draws.\n"
    "Exit 0 complete, 1 invalid/mismatched data, 2 bad arguments, 3 regression\n"
    "gate failed.\n";

struct EvalKey {
    bool isInt = false;
    std::int64_t intVal = 0;
    std::string strVal;
    std::string canonical;

    std::string display() const { return isInt ? std::to_string(intVal) : strVal; }
};

void writeEvalKey(JsonWriter& jw, const EvalKey& k)
{
    if (k.isInt)
        jw.integer(k.intVal);
    else
        jw.string(k.strVal);
}

std::optional<EvalKey> parseEvalKey(const JsonValue& v)
{
    if (v.isString() && !v.strVal.empty() && validateUtf8(v.strVal)) {
        EvalKey k;
        k.isInt = false;
        k.strVal = v.strVal;
        k.canonical = "s:" + v.strVal;
        return k;
    }
    if (v.isNumber() && !v.numRaw.empty() && v.numRaw.find_first_of(".eE") == std::string::npos) {
        std::int64_t n = 0;
        const auto res = std::from_chars(v.numRaw.data(), v.numRaw.data() + v.numRaw.size(), n);
        if (res.ec == std::errc{} && res.ptr == v.numRaw.data() + v.numRaw.size()) {
            EvalKey k;
            k.isInt = true;
            k.intVal = n;
            k.canonical = "i:" + std::to_string(n);
            return k;
        }
    }
    return std::nullopt;
}

std::expected<const JsonValue*, std::string> uniqueEvalField(const JsonValue& row, std::string_view key, bool required)
{
    const JsonValue* found = nullptr;
    for (std::size_t i = 0; i < row.objKeys.size(); ++i) {
        if (row.objKeys[i] == key) {
            if (found)
                return std::unexpected("duplicate field '" + std::string(key) + "'");
            found = &row.objVals[i];
        }
    }
    if (!found && required)
        return std::unexpected("missing field '" + std::string(key) + "'");
    return found;
}

struct EvalOptions {
    std::string_view idField = "id";
    std::string_view scoreField = "score";
    std::optional<std::string_view> groupField;
    std::optional<std::string_view> sliceField;
    bool higherIsBetter = true;
    double tieEps = 0.0;
    std::optional<double> maxRegression;
    std::optional<double> maxDropPct;
    std::size_t limit = 20;
    bool text = false;
    std::string_view baselineArg;
    std::string_view candidateArg;
};

std::optional<double> parseNonNegativeFinite(std::string_view text)
{
    if (text.empty())
        return std::nullopt;
    std::string owned(text);
    double v = 0.0;
    const auto* first = owned.c_str();
    const auto* end = first + owned.size();
    const auto res = std::from_chars(first, end, v);
    if (res.ec != std::errc{} || res.ptr != end || !std::isfinite(v) || v < 0.0)
        return std::nullopt;
    return v;
}

std::expected<EvalOptions, std::string> parseEvalOptions(std::span<const std::string_view> args)
{
    if (!args.empty() && args.front() == "diff")
        args = args.subspan(1);

    EvalOptions opts;
    bool endOfFlags = false;
    bool sawDirection = false;
    std::vector<std::string_view> pos;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.size() > 1 && a.front() == '-') {
            if (a == "--higher-is-better" || a == "--lower-is-better") {
                bool wantHigher = (a == "--higher-is-better");
                if (sawDirection && opts.higherIsBetter != wantHigher)
                    return std::unexpected("cannot combine --higher-is-better and --lower-is-better");
                sawDirection = true;
                opts.higherIsBetter = wantHigher;
                continue;
            }
            if (a == "--text") {
                opts.text = true;
                continue;
            }
            if (a != "--id" && a != "--score" && a != "--group" && a != "--slice" && a != "--tie-eps" &&
                a != "--max-regression" && a != "--max-drop-pct" && a != "--top") {
                if (auto retired = retiredOption("eval", a))
                    return std::unexpected(*retired);
                return std::unexpected("unknown option '" + std::string(a) + "'");
            }
            ++i;
            if (i == args.size() || args[i].empty())
                return std::unexpected("missing value for " + std::string(a));
            std::string_view val = args[i];
            if (a == "--id") {
                opts.idField = val;
            } else if (a == "--score") {
                opts.scoreField = val;
            } else if (a == "--group") {
                opts.groupField = val;
            } else if (a == "--slice") {
                opts.sliceField = val;
            } else if (a == "--tie-eps") {
                auto parsed = parseNonNegativeFinite(val);
                if (!parsed)
                    return std::unexpected("--tie-eps must be a finite nonnegative number");
                opts.tieEps = *parsed;
            } else if (a == "--max-regression") {
                auto parsed = parseNonNegativeFinite(val);
                if (!parsed)
                    return std::unexpected("--max-regression must be a finite nonnegative number");
                opts.maxRegression = *parsed;
            } else if (a == "--max-drop-pct") {
                auto parsed = parseNonNegativeFinite(val);
                if (!parsed)
                    return std::unexpected("--max-drop-pct must be a finite nonnegative percentage");
                opts.maxDropPct = *parsed;
            } else if (a == "--top") {
                auto n = parseUnsignedInt64(val);
                if (!n || *n > 1000000)
                    return std::unexpected("--top must be an integer from 0 to 1000000");
                opts.limit = static_cast<std::size_t>(*n);
            }
        } else {
            pos.push_back(a);
        }
    }

    if (pos.size() != 2)
        return std::unexpected("expected <baseline.jsonl|-> <candidate.jsonl|-> (see --help)");
    if (pos[0] == "-" && pos[1] == "-")
        return std::unexpected("at most one input may be '-' (stdin)");
    opts.baselineArg = pos[0];
    opts.candidateArg = pos[1];
    return opts;
}

struct EvalRow {
    EvalKey id;
    double score = 0.0;
    std::size_t line = 1;
    std::optional<EvalKey> group;
    std::optional<EvalKey> slice;
};

struct ParsedEvalRun {
    std::string sourceName;
    std::vector<EvalRow> rows;
    std::unordered_map<std::string, std::size_t> byId;
};

std::expected<ParsedEvalRun, std::pair<int, std::string>>
readEvalRun(std::string_view fileArg, const EvalOptions& opts, bool requireMeta, const JsonIo& io)
{
    auto loaded = loadCliInput("forge eval", fileArg, io);
    if (!loaded)
        return std::unexpected(loaded.error());

    ParsedEvalRun run;
    run.sourceName = loaded->sourceName;
    std::string_view bytes = loaded->bytes();
    if (bytes.starts_with("\xEF\xBB\xBF"))
        bytes.remove_prefix(3);

    std::size_t lineNo = 0;
    for (std::size_t pos = 0; pos < bytes.size();) {
        ++lineNo;
        std::size_t nl = bytes.find('\n', pos);
        std::string_view line = nl == std::string_view::npos ? bytes.substr(pos) : bytes.substr(pos, nl - pos);
        pos = nl == std::string_view::npos ? bytes.size() : nl + 1;
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (trim(line).empty())
            continue;

        auto lineErr = [&](const std::string& msg) {
            return std::unexpected(
                std::make_pair(1, "forge eval: " + run.sourceName + ":" + std::to_string(lineNo) + ": " + msg + "\n"));
        };

        if (auto utf8 = validateUtf8(line); !utf8)
            return lineErr(utf8.error());
        auto parsed = parseJsonDetailed(line);
        if (!parsed)
            return lineErr("invalid JSON at byte " + std::to_string(parsed.error().column) + ": " +
                           parsed.error().message);
        if (!parsed->isObject())
            return lineErr("expected a JSON object");

        auto idVal = uniqueEvalField(*parsed, opts.idField, true);
        if (!idVal)
            return lineErr(idVal.error());
        auto idKey = parseEvalKey(**idVal);
        if (!idKey)
            return lineErr("field '" + std::string(opts.idField) +
                           "' must be a nonempty string or signed 64-bit integer");

        auto scoreVal = uniqueEvalField(*parsed, opts.scoreField, true);
        if (!scoreVal)
            return lineErr(scoreVal.error());
        if (!(*scoreVal)->isNumber() || !std::isfinite((*scoreVal)->numVal))
            return lineErr("field '" + std::string(opts.scoreField) + "' must be a finite JSON number");

        EvalRow row;
        row.id = std::move(*idKey);
        row.score = (*scoreVal)->numVal;
        row.line = lineNo;

        if (opts.groupField) {
            auto gVal = uniqueEvalField(*parsed, *opts.groupField, requireMeta);
            if (!gVal)
                return lineErr(gVal.error());
            if (*gVal) {
                auto gKey = parseEvalKey(**gVal);
                if (!gKey)
                    return lineErr("group field '" + std::string(*opts.groupField) +
                                   "' must be a nonempty string or signed 64-bit integer");
                row.group = std::move(*gKey);
            }
        }
        if (opts.sliceField) {
            auto sVal = uniqueEvalField(*parsed, *opts.sliceField, requireMeta);
            if (!sVal)
                return lineErr(sVal.error());
            if (*sVal) {
                auto sKey = parseEvalKey(**sVal);
                if (!sKey)
                    return lineErr("slice field '" + std::string(*opts.sliceField) +
                                   "' must be a nonempty string or signed 64-bit integer");
                row.slice = std::move(*sKey);
            }
        }

        auto [it, inserted] = run.byId.emplace(row.id.canonical, run.rows.size());
        if (!inserted) {
            std::size_t prevLine = run.rows[it->second].line;
            return lineErr("duplicate id '" + row.id.display() + "' (first seen at line " + std::to_string(prevLine) +
                           ")");
        }
        run.rows.push_back(std::move(row));
    }

    return run;
}

// Exact two-sided binomial sign-test p-value under H0: P(win) = P(loss) = 0.5 over m = wins +
// losses.
double exactSignTestPValue(std::size_t wins, std::size_t losses)
{
    const std::size_t m = wins + losses;
    if (m == 0)
        return 1.0;
    const std::size_t k = std::min(wins, losses);
    if (2 * k == m)
        return 1.0;

    // Sum log-probabilities in log-space with log-sum-exp for numerical stability across any m.
    const double ln2 = 0.69314718055994530942;
    const double logFactM = std::lgamma(static_cast<double>(m) + 1.0);
    std::vector<double> logTerms(k + 1);
    double maxLog = -std::numeric_limits<double>::infinity();
    for (std::size_t j = 0; j <= k; ++j) {
        double lp = logFactM - std::lgamma(static_cast<double>(j) + 1.0) -
                    std::lgamma(static_cast<double>(m - j) + 1.0) - static_cast<double>(m) * ln2;
        logTerms[j] = lp;
        if (lp > maxLog)
            maxLog = lp;
    }
    double sumExp = 0.0;
    for (double lp : logTerms)
        sumExp += std::exp(lp - maxLog);
    double oneTail = std::exp(maxLog) * sumExp;
    return std::clamp(2.0 * oneTail, 0.0, 1.0);
}

struct BootstrapSummary {
    std::array<double, 2> rawDeltaCi{ 0.0, 0.0 };
    std::array<double, 2> lossCi{ 0.0, 0.0 };
    std::optional<std::array<double, 2>> lossPctCi;
};

BootstrapSummary runPairedBootstrap(std::span<const double> baseScores, std::span<const double> candScores,
                                    double direction, std::size_t clusterCount,
                                    std::span<const std::size_t> clusterOfExample, bool wantPct)
{
    constexpr std::size_t kDraws = 2000;
    std::mt19937 rng(0);

    auto drawIndex = [&](std::size_t count) -> std::size_t {
        const std::uint64_t bucket = (std::uint64_t{ 1 } << 32u) / count;
        std::size_t idx = 0;
        do {
            idx = static_cast<std::size_t>(rng() / bucket);
        } while (idx >= count);
        return idx;
    };

    std::vector<double> rawMeans(kDraws);
    std::vector<double> lossMeans(kDraws);
    std::vector<double> lossPcts;
    if (wantPct)
        lossPcts.resize(kDraws);

    bool pctValid = wantPct;

    if (clusterCount > 0) {
        struct ClusterAgg {
            double baseSum = 0.0;
            double rawDeltaSum = 0.0;
            std::size_t count = 0;
        };
        std::vector<ClusterAgg> clusters(clusterCount);
        for (std::size_t i = 0; i < baseScores.size(); ++i) {
            auto& c = clusters[clusterOfExample[i]];
            c.baseSum += baseScores[i];
            c.rawDeltaSum += (candScores[i] - baseScores[i]);
            ++c.count;
        }
        for (std::size_t d = 0; d < kDraws; ++d) {
            double bSum = 0.0;
            double deltaSum = 0.0;
            std::size_t totalN = 0;
            for (std::size_t g = 0; g < clusterCount; ++g) {
                const auto& picked = clusters[drawIndex(clusterCount)];
                bSum += picked.baseSum;
                deltaSum += picked.rawDeltaSum;
                totalN += picked.count;
            }
            double rMean = deltaSum / static_cast<double>(totalN);
            double lMean = -direction * rMean;
            rawMeans[d] = rMean;
            lossMeans[d] = lMean;
            if (pctValid) {
                double bMeanAbs = std::abs(bSum / static_cast<double>(totalN));
                if (bMeanAbs <= 0.0)
                    pctValid = false;
                else
                    lossPcts[d] = 100.0 * lMean / bMeanAbs;
            }
        }
    } else {
        const std::size_t n = baseScores.size();
        for (std::size_t d = 0; d < kDraws; ++d) {
            double bSum = 0.0;
            double deltaSum = 0.0;
            for (std::size_t i = 0; i < n; ++i) {
                std::size_t pick = drawIndex(n);
                bSum += baseScores[pick];
                deltaSum += (candScores[pick] - baseScores[pick]);
            }
            double rMean = deltaSum / static_cast<double>(n);
            double lMean = -direction * rMean;
            rawMeans[d] = rMean;
            lossMeans[d] = lMean;
            if (pctValid) {
                double bMeanAbs = std::abs(bSum / static_cast<double>(n));
                if (bMeanAbs <= 0.0)
                    pctValid = false;
                else
                    lossPcts[d] = 100.0 * lMean / bMeanAbs;
            }
        }
    }

    std::sort(rawMeans.begin(), rawMeans.end());
    std::sort(lossMeans.begin(), lossMeans.end());
    BootstrapSummary out;
    out.rawDeltaCi = { rawMeans[49], rawMeans[1949] };
    out.lossCi = { lossMeans[49], lossMeans[1949] };
    if (pctValid && !lossPcts.empty()) {
        std::sort(lossPcts.begin(), lossPcts.end());
        out.lossPctCi = std::array<double, 2>{ lossPcts[49], lossPcts[1949] };
    }
    return out;
}

} // namespace

int runEvalWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    for (std::string_view a : args) {
        if (a == "--")
            break;
        if (a == "--help" || a == "-h") {
            sayHelp(out, evalUsage);
            return 0;
        }
    }

    auto optsExp = parseEvalOptions(args);
    if (!optsExp) {
        say(err, "forge eval: " + optsExp.error() + "\n");
        return 2;
    }
    const EvalOptions& opts = *optsExp;

    if ((opts.baselineArg == "-" || opts.candidateArg == "-") && io.stdinIsTty && io.stdinIsTty()) {
        say(err, "forge eval: '-' requested stdin, but stdin is a terminal\n");
        return 2;
    }

    auto baseExp = readEvalRun(opts.baselineArg, opts, true, io);
    if (!baseExp) {
        say(err, baseExp.error().second);
        return baseExp.error().first;
    }
    auto candExp = readEvalRun(opts.candidateArg, opts, false, io);
    if (!candExp) {
        say(err, candExp.error().second);
        return candExp.error().first;
    }

    const ParsedEvalRun& base = *baseExp;
    const ParsedEvalRun& cand = *candExp;

    if (base.rows.empty() && cand.rows.empty()) {
        say(err, "forge eval: inputs contain no examples\n");
        return 1;
    }

    std::size_t missingInCand = 0;
    std::size_t extraInCand = 0;
    std::string firstMissing;
    std::string firstExtra;
    for (const EvalRow& r : base.rows) {
        if (!cand.byId.contains(r.id.canonical)) {
            if (missingInCand == 0)
                firstMissing = r.id.display();
            ++missingInCand;
        }
    }
    for (const EvalRow& r : cand.rows) {
        if (!base.byId.contains(r.id.canonical)) {
            if (extraInCand == 0)
                firstExtra = r.id.display();
            ++extraInCand;
        }
    }
    if (missingInCand > 0 || extraInCand > 0) {
        std::string detail;
        if (missingInCand > 0)
            detail += std::to_string(missingInCand) + " missing in candidate (first: '" + firstMissing + "')";
        if (extraInCand > 0) {
            if (!detail.empty())
                detail += ", ";
            detail += std::to_string(extraInCand) + " extra in candidate (first: '" + firstExtra + "')";
        }
        say(err, "forge eval: example ID mismatch: " + detail + "\n");
        return 1;
    }

    const std::size_t n = base.rows.size();
    const double direction = opts.higherIsBetter ? 1.0 : -1.0;

    std::vector<double> baseScores(n);
    std::vector<double> candScores(n);
    std::vector<std::size_t> clusterOf(n, 0);
    std::unordered_map<std::string, std::size_t> groupIdxByCanon;
    std::size_t clusterCount = 0;

    struct ChangedCase {
        EvalKey id;
        double baselineScore = 0.0;
        double candidateScore = 0.0;
        double delta = 0.0;
        double orientedDelta = 0.0;
        std::size_t order = 0;
    };
    std::vector<ChangedCase> regressions;
    std::vector<ChangedCase> improvements;

    struct SliceAgg {
        EvalKey key;
        std::size_t count = 0;
        std::size_t wins = 0;
        std::size_t losses = 0;
        std::size_t ties = 0;
        double baseSum = 0.0;
        double candSum = 0.0;
    };
    std::map<std::string, SliceAgg> slices;

    std::size_t wins = 0;
    std::size_t losses = 0;
    std::size_t ties = 0;
    double baseSum = 0.0;
    double candSum = 0.0;

    for (std::size_t i = 0; i < n; ++i) {
        const EvalRow& bRow = base.rows[i];
        const EvalRow& cRow = cand.rows[cand.byId.at(bRow.id.canonical)];

        if (opts.groupField && bRow.group.has_value()) {
            const EvalKey& bGroup = *bRow.group;
            if (cRow.group.has_value() && cRow.group->canonical != bGroup.canonical) {
                say(err, "forge eval: group mismatch for id '" + bRow.id.display() + "': baseline '" +
                             bGroup.display() + "' vs candidate '" + cRow.group->display() + "'\n");
                return 1;
            }
            auto [git, gInserted] = groupIdxByCanon.emplace(bGroup.canonical, clusterCount);
            if (gInserted)
                ++clusterCount;
            clusterOf[i] = git->second;
        }
        if (opts.sliceField && bRow.slice.has_value() && cRow.slice.has_value() &&
            cRow.slice->canonical != bRow.slice->canonical) {
            say(err, "forge eval: slice mismatch for id '" + bRow.id.display() + "': baseline '" +
                         bRow.slice->display() + "' vs candidate '" + cRow.slice->display() + "'\n");
            return 1;
        }

        baseScores[i] = bRow.score;
        candScores[i] = cRow.score;
        baseSum += bRow.score;
        candSum += cRow.score;

        double rawDelta = cRow.score - bRow.score;
        double oriented = direction * rawDelta;
        int outcome = 0; // 1 win, -1 loss, 0 tie
        if (oriented > opts.tieEps) {
            ++wins;
            outcome = 1;
            improvements.push_back({ bRow.id, bRow.score, cRow.score, rawDelta, oriented, i });
        } else if (oriented < -opts.tieEps) {
            ++losses;
            outcome = -1;
            regressions.push_back({ bRow.id, bRow.score, cRow.score, rawDelta, oriented, i });
        } else {
            ++ties;
        }

        if (opts.sliceField && bRow.slice.has_value()) {
            const EvalKey& bSlice = *bRow.slice;
            auto& sl = slices[bSlice.canonical];
            if (sl.count == 0)
                sl.key = bSlice;
            ++sl.count;
            sl.baseSum += bRow.score;
            sl.candSum += cRow.score;
            if (outcome > 0)
                ++sl.wins;
            else if (outcome < 0)
                ++sl.losses;
            else
                ++sl.ties;
        }
    }

    const double baseMean = baseSum / static_cast<double>(n);
    const double candMean = candSum / static_cast<double>(n);
    const double meanDelta = (candSum - baseSum) / static_cast<double>(n);
    const double lossMean = -direction * meanDelta;

    if (opts.maxDropPct && std::abs(baseMean) <= 0.0) {
        say(err, "forge eval: --max-drop-pct requires nonzero baseline mean score\n");
        return 1;
    }

    const bool wantPct = std::abs(baseMean) > 0.0;
    BootstrapSummary boot = runPairedBootstrap(baseScores, candScores, direction,
                                               opts.groupField ? clusterCount : 0, clusterOf, wantPct);
    if (opts.maxDropPct && !boot.lossPctCi) {
        say(err, "forge eval: --max-drop-pct cannot be evaluated because bootstrap resamples cross zero baseline mean\n");
        return 1;
    }

    const double signP = exactSignTestPValue(wins, losses);

    // Worst regressions first (most negative orientedDelta), deterministic tie-break by baseline
    // row order.
    std::sort(regressions.begin(), regressions.end(), [](const ChangedCase& a, const ChangedCase& b) {
        if (a.orientedDelta != b.orientedDelta)
            return a.orientedDelta < b.orientedDelta;
        return a.order < b.order;
    });
    // Biggest improvements first (most positive orientedDelta).
    std::sort(improvements.begin(), improvements.end(), [](const ChangedCase& a, const ChangedCase& b) {
        if (a.orientedDelta != b.orientedDelta)
            return a.orientedDelta > b.orientedDelta;
        return a.order < b.order;
    });

    const std::size_t totalRegressions = regressions.size();
    const std::size_t totalImprovements = improvements.size();
    const bool regTruncated = regressions.size() > opts.limit;
    const bool impTruncated = improvements.size() > opts.limit;
    if (regTruncated)
        regressions.resize(opts.limit);
    if (impTruncated)
        improvements.resize(opts.limit);

    const bool hasGate = opts.maxRegression.has_value() || opts.maxDropPct.has_value();
    bool regressed = false;
    if (opts.maxRegression && boot.lossCi[0] > *opts.maxRegression)
        regressed = true;
    if (opts.maxDropPct && boot.lossPctCi && (*boot.lossPctCi)[0] > *opts.maxDropPct)
        regressed = true;

    if (opts.text) {
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "examples: %zu%s | wins: %zu, losses: %zu, ties: %zu | sign-test p=%.4g\n"
                      "baselineMean: %.6g | candidateMean: %.6g | meanDelta: %+.6g (95%% CI [%+.6g, %+.6g])\n",
                      n,
                      opts.groupField ? (" (" + std::to_string(clusterCount) + " clusters)").c_str() : "",
                      wins, losses, ties, signP, baseMean, candMean, meanDelta, boot.rawDeltaCi[0],
                      boot.rawDeltaCi[1]);
        std::string textOut = buf;
        if (hasGate) {
            textOut += std::string("gate: ") + (regressed ? "REGRESSION\n" : "PASS\n");
        }
        if (!regressions.empty()) {
            textOut += "regressions:\n";
            for (const ChangedCase& c : regressions) {
                std::snprintf(buf, sizeof(buf), "  %s: %.6g -> %.6g (%+.6g)\n", c.id.display().c_str(),
                              c.baselineScore, c.candidateScore, c.delta);
                textOut += buf;
            }
        }
        say(out, textOut);
        return regressed ? 3 : 0;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("examples").integer(n);
    if (opts.groupField)
        jw.key("clusters").integer(clusterCount);
    else
        jw.key("clusters").null();
    jw.key("direction").string(opts.higherIsBetter ? "higher_is_better" : "lower_is_better");
    jw.key("wins").integer(wins);
    jw.key("losses").integer(losses);
    jw.key("ties").integer(ties);
    jw.key("signTestPValue").number(signP);
    jw.key("baselineMean").number(baseMean);
    jw.key("candidateMean").number(candMean);
    jw.key("meanDelta").number(meanDelta);
    jw.key("ci95").beginArray().number(boot.rawDeltaCi[0]).number(boot.rawDeltaCi[1]).endArray();
    jw.key("regressionLossMean").number(lossMean);
    jw.key("regressionLossCi95").beginArray().number(boot.lossCi[0]).number(boot.lossCi[1]).endArray();
    if (boot.lossPctCi) {
        double pctMean = 100.0 * lossMean / std::abs(baseMean);
        jw.key("regressionDropPctMean").number(pctMean);
        jw.key("regressionDropPctCi95")
            .beginArray()
            .number((*boot.lossPctCi)[0])
            .number((*boot.lossPctCi)[1])
            .endArray();
    } else {
        jw.key("regressionDropPctMean").null();
        jw.key("regressionDropPctCi95").null();
    }

    jw.key("gate").beginObject();
    if (opts.maxRegression)
        jw.key("maxRegression").number(*opts.maxRegression);
    else
        jw.key("maxRegression").null();
    if (opts.maxDropPct)
        jw.key("maxDropPct").number(*opts.maxDropPct);
    else
        jw.key("maxDropPct").null();
    if (hasGate)
        jw.key("regression").boolean(regressed);
    else
        jw.key("regression").null();
    jw.endObject();

    if (opts.sliceField) {
        jw.key("slices").beginArray();
        for (const auto& [canon, sl] : slices) {
            (void)canon;
            jw.beginObject();
            jw.key("slice");
            writeEvalKey(jw, sl.key);
            jw.key("examples").integer(sl.count);
            jw.key("wins").integer(sl.wins);
            jw.key("losses").integer(sl.losses);
            jw.key("ties").integer(sl.ties);
            jw.key("baselineMean").number(sl.baseSum / static_cast<double>(sl.count));
            jw.key("candidateMean").number(sl.candSum / static_cast<double>(sl.count));
            jw.key("meanDelta").number((sl.candSum - sl.baseSum) / static_cast<double>(sl.count));
            jw.endObject();
        }
        jw.endArray();
    }

    auto writeCaseArray = [&](std::string_view keyName, std::string_view truncKey, std::string_view totalKey,
                              const std::vector<ChangedCase>& list, bool truncated, std::size_t total) {
        jw.key(totalKey).integer(total);
        jw.key(truncKey).boolean(truncated);
        jw.key(keyName).beginArray();
        for (const ChangedCase& c : list) {
            jw.beginObject();
            jw.key("id");
            writeEvalKey(jw, c.id);
            jw.key("baseline").number(c.baselineScore);
            jw.key("candidate").number(c.candidateScore);
            jw.key("delta").number(c.delta);
            jw.endObject();
        }
        jw.endArray();
    };
    writeCaseArray("regressions", "regressionsTruncated", "totalRegressions", regressions, regTruncated,
                   totalRegressions);
    writeCaseArray("improvements", "improvementsTruncated", "totalImprovements", improvements, impTruncated,
                   totalImprovements);

    jw.endObject();
    say(out, jw.text() + "\n");
    return regressed ? 3 : 0;
}

int evalCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    JsonIo io{ readRealStdin, realStdinIsTty };
    return runEvalWithIo(args, out, err, io);
}
