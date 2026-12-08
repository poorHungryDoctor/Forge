// forge shrink: Zeller ddmin failing-input minimizer over lines, JSONL records, or bytes with
// content caching.
#include "forge.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

constexpr std::string_view shrinkUsage =
    "usage: forge shrink [--mode auto|lines|jsonl|bytes] [--out FILE | --in-place]\n"
    "                    [--exit-code N] [--grep SUBSTR] [--out-grep SUBSTR]\n"
    "                    [--err-grep SUBSTR] [--max-runs N] [--text]\n"
    "                    <input-file> -- <cmd> [args...]\n"
    "\n"
    "  --mode MODE         chunking mode: auto (default), lines, jsonl, or bytes\n"
    "  --out FILE          write minimized input to FILE\n"
    "  --in-place          atomically replace <input-file> with minimized input\n"
    "  --exit-code N       require exit code N (default: exact nonzero code\n"
    "                      of initial run)\n"
    "  --grep SUBSTR       require SUBSTR in stdout or stderr\n"
    "  --out-grep SUBSTR   require SUBSTR in stdout\n"
    "  --err-grep SUBSTR   require SUBSTR in stderr\n"
    "  --max-runs N        stop after at most N command runs (keeps\n"
    "                      smallest failing input)\n"
    "  --text              human-readable summary instead of compact JSON\n"
    "\n"
    "If any argument after -- contains '{}', forge writes each candidate to a\n"
    "temporary file and substitutes its path for '{}'; otherwise candidate bytes are\n"
    "piped on stdin.\n"
    "Outcomes are cached by content hash so duplicate candidates never rerun.\n"
    "Exit 0 complete, 1 initial input did not match failure or process/IO error,\n"
    "2 bad args.\n";

enum class ShrinkMode : std::uint8_t {
    autoDetect,
    lines,
    jsonl,
    bytes
};

struct ShrinkOptions {
    ShrinkMode mode = ShrinkMode::autoDetect;
    std::optional<std::string> outPath;
    bool inPlace = false;
    std::optional<int> expectedExitCode;
    std::vector<std::string> anyGreps;
    std::vector<std::string> outGreps;
    std::vector<std::string> errGreps;
    std::optional<std::size_t> maxRuns;
    bool text = false;
    std::string inputPath;
    std::vector<std::string> command;
};

std::expected<ShrinkOptions, std::string> parseShrinkOptions(std::span<const std::string_view> args)
{
    ShrinkOptions opts;
    std::optional<std::string_view> posFile;
    std::size_t i = 0;

    while (i < args.size() && args[i] != "--") {
        std::string_view a = args[i];
        if (a.size() > 1 && a.front() == '-') {
            if (a == "--in-place") {
                opts.inPlace = true;
                ++i;
                continue;
            }
            if (a == "--text") {
                opts.text = true;
                ++i;
                continue;
            }
            if (a != "--mode" && a != "--out" && a != "--exit-code" && a != "--grep" && a != "--out-grep" &&
                a != "--err-grep" && a != "--max-runs") {
                return std::unexpected("unknown option '" + std::string(a) + "'");
            }
            if (i + 1 >= args.size() || args[i + 1] == "--")
                return std::unexpected("missing value for " + std::string(a));
            std::string_view val = args[++i];
            if (a == "--mode") {
                if (val == "auto")
                    opts.mode = ShrinkMode::autoDetect;
                else if (val == "lines")
                    opts.mode = ShrinkMode::lines;
                else if (val == "jsonl")
                    opts.mode = ShrinkMode::jsonl;
                else if (val == "bytes")
                    opts.mode = ShrinkMode::bytes;
                else
                    return std::unexpected("--mode must be auto, lines, jsonl, or bytes");
            } else if (a == "--out") {
                if (val.empty())
                    return std::unexpected("--out path must not be empty");
                opts.outPath = std::string(val);
            } else if (a == "--exit-code") {
                auto code = parseUnsignedInt64(val);
                if (!code || *code > 255)
                    return std::unexpected("--exit-code must be an integer from 0 to 255");
                opts.expectedExitCode = static_cast<int>(*code);
            } else if (a == "--grep") {
                opts.anyGreps.emplace_back(val);
            } else if (a == "--out-grep") {
                opts.outGreps.emplace_back(val);
            } else if (a == "--err-grep") {
                opts.errGreps.emplace_back(val);
            } else if (a == "--max-runs") {
                auto n = parseUnsignedInt64(val);
                if (!n || *n < 1 || *n > 1000000)
                    return std::unexpected("--max-runs must be an integer from 1 to 1000000");
                opts.maxRuns = static_cast<std::size_t>(*n);
            }
            ++i;
        } else {
            if (posFile)
                return std::unexpected("expected a single <input-file> before --");
            posFile = a;
            ++i;
        }
    }

    if (opts.inPlace && opts.outPath)
        return std::unexpected("--out and --in-place are mutually exclusive");
    if (!posFile || posFile->empty())
        return std::unexpected("expected <input-file> -- <cmd> [args...] (see --help)");
    if (i >= args.size() || args[i] != "--" || i + 1 >= args.size() || args[i + 1].empty())
        return std::unexpected("expected -- <cmd> [args...] after <input-file>");

    opts.inputPath = std::string(*posFile);
    for (std::size_t k = i + 1; k < args.size(); ++k) {
        if (args[k].find('\0') != std::string_view::npos || !validateUtf8(args[k]))
            return std::unexpected("command arguments must be UTF-8 without NUL bytes");
        opts.command.emplace_back(args[k]);
    }
    return opts;
}

struct ContentKey {
    std::size_t size = 0;
    std::uint64_t h1 = 0;
    std::uint64_t h2 = 0;
    bool operator==(const ContentKey&) const = default;
};

struct ContentKeyHash {
    std::size_t operator()(const ContentKey& k) const noexcept
    {
        return static_cast<std::size_t>(splitmix64(k.h1 ^ splitmix64(k.h2 ^ k.size)));
    }
};

ContentKey hashContent(std::string_view bytes)
{
    std::uint64_t h2 = 0x84222325cbf29ce4ull;
    for (unsigned char c : bytes) {
        h2 ^= c;
        h2 *= 0x100000001b3ull;
    }
    return ContentKey{ bytes.size(), fnv1a64(bytes), splitmix64(h2 ^ bytes.size()) };
}

std::string replaceAllPlaceholder(std::string_view text, std::string_view replacement)
{
    std::string out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t hit = text.find("{}", pos);
        if (hit == std::string_view::npos) {
            out.append(text.substr(pos));
            break;
        }
        out.append(text.substr(pos, hit - pos));
        out.append(replacement);
        pos = hit + 2;
    }
    return out;
}

bool endsWithCi(std::string_view s, std::string_view suffix)
{
    if (s.size() < suffix.size())
        return false;
    std::string_view tail = s.substr(s.size() - suffix.size());
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        char a = tail[i] >= 'A' && tail[i] <= 'Z' ? static_cast<char>(tail[i] - 'A' + 'a') : tail[i];
        char b = suffix[i] >= 'A' && suffix[i] <= 'Z' ? static_cast<char>(suffix[i] - 'A' + 'a') : suffix[i];
        if (a != b)
            return false;
    }
    return true;
}

std::expected<void, std::string> writeFileBinary(const std::filesystem::path& p, std::string_view bytes)
{
    std::ofstream ofs(p, std::ios::binary);
    if (!ofs)
        return std::unexpected("cannot write " + pathToUtf8(p));
    if (!bytes.empty()) {
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!ofs)
            return std::unexpected("cannot write " + pathToUtf8(p));
    }
    ofs.close();
    if (!ofs)
        return std::unexpected("cannot close " + pathToUtf8(p));
    return {};
}

struct TempScratchDir {
    std::filesystem::path dir;
    TempScratchDir() = default;
    TempScratchDir(const TempScratchDir&) = delete;
    TempScratchDir& operator=(const TempScratchDir&) = delete;
    ~TempScratchDir() noexcept
    {
        try {
            if (!dir.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
            }
        } catch (...) {
        }
    }
};

} // namespace

int shrinkCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    for (std::string_view a : args) {
        if (a == "--")
            break;
        if (a == "--help" || a == "-h") {
            sayHelp(out, shrinkUsage);
            return 0;
        }
    }

    auto optsExp = parseShrinkOptions(args);
    if (!optsExp) {
        say(err, "forge shrink: " + optsExp.error() + "\n");
        return 2;
    }
    const ShrinkOptions& opts = *optsExp;

    auto mapped = mapFile(opts.inputPath);
    if (!mapped) {
        say(err, "forge shrink: " + mapped.error() + "\n");
        return 1;
    }
    const std::string_view rawBytes = mapped->bytes();

    ShrinkMode resolvedMode = opts.mode;
    if (resolvedMode == ShrinkMode::autoDetect) {
        if (endsWithCi(opts.inputPath, ".jsonl") || endsWithCi(opts.inputPath, ".ndjson")) {
            resolvedMode = ShrinkMode::jsonl;
        } else {
            std::string_view body = rawBytes;
            if (body.starts_with("\xEF\xBB\xBF"))
                body.remove_prefix(3);
            if (validateUtf8(body) && (body.empty() || body.find('\n') != std::string_view::npos))
                resolvedMode = ShrinkMode::lines;
            else
                resolvedMode = ShrinkMode::bytes;
        }
    }

    const char* modeName = resolvedMode == ShrinkMode::jsonl   ? "jsonl"
                           : resolvedMode == ShrinkMode::lines ? "lines"
                                                               : "bytes";

    std::vector<std::string_view> units;
    bool jsonlJoinNewlines = (resolvedMode == ShrinkMode::jsonl);

    if (resolvedMode == ShrinkMode::jsonl) {
        std::string_view body = rawBytes;
        if (body.starts_with("\xEF\xBB\xBF"))
            body.remove_prefix(3);
        std::size_t lineNo = 0;
        for (std::size_t pos = 0; pos < body.size();) {
            ++lineNo;
            std::size_t nl = body.find('\n', pos);
            std::string_view line = nl == std::string_view::npos ? body.substr(pos) : body.substr(pos, nl - pos);
            pos = nl == std::string_view::npos ? body.size() : nl + 1;
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            std::string_view trimmed = trim(line);
            if (trimmed.empty())
                continue;
            if (auto utf8 = validateUtf8(trimmed); !utf8) {
                say(err, "forge shrink: " + opts.inputPath + ":" + std::to_string(lineNo) + ": " + utf8.error() + "\n");
                return 1;
            }
            auto parsed = parseJsonDetailed(trimmed);
            if (!parsed) {
                say(err, "forge shrink: " + opts.inputPath + ":" + std::to_string(lineNo) +
                             ": invalid JSONL record at byte " + std::to_string(parsed.error().column) + ": " +
                             parsed.error().message + "\n");
                return 1;
            }
            units.push_back(trimmed);
        }
    } else if (resolvedMode == ShrinkMode::lines) {
        for (std::size_t pos = 0; pos < rawBytes.size();) {
            std::size_t nl = rawBytes.find('\n', pos);
            std::size_t end = nl == std::string_view::npos ? rawBytes.size() : nl + 1;
            units.push_back(rawBytes.substr(pos, end - pos));
            pos = end;
        }
    } else {
        units.reserve(rawBytes.size());
        for (std::size_t pos = 0; pos < rawBytes.size(); ++pos)
            units.push_back(rawBytes.substr(pos, 1));
    }

    auto materialize = [&](std::span<const std::size_t> indices) -> std::string {
        std::string buf;
        if (jsonlJoinNewlines) {
            std::size_t total = 0;
            for (std::size_t idx : indices)
                total += units[idx].size() + 1;
            buf.reserve(total);
            for (std::size_t idx : indices) {
                buf.append(units[idx]);
                buf.push_back('\n');
            }
        } else {
            std::size_t total = 0;
            for (std::size_t idx : indices)
                total += units[idx].size();
            buf.reserve(total);
            for (std::size_t idx : indices)
                buf.append(units[idx]);
        }
        return buf;
    };

    bool usesFilePlaceholder = false;
    for (const std::string& tok : opts.command) {
        if (tok.find("{}") != std::string::npos) {
            usesFilePlaceholder = true;
            break;
        }
    }

    TempScratchDir scratch;
    std::filesystem::path candidateFilePath;
    if (usesFilePlaceholder) {
        static std::atomic<unsigned> seq{ 0 };
        std::error_code ec;
        auto tmpBase = std::filesystem::temp_directory_path(ec);
        if (ec) {
            say(err, "forge shrink: cannot locate temporary directory: " + ec.message() + "\n");
            return 1;
        }
        std::string folderName = "forge-shrink-" + std::to_string(seq.fetch_add(1)) + "-" +
                                 std::to_string(reinterpret_cast<std::uintptr_t>(&scratch));
        scratch.dir = tmpBase / pathFromUtf8(folderName);
        std::filesystem::create_directories(scratch.dir, ec);
        if (ec) {
            say(err, "forge shrink: cannot create temporary directory: " + ec.message() + "\n");
            return 1;
        }
        std::filesystem::path ext = pathFromUtf8(opts.inputPath).extension();
        candidateFilePath = scratch.dir / (std::filesystem::path("candidate") += ext);
    }

    auto executeCandidate = [&](std::string_view bytes) -> std::expected<ProcessResult, std::string> {
        if (usesFilePlaceholder) {
            if (auto w = writeFileBinary(candidateFilePath, bytes); !w)
                return std::unexpected(w.error());
            std::string candUtf8 = pathToUtf8(candidateFilePath);
            std::vector<std::string> resolved;
            resolved.reserve(opts.command.size());
            for (const std::string& tok : opts.command)
                resolved.push_back(replaceAllPlaceholder(tok, candUtf8));
            return runProcess(resolved.front(), std::span<const std::string>(resolved).subspan(1), "");
        }
        return runProcess(opts.command.front(), std::span<const std::string>(opts.command).subspan(1), bytes);
    };

    auto checkOutputMatchers = [&](const ProcessResult& res, std::string* mismatchReason) -> bool {
        for (const std::string& s : opts.anyGreps) {
            if (res.out.find(s) == std::string::npos && res.err.find(s) == std::string::npos) {
                if (mismatchReason)
                    *mismatchReason = "--grep '" + s + "' did not match stdout or stderr";
                return false;
            }
        }
        for (const std::string& s : opts.outGreps) {
            if (res.out.find(s) == std::string::npos) {
                if (mismatchReason)
                    *mismatchReason = "--out-grep '" + s + "' did not match stdout";
                return false;
            }
        }
        for (const std::string& s : opts.errGreps) {
            if (res.err.find(s) == std::string::npos) {
                if (mismatchReason)
                    *mismatchReason = "--err-grep '" + s + "' did not match stderr";
                return false;
            }
        }
        return true;
    };

    std::vector<std::size_t> active(units.size());
    std::iota(active.begin(), active.end(), 0);
    const std::size_t originalUnits = units.size();
    const std::string initialMaterialized = materialize(active);
    const std::size_t originalBytes = rawBytes.size();

    // Baseline check on initial input (for jsonl mode, runs on normalized JSONL records so
    // subsequent removals share identical framing; for lines/bytes, initialMaterialized ==
    // rawBytes).
    auto baseRun = executeCandidate(initialMaterialized);
    if (!baseRun) {
        say(err, "forge shrink: " + baseRun.error() + "\n");
        return 1;
    }

    int targetExitCode = baseRun->exitCode;
    if (opts.expectedExitCode) {
        if (baseRun->exitCode != *opts.expectedExitCode) {
            say(err, "forge shrink: initial input exited with " + std::to_string(baseRun->exitCode) +
                         ", expected " + std::to_string(*opts.expectedExitCode) + "\n");
            return 1;
        }
        targetExitCode = *opts.expectedExitCode;
    } else if (baseRun->exitCode == 0) {
        say(err, "forge shrink: initial input exited with 0; pass a failing input or --exit-code 0\n");
        return 1;
    }

    std::string matcherError;
    if (!checkOutputMatchers(*baseRun, &matcherError)) {
        say(err, "forge shrink: initial input failed predicate: " + matcherError + "\n");
        return 1;
    }

    say(err, "forge shrink: verified failure (exit " + std::to_string(targetExitCode) + ", " +
                 std::to_string(originalUnits) + " " + modeName + " units, " + std::to_string(originalBytes) +
                 " bytes)\n");

    std::unordered_map<ContentKey, bool, ContentKeyHash> cache;
    cache.emplace(hashContent(initialMaterialized), true);

    std::size_t runsExecuted = 1;
    std::size_t cacheHits = 0;
    std::size_t subsetsTested = 0;
    std::size_t complementsTested = 0;
    bool exhaustedBudget = false;
    bool runtimeFailed = false;
    std::string runtimeError;

    auto testIndices = [&](std::span<const std::size_t> candidateIdx, bool isSubset) -> std::optional<bool> {
        std::string candBytes = materialize(candidateIdx);
        ContentKey key = hashContent(candBytes);
        if (auto it = cache.find(key); it != cache.end()) {
            ++cacheHits;
            return it->second;
        }
        if (opts.maxRuns && runsExecuted >= *opts.maxRuns) {
            exhaustedBudget = true;
            return std::nullopt;
        }
        if (isSubset)
            ++subsetsTested;
        else
            ++complementsTested;
        ++runsExecuted;
        auto res = executeCandidate(candBytes);
        if (!res) {
            runtimeFailed = true;
            runtimeError = res.error();
            return std::nullopt;
        }
        bool failsSame = (res->exitCode == targetExitCode) && checkOutputMatchers(*res, nullptr);
        cache.emplace(key, failsSame);
        return failsSame;
    };

    bool oneMinimal = false;
    if (active.empty()) {
        oneMinimal = true;
    } else {
        // Test empty candidate first: if empty input reproduces the target failure, we finish in
        // one probe.
        auto emptyRes = testIndices({}, true);
        if (runtimeFailed) {
            say(err, "forge shrink: " + runtimeError + "\n");
            return 1;
        }
        if (emptyRes.has_value() && *emptyRes) {
            active.clear();
            oneMinimal = true;
        }
    }

    std::size_t granularity = 2;
    while (!oneMinimal && !exhaustedBudget && !active.empty()) {
        const std::size_t k = active.size();
        if (k == 1) {
            // Empty candidate was already tested above and did not reproduce the failure.
            oneMinimal = true;
            break;
        }
        std::size_t n = std::min(granularity, k);
        bool reduced = false;

        // Pass 1: single-chunk subsets when n > 2 (for n == 2, subsets equal the complements).
        if (n > 2) {
            for (std::size_t c = 0; c < n; ++c) {
                std::size_t c0 = (c * k) / n;
                std::size_t c1 = ((c + 1) * k) / n;
                if (c1 <= c0)
                    continue;
                std::span<const std::size_t> sub(active.data() + c0, c1 - c0);
                auto ok = testIndices(sub, true);
                if (runtimeFailed) {
                    say(err, "forge shrink: " + runtimeError + "\n");
                    return 1;
                }
                if (!ok.has_value())
                    break;
                if (*ok) {
                    std::vector<std::size_t> next(sub.begin(), sub.end());
                    active = std::move(next);
                    granularity = 2;
                    reduced = true;
                    break;
                }
            }
        }
        if (reduced || exhaustedBudget)
            continue;

        // Pass 2: complements (remove chunk c, keep remaining chunks).
        for (std::size_t c = 0; c < n; ++c) {
            std::size_t c0 = (c * k) / n;
            std::size_t c1 = ((c + 1) * k) / n;
            if (c1 <= c0)
                continue;
            std::vector<std::size_t> comp;
            comp.reserve(k - (c1 - c0));
            comp.insert(comp.end(), active.begin(), active.begin() + static_cast<std::ptrdiff_t>(c0));
            comp.insert(comp.end(), active.begin() + static_cast<std::ptrdiff_t>(c1), active.end());
            auto ok = testIndices(comp, false);
            if (runtimeFailed) {
                say(err, "forge shrink: " + runtimeError + "\n");
                return 1;
            }
            if (!ok.has_value())
                break;
            if (*ok) {
                active = std::move(comp);
                granularity = std::max<std::size_t>(n - 1, 2);
                reduced = true;
                break;
            }
        }
        if (reduced || exhaustedBudget)
            continue;

        if (n >= k) {
            oneMinimal = true;
            break;
        }
        granularity = std::min(k, n * 2);
    }

    const std::string minimizedBytes = materialize(active);
    const std::size_t minUnits = active.size();
    const std::size_t minByteCount = minimizedBytes.size();

    // Release memory-mapped input before --in-place replaces inputPath on Windows!
    *mapped = MappedFile{};

    std::optional<std::string> writtenTo;
    if (opts.inPlace) {
        if (auto r = replaceFileContents(opts.inputPath, minimizedBytes); !r) {
            say(err, "forge shrink: " + r.error() + "\n");
            return 1;
        }
        writtenTo = opts.inputPath;
    } else if (opts.outPath) {
        if (auto w = writeFileBinary(pathFromUtf8(*opts.outPath), minimizedBytes); !w) {
            say(err, "forge shrink: " + w.error() + "\n");
            return 1;
        }
        writtenTo = *opts.outPath;
    }

    double reductionPct = originalBytes > 0
                              ? (100.0 * (static_cast<double>(originalBytes) - static_cast<double>(minByteCount)) /
                                 static_cast<double>(originalBytes))
                              : 0.0;

    say(err, "forge shrink: " + std::to_string(originalUnits) + " -> " + std::to_string(minUnits) + " " + modeName +
                 " units (" + std::to_string(originalBytes) + " -> " + std::to_string(minByteCount) + " bytes) in " +
                 std::to_string(runsExecuted) + " runs (" + std::to_string(cacheHits) + " cache hits)\n");

    if (opts.text) {
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "mode: %s | exit: %d | units: %zu -> %zu | bytes: %zu -> %zu (%.1f%% smaller)\n"
                      "runs: %zu | cacheHits: %zu | oneMinimal: %s%s\n",
                      modeName, targetExitCode, originalUnits, minUnits, originalBytes, minByteCount, reductionPct,
                      runsExecuted, cacheHits, oneMinimal ? "yes" : "no",
                      exhaustedBudget ? " (max-runs reached)" : "");
        std::string textOut = buf;
        if (!writtenTo && validateUtf8(minimizedBytes) && minimizedBytes.size() <= 65536) {
            textOut += "--- minimized ---\n";
            textOut += minimizedBytes;
            if (!minimizedBytes.empty() && minimizedBytes.back() != '\n')
                textOut.push_back('\n');
        }
        say(out, textOut);
        return 0;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("mode").string(modeName);
    jw.key("inputPath").string(slashes(opts.inputPath));
    jw.key("outputPath");
    if (writtenTo)
        jw.string(slashes(*writtenTo));
    else
        jw.null();
    jw.key("targetExitCode").integer(targetExitCode);
    jw.key("originalUnits").integer(originalUnits);
    jw.key("minimizedUnits").integer(minUnits);
    jw.key("originalBytes").integer(originalBytes);
    jw.key("minimizedBytes").integer(minByteCount);
    jw.key("reductionPct").number(reductionPct, 2);
    jw.key("runsExecuted").integer(runsExecuted);
    jw.key("subsetsTested").integer(subsetsTested);
    jw.key("complementsTested").integer(complementsTested);
    jw.key("cacheHits").integer(cacheHits);
    jw.key("oneMinimal").boolean(oneMinimal);
    jw.key("exhaustedBudget").boolean(exhaustedBudget);
    if (active.size() <= 4096) {
        jw.key("keptIndices").beginArray();
        for (std::size_t idx : active)
            jw.integer(idx);
        jw.endArray();
    }
    if (!writtenTo && validateUtf8(minimizedBytes) && minimizedBytes.size() <= 65536)
        jw.key("minimizedText").string(minimizedBytes);
    jw.endObject();
    say(out, jw.text() + "\n");
    return 0;
}
