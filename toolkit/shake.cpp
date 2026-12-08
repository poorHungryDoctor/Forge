// forge shake: rerun a command across disposable worktrees varying one factor at a time to detect
// nondeterminism.
#include "forge.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr std::string_view shakeUsage =
    "usage: forge shake [--in PATH...] [--out RELPATH...] [--factors LIST]\n"
    "                   [--threads-var NAME] [--repeats N] [--allow-nonzero] [--text]\n"
    "                   -- <cmd> [args...]\n"
    "\n"
    "  --in PATH           relative input file or directory to stage into\n"
    "                      each worktree\n"
    "  --out RELPATH       relative output file or directory to compare\n"
    "                      (default: all new/modified files)\n"
    "  --factors LIST      comma-separated factors (default:\n"
    "                      repeat,path,order,tz,locale,threads;\n"
    "                      opt-in: init)\n"
    "  --threads-var NAME  application thread-count env var to vary\n"
    "                      under 'threads' (1 vs 4)\n"
    "  --repeats N         runs under 'repeat' factor (default 1, 1-100)\n"
    "  --allow-nonzero     accept nonzero baseline exit code\n"
    "                      (default requires baseline exit 0)\n"
    "  --text              human-readable summary instead of compact JSON\n"
    "\n"
    "Varies one factor at a time against a baseline run in isolated temporary\n"
    "worktrees, comparing exit code, stdout, and output files byte for byte.\n"
    "\n"
    "Factor 'init' finds reads of uninitialized memory. The command must compile\n"
    "    the code with clang, clang++ or clang-cl (not cl.exe or GCC) INSIDE its\n"
    "    worktree: every run sets CCC_OVERRIDE_OPTIONS so the compiler fills\n"
    "    automatic variables with zero (baseline) or a 0xAA pattern ('init' run),\n"
    "    and a run whose stderr lacks the driver's\n"
    "    '### Adding argument -ftrivial-auto-var-init=' line is an error. A build\n"
    "    directory outside the worktree can leave up-to-date objects unpoisoned: the\n"
    "    line proves one compile ran, not that every object was rebuilt. On Linux\n"
    "    the heap is also varied (MALLOC_PERTURB_ 255 vs 85); on Windows it is not.\n"
    "    Stderr is never compared.\n"
    "Exit 0 all runs byte-identical, 1 process/IO/baseline failure, 2 bad args,\n"
    "3 nondeterminism found.\n";

struct ShakeOptions {
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    std::vector<std::string> factors;
    std::optional<std::string> threadsVar;
    std::size_t repeats = 1;
    bool allowNonzero = false;
    bool text = false;
    std::vector<std::string> command;
};

bool isSafeRelativeSubpath(std::string_view p)
{
    if (p.empty() || isAbsolutePath(p))
        return false;
    std::filesystem::path fp = pathFromUtf8(p).lexically_normal();
    if (fp.empty() || fp == ".")
        return false;
    for (const auto& part : fp) {
        if (part == "..")
            return false;
    }
    return true;
}

bool isValidEnvName(std::string_view name)
{
    if (name.empty())
        return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        char c = name[i];
        bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
        bool digit = (c >= '0' && c <= '9');
        if (i == 0 ? !alpha : !(alpha || digit))
            return false;
    }
    return true;
}

std::expected<ShakeOptions, std::string> parseShakeOptions(std::span<const std::string_view> args)
{
    ShakeOptions opts;
    bool hasFactors = false;
    std::size_t i = 0;

    while (i < args.size() && args[i] != "--") {
        std::string_view a = args[i];
        if (a == "--allow-nonzero") {
            opts.allowNonzero = true;
            ++i;
            continue;
        }
        if (a == "--text") {
            opts.text = true;
            ++i;
            continue;
        }
        if (a != "--in" && a != "--out" && a != "--factors" && a != "--threads-var" && a != "--repeats")
            return std::unexpected("unknown option '" + std::string(a) + "'");
        if (i + 1 >= args.size() || args[i + 1] == "--")
            return std::unexpected("missing value for " + std::string(a));
        std::string_view val = args[++i];
        if (a == "--in") {
            if (!isSafeRelativeSubpath(val))
                return std::unexpected("--in must be a relative subpath inside the current directory: '" +
                                       std::string(val) + "'");
            opts.inputs.emplace_back(val);
        } else if (a == "--out") {
            if (!isSafeRelativeSubpath(val))
                return std::unexpected("--out must be a relative subpath inside the worktree: '" +
                                       std::string(val) + "'");
            opts.outputs.emplace_back(val);
        } else if (a == "--factors") {
            if (val.empty())
                return std::unexpected("--factors must not be empty");
            hasFactors = true;
            opts.factors.clear();
            std::size_t pos = 0;
            while (pos <= val.size()) {
                std::size_t comma = val.find(',', pos);
                std::string_view part = comma == std::string_view::npos ? val.substr(pos) : val.substr(pos, comma - pos);
                if (part != "repeat" && part != "path" && part != "order" && part != "tz" && part != "locale" &&
                    part != "threads" && part != "init") {
                    return std::unexpected("unknown factor '" + std::string(part) +
                                           "' (expected repeat,path,order,tz,locale,threads,init)");
                }
                if (std::find(opts.factors.begin(), opts.factors.end(), part) == opts.factors.end())
                    opts.factors.emplace_back(part);
                if (comma == std::string_view::npos)
                    break;
                pos = comma + 1;
            }
        } else if (a == "--threads-var") {
            if (!isValidEnvName(val))
                return std::unexpected("invalid environment variable name for --threads-var: '" + std::string(val) + "'");
            opts.threadsVar = std::string(val);
        } else if (a == "--repeats") {
            auto n = parseUnsignedInt64(val);
            if (!n || *n < 1 || *n > 100)
                return std::unexpected("--repeats must be an integer from 1 to 100");
            opts.repeats = static_cast<std::size_t>(*n);
        }
        ++i;
    }

    if (i >= args.size() || args[i] != "--" || i + 1 >= args.size() || args[i + 1].empty())
        return std::unexpected("expected -- <cmd> [args...] (see --help)");

    for (std::size_t k = i + 1; k < args.size(); ++k) {
        if (args[k].find('\0') != std::string_view::npos || !validateUtf8(args[k]))
            return std::unexpected("command arguments must be UTF-8 without NUL bytes");
        opts.command.emplace_back(args[k]);
    }

    if (!hasFactors)
        opts.factors = { "repeat", "path", "order", "tz", "locale", "threads" };

    return opts;
}

std::string hexHash64(std::uint64_t h)
{
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

struct StagedSource {
    std::vector<std::string> relDirs;  // sorted ascending
    std::map<std::string, std::string> files; // relPath ('/' separators) -> exact bytes
};

std::expected<StagedSource, std::string> collectInputs(std::span<const std::string> inputPaths)
{
    StagedSource staged;
    std::set<std::string> dirSet;

    auto addParentDirs = [&](const std::filesystem::path& rel) {
        for (auto p = rel.parent_path(); !p.empty() && p != "."; p = p.parent_path())
            dirSet.insert(pathToUtf8(p));
    };

    for (const std::string& rawIn : inputPaths) {
        std::filesystem::path rel = pathFromUtf8(rawIn).lexically_normal();
        std::error_code ec;
        auto st = std::filesystem::status(rel, ec);
        if (ec || !std::filesystem::exists(st))
            return std::unexpected("cannot read --in path '" + rawIn + "'");

        if (std::filesystem::is_regular_file(st)) {
            addParentDirs(rel);
            std::string relStr = pathToUtf8(rel);
            auto content = readFile(relStr);
            if (!content)
                return std::unexpected(content.error());
            staged.files[relStr] = std::move(*content);
        } else if (std::filesystem::is_directory(st)) {
            dirSet.insert(pathToUtf8(rel));
            for (std::filesystem::recursive_directory_iterator it(rel, ec), end; !ec && it != end; it.increment(ec)) {
                const auto& entryPath = it->path();
                auto est = it->symlink_status(ec);
                if (ec)
                    return std::unexpected("cannot inspect '" + pathToUtf8(entryPath) + "': " + ec.message());
                if (std::filesystem::is_symlink(est))
                    continue;
                std::filesystem::path normRel = entryPath.lexically_normal();
                if (std::filesystem::is_directory(est)) {
                    dirSet.insert(pathToUtf8(normRel));
                } else if (std::filesystem::is_regular_file(est)) {
                    addParentDirs(normRel);
                    std::string relStr = pathToUtf8(normRel);
                    auto content = readFile(relStr);
                    if (!content)
                        return std::unexpected(content.error());
                    staged.files[relStr] = std::move(*content);
                }
            }
            if (ec)
                return std::unexpected("cannot walk '" + rawIn + "': " + ec.message());
        } else {
            return std::unexpected("unsupported --in file type: '" + rawIn + "'");
        }
    }

    staged.relDirs.assign(dirSet.begin(), dirSet.end());
    return staged;
}

std::expected<void, std::string> populateWorktree(const std::filesystem::path& worktree, const StagedSource& staged,
                                                  bool reverseOrder, std::filesystem::file_time_type baseMtime)
{
    std::error_code ec;
    std::filesystem::create_directories(worktree, ec);
    if (ec)
        return std::unexpected("cannot create worktree '" + pathToUtf8(worktree) + "': " + ec.message());

    // Create parent directories shallow-to-deep, reversing sibling order when reverseOrder is set.
    std::vector<std::string> dirs = staged.relDirs;
    std::sort(dirs.begin(), dirs.end(), [&](const std::string& a, const std::string& b) {
        std::size_t da = static_cast<std::size_t>(std::count(a.begin(), a.end(), '/'));
        std::size_t db = static_cast<std::size_t>(std::count(b.begin(), b.end(), '/'));
        if (da != db)
            return da < db;
        return reverseOrder ? (a > b) : (a < b);
    });
    for (const std::string& d : dirs) {
        std::filesystem::create_directories(worktree / pathFromUtf8(d), ec);
        if (ec)
            return std::unexpected("cannot create directory '" + d + "': " + ec.message());
    }

    std::vector<const std::pair<const std::string, std::string>*> fileEntries;
    fileEntries.reserve(staged.files.size());
    for (const auto& kv : staged.files)
        fileEntries.push_back(&kv);
    if (reverseOrder)
        std::reverse(fileEntries.begin(), fileEntries.end());

    for (std::size_t idx = 0; idx < fileEntries.size(); ++idx) {
        const auto& [rel, bytes] = *fileEntries[idx];
        std::filesystem::path dst = worktree / pathFromUtf8(rel);
        {
            std::ofstream ofs(dst, std::ios::binary);
            if (!ofs)
                return std::unexpected("cannot write staged file '" + rel + "'");
            if (!bytes.empty()) {
                ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                if (!ofs)
                    return std::unexpected("cannot write staged file '" + rel + "'");
            }
        }
        auto targetTime = reverseOrder ? (baseMtime - std::chrono::seconds((idx + 1) * 2)) : baseMtime;
        std::filesystem::last_write_time(dst, targetTime, ec);
    }
    return {};
}

struct RunConfig {
    std::string worktreeLabel;
    bool reverseOrder = false;
    std::string initMode; // "zero" or "pattern" when the init factor is active, else empty
    std::vector<std::pair<std::string, std::string>> env;
};

struct CapturedRun {
    int exitCode = 0;
    std::string stdoutBytes;
    std::map<std::string, std::string> outputFiles; // relPath -> bytes
};

std::expected<CapturedRun, std::string>
executeShakeRun(const std::filesystem::path& worktree, const StagedSource& staged, const ShakeOptions& opts,
                const RunConfig& cfg, std::filesystem::file_time_type baseMtime)
{
    if (auto pop = populateWorktree(worktree, staged, cfg.reverseOrder, baseMtime); !pop)
        return std::unexpected(pop.error());

    std::string worktreeUtf8 = pathToUtf8(worktree);
    auto proc = runProcess(opts.command.front(), std::span<const std::string>(opts.command).subspan(1), "",
                           worktreeUtf8, cfg.env);
    if (!proc)
        return std::unexpected(proc.error());

    // Not compared: the driver's trace line differs by mode by design. It is only the proof that
    // the poison flag reached a compile.
    if (!cfg.initMode.empty() &&
        proc->err.find("### Adding argument -ftrivial-auto-var-init=" + cfg.initMode) == std::string::npos) {
        return std::unexpected("init: the '" + cfg.worktreeLabel + "' run's stderr has no '### Adding argument "
                               "-ftrivial-auto-var-init=" + cfg.initMode + "' line from the compiler driver: the command "
                               "must compile with clang, clang++ or clang-cl (MSVC cl.exe and GCC are unsupported), "
                               "and the build must happen inside the staged worktree");
    }

    CapturedRun cap;
    cap.exitCode = proc->exitCode;
    cap.stdoutBytes = std::move(proc->out);

    auto captureFile = [&](const std::filesystem::path& absPath, const std::string& relStr) -> std::optional<std::string> {
        auto bytes = readFile(pathToUtf8(absPath));
        if (!bytes)
            return bytes.error();
        cap.outputFiles[relStr] = std::move(*bytes);
        return std::nullopt;
    };

    std::error_code ec;
    if (!opts.outputs.empty()) {
        for (const std::string& rawOut : opts.outputs) {
            std::filesystem::path rel = pathFromUtf8(rawOut).lexically_normal();
            std::filesystem::path target = worktree / rel;
            auto st = std::filesystem::status(target, ec);
            if (ec || !std::filesystem::exists(st))
                continue;
            if (std::filesystem::is_regular_file(st)) {
                if (auto errStr = captureFile(target, pathToUtf8(rel)))
                    return std::unexpected(*errStr);
            } else if (std::filesystem::is_directory(st)) {
                for (std::filesystem::recursive_directory_iterator it(target, ec), end; !ec && it != end;
                     it.increment(ec)) {
                    if (it->is_regular_file(ec)) {
                        auto relFile = std::filesystem::relative(it->path(), worktree, ec);
                        if (!ec) {
                            if (auto errStr = captureFile(it->path(), pathToUtf8(relFile)))
                                return std::unexpected(*errStr);
                        }
                    }
                }
            }
        }
    } else {
        for (std::filesystem::recursive_directory_iterator it(worktree, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec))
                continue;
            auto relFile = std::filesystem::relative(it->path(), worktree, ec);
            if (ec)
                continue;
            std::string relStr = pathToUtf8(relFile);
            auto bytes = readFile(pathToUtf8(it->path()));
            if (!bytes)
                return std::unexpected(bytes.error());
            auto stagedIt = staged.files.find(relStr);
            if (stagedIt == staged.files.end() || stagedIt->second != *bytes)
                cap.outputFiles[relStr] = std::move(*bytes);
        }
    }

    return cap;
}

std::size_t firstDiffByte(std::string_view a, std::string_view b)
{
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i] != b[i])
            return i;
    }
    return n;
}

struct FileDiffDetail {
    std::string path;
    std::size_t firstDiffOffset = 0;
    std::size_t baselineBytes = 0;
    std::size_t perturbedBytes = 0;
    std::string baselineHash;
    std::string perturbedHash;
};

struct SnapshotComparison {
    bool identical = true;
    bool exitCodeChanged = false;
    int baselineExitCode = 0;
    int perturbedExitCode = 0;
    bool stdoutChanged = false;
    std::size_t stdoutFirstDiffOffset = 0;
    std::size_t baselineStdoutBytes = 0;
    std::size_t perturbedStdoutBytes = 0;
    std::string baselineStdoutHash;
    std::string perturbedStdoutHash;
    std::vector<std::string> addedFiles;
    std::vector<std::string> removedFiles;
    std::vector<FileDiffDetail> modifiedFiles;
};

SnapshotComparison compareCapturedRuns(const CapturedRun& base, const CapturedRun& pert)
{
    SnapshotComparison cmp;
    cmp.baselineExitCode = base.exitCode;
    cmp.perturbedExitCode = pert.exitCode;
    if (base.exitCode != pert.exitCode) {
        cmp.identical = false;
        cmp.exitCodeChanged = true;
    }
    if (base.stdoutBytes != pert.stdoutBytes) {
        cmp.identical = false;
        cmp.stdoutChanged = true;
        cmp.stdoutFirstDiffOffset = firstDiffByte(base.stdoutBytes, pert.stdoutBytes);
        cmp.baselineStdoutBytes = base.stdoutBytes.size();
        cmp.perturbedStdoutBytes = pert.stdoutBytes.size();
        cmp.baselineStdoutHash = hexHash64(fnv1a64(base.stdoutBytes));
        cmp.perturbedStdoutHash = hexHash64(fnv1a64(pert.stdoutBytes));
    }

    for (const auto& [path, pBytes] : pert.outputFiles) {
        auto bit = base.outputFiles.find(path);
        if (bit == base.outputFiles.end()) {
            cmp.identical = false;
            cmp.addedFiles.push_back(path);
        } else if (bit->second != pBytes) {
            cmp.identical = false;
            cmp.modifiedFiles.push_back({ path, firstDiffByte(bit->second, pBytes), bit->second.size(), pBytes.size(),
                                          hexHash64(fnv1a64(bit->second)), hexHash64(fnv1a64(pBytes)) });
        }
    }
    for (const auto& [path, bBytes] : base.outputFiles) {
        (void)bBytes;
        if (!pert.outputFiles.contains(path)) {
            cmp.identical = false;
            cmp.removedFiles.push_back(path);
        }
    }
    return cmp;
}

void writeRunConfigJson(JsonWriter& jw, const RunConfig& cfg)
{
    jw.beginObject();
    jw.key("worktree").string(cfg.worktreeLabel);
    jw.key("fileCreationOrder").string(cfg.reverseOrder ? "descending" : "ascending");
    jw.key("env").beginObject();
    for (const auto& [k, v] : cfg.env)
        jw.key(k).string(v);
    jw.endObject();
    jw.endObject();
}

void writeComparisonJson(JsonWriter& jw, const SnapshotComparison& cmp)
{
    jw.beginObject();
    jw.key("exitCodeChanged").boolean(cmp.exitCodeChanged);
    if (cmp.exitCodeChanged) {
        jw.key("baselineExitCode").integer(cmp.baselineExitCode);
        jw.key("perturbedExitCode").integer(cmp.perturbedExitCode);
    }
    jw.key("stdoutChanged").boolean(cmp.stdoutChanged);
    if (cmp.stdoutChanged) {
        jw.key("stdoutFirstDiffOffset").integer(cmp.stdoutFirstDiffOffset);
        jw.key("baselineStdoutBytes").integer(cmp.baselineStdoutBytes);
        jw.key("perturbedStdoutBytes").integer(cmp.perturbedStdoutBytes);
        jw.key("baselineStdoutHash").string(cmp.baselineStdoutHash);
        jw.key("perturbedStdoutHash").string(cmp.perturbedStdoutHash);
    }
    jw.key("addedFiles").beginArray();
    for (const std::string& p : cmp.addedFiles)
        jw.string(p);
    jw.endArray();
    jw.key("removedFiles").beginArray();
    for (const std::string& p : cmp.removedFiles)
        jw.string(p);
    jw.endArray();
    jw.key("modifiedFiles").beginArray();
    for (const FileDiffDetail& f : cmp.modifiedFiles) {
        jw.beginObject()
            .key("path")
            .string(f.path)
            .key("firstDiffOffset")
            .integer(f.firstDiffOffset)
            .key("baselineBytes")
            .integer(f.baselineBytes)
            .key("perturbedBytes")
            .integer(f.perturbedBytes)
            .key("baselineHash")
            .string(f.baselineHash)
            .key("perturbedHash")
            .string(f.perturbedHash)
            .endObject();
    }
    jw.endArray();
    jw.endObject();
}

struct TempRootGuard {
    std::filesystem::path dir;
    TempRootGuard() = default;
    TempRootGuard(const TempRootGuard&) = delete;
    TempRootGuard& operator=(const TempRootGuard&) = delete;
    ~TempRootGuard() noexcept
    {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};

} // namespace

int shakeCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    for (std::string_view a : args) {
        if (a == "--")
            break;
        if (a == "--help" || a == "-h") {
            sayHelp(out, shakeUsage);
            return 0;
        }
    }

    auto optsExp = parseShakeOptions(args);
    if (!optsExp) {
        say(err, "forge shake: " + optsExp.error() + "\n");
        return 2;
    }
    const ShakeOptions& opts = *optsExp;

    auto stagedExp = collectInputs(opts.inputs);
    if (!stagedExp) {
        say(err, "forge shake: " + stagedExp.error() + "\n");
        return 1;
    }
    const StagedSource& staged = *stagedExp;

    static std::atomic<unsigned> seq{ 0 };
    std::error_code ec;
    auto tmpSys = std::filesystem::temp_directory_path(ec);
    if (ec) {
        say(err, "forge shake: cannot locate temporary directory: " + ec.message() + "\n");
        return 1;
    }
    TempRootGuard rootGuard;
    rootGuard.dir = tmpSys / pathFromUtf8("forge-shake-" + std::to_string(seq.fetch_add(1)) + "-" +
                                          std::to_string(reinterpret_cast<std::uintptr_t>(&rootGuard)));
    std::filesystem::create_directories(rootGuard.dir, ec);
    if (ec) {
        say(err, "forge shake: cannot create temporary workspace: " + ec.message() + "\n");
        return 1;
    }
    const auto fixedMtime = std::filesystem::file_time_type::clock::now();

    const bool initSelected = std::find(opts.factors.begin(), opts.factors.end(), "init") != opts.factors.end();
    // initVaried: the 'init' factor's run (pattern fill, 0xAA heap), else the baseline's (zero fill, 0x00 heap).
    auto makeBaselineEnv = [&](std::string_view tz, std::string_view lc, std::string_view threads,
                               bool initVaried = false) {
        std::vector<std::pair<std::string, std::string>> env{
            { "TZ", std::string(tz) },
            { "LC_ALL", std::string(lc) },
            { "LANG", std::string(lc) },
            { "OMP_NUM_THREADS", std::string(threads) },
            { "RAYON_NUM_THREADS", std::string(threads) },
            { "MKL_NUM_THREADS", std::string(threads) },
            { "OPENBLAS_NUM_THREADS", std::string(threads) }
        };
        if (opts.threadsVar && *opts.threadsVar != "OMP_NUM_THREADS" && *opts.threadsVar != "RAYON_NUM_THREADS" &&
            *opts.threadsVar != "MKL_NUM_THREADS" && *opts.threadsVar != "OPENBLAS_NUM_THREADS") {
            env.emplace_back(*opts.threadsVar, std::string(threads));
        }
        if (initSelected) {
            env.emplace_back("CCC_OVERRIDE_OPTIONS",
                             std::string("+-ftrivial-auto-var-init=") + (initVaried ? "pattern" : "zero"));
#ifndef _WIN32
            // glibc fills new allocations with this byte: 0x00 (255 = ~0xFF) vs 0xAA (85 = ~0xAA).
            env.emplace_back("MALLOC_PERTURB_", initVaried ? "85" : "255");
#endif
        }
        return env;
    };

    RunConfig baseCfg;
    baseCfg.worktreeLabel = "baseline";
    baseCfg.reverseOrder = false;
    baseCfg.initMode = initSelected ? "zero" : "";
    baseCfg.env = makeBaselineEnv("UTC0", "C", "1");

    say(err, "forge shake: running baseline\n");
    auto baseRunExp = executeShakeRun(rootGuard.dir / "baseline", staged, opts, baseCfg, fixedMtime);
    if (!baseRunExp) {
        say(err, "forge shake: " + baseRunExp.error() + "\n");
        return 1;
    }
    const CapturedRun& baseRun = *baseRunExp;
    if (!opts.allowNonzero && baseRun.exitCode != 0) {
        say(err, "forge shake: baseline command exited with code " + std::to_string(baseRun.exitCode) +
                     " (pass --allow-nonzero if expected)\n");
        return 1;
    }

    struct FactorReport {
        std::string factor;
        std::string status; // "identical", "differed", "skipped_no_inputs"
        std::string note;
        RunConfig perturbedConfig;
        SnapshotComparison diff;
    };
    std::vector<FactorReport> reports;
    std::size_t runsExecuted = 1;
    std::optional<std::size_t> firstDiffIndex;

    for (const std::string& factor : opts.factors) {
        if (factor == "order" && staged.files.empty() && staged.relDirs.empty()) {
            FactorReport rep;
            rep.factor = factor;
            rep.status = "skipped_no_inputs";
            rep.note = "no --in paths declared; file creation order had no inputs to vary";
            reports.push_back(std::move(rep));
            continue;
        }

        std::size_t iterations = (factor == "repeat") ? opts.repeats : 1;
        FactorReport rep;
        rep.factor = factor;
        rep.status = "identical";

        for (std::size_t iter = 0; iter < iterations; ++iter) {
            RunConfig pCfg = baseCfg;
            std::filesystem::path pWorktree;
            if (factor == "repeat") {
                pCfg.worktreeLabel = "repeat_" + std::to_string(iter + 1);
                pWorktree = rootGuard.dir / pCfg.worktreeLabel;
            } else if (factor == "path") {
                pCfg.worktreeLabel = "deep_worktree_perturbation/nested_build_dir/work";
                pWorktree = rootGuard.dir / "deep_worktree_perturbation" / "nested_build_dir" / "work";
            } else if (factor == "order") {
                pCfg.worktreeLabel = "order_reverse";
                pCfg.reverseOrder = true;
                pWorktree = rootGuard.dir / "order_reverse";
            } else if (factor == "tz") {
                pCfg.worktreeLabel = "tz_pst8pdt";
                pCfg.env = makeBaselineEnv("PST8PDT", "C", "1");
                pWorktree = rootGuard.dir / "tz_pst8pdt";
            } else if (factor == "locale") {
                pCfg.worktreeLabel = "locale_utf8";
                pCfg.env = makeBaselineEnv("UTC0", "en_US.UTF-8", "1");
                pWorktree = rootGuard.dir / "locale_utf8";
            } else if (factor == "init") {
                pCfg.worktreeLabel = "init_pattern";
                pCfg.initMode = "pattern";
                pCfg.env = makeBaselineEnv("UTC0", "C", "1", true);
                pWorktree = rootGuard.dir / "init_pattern";
#ifdef _WIN32
                rep.note = "stack variables only: the heap is not varied on Windows (no unelevated mechanism)";
#endif
            } else {
                pCfg.worktreeLabel = "threads_4";
                pCfg.env = makeBaselineEnv("UTC0", "C", "4");
                pWorktree = rootGuard.dir / "threads_4";
            }

            say(err, "forge shake: testing factor '" + factor + "'\n");
            ++runsExecuted;
            auto pRun = executeShakeRun(pWorktree, staged, opts, pCfg, fixedMtime);
            if (!pRun) {
                say(err, "forge shake: " + pRun.error() + "\n");
                return 1;
            }
            SnapshotComparison cmp = compareCapturedRuns(baseRun, *pRun);
            rep.perturbedConfig = std::move(pCfg);
            if (!cmp.identical) {
                rep.status = "differed";
                rep.diff = std::move(cmp);
                break;
            }
        }

        if (rep.status == "differed" && !firstDiffIndex)
            firstDiffIndex = reports.size();
        reports.push_back(std::move(rep));
    }

    const bool deterministic = !firstDiffIndex.has_value();

    if (opts.text) {
        std::string textOut = std::string("deterministic: ") + (deterministic ? "yes" : "no") +
                              " | runs: " + std::to_string(runsExecuted) +
                              " | baselineFiles: " + std::to_string(baseRun.outputFiles.size()) + "\n";
        for (const FactorReport& r : reports) {
            textOut += "  " + r.factor + ": " + r.status;
            if (!r.note.empty())
                textOut += " (" + r.note + ")";
            if (r.status == "differed") {
                if (r.diff.exitCodeChanged)
                    textOut += " [exit " + std::to_string(r.diff.baselineExitCode) + " -> " +
                               std::to_string(r.diff.perturbedExitCode) + "]";
                if (r.diff.stdoutChanged)
                    textOut += " [stdout diff at byte " + std::to_string(r.diff.stdoutFirstDiffOffset) + "]";
                for (const auto& f : r.diff.modifiedFiles)
                    textOut += " [" + f.path + " diff at byte " + std::to_string(f.firstDiffOffset) + "]";
            }
            textOut += '\n';
        }
        say(out, textOut);
        return deterministic ? 0 : 3;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("deterministic").boolean(deterministic);
    jw.key("runsExecuted").integer(runsExecuted);
    jw.key("baselineExitCode").integer(baseRun.exitCode);
    jw.key("baselineStdoutBytes").integer(baseRun.stdoutBytes.size());
    jw.key("baselineOutputFiles").integer(baseRun.outputFiles.size());

    jw.key("differingFactors").beginArray();
    for (const FactorReport& r : reports) {
        if (r.status == "differed")
            jw.string(r.factor);
    }
    jw.endArray();

    if (firstDiffIndex) {
        const FactorReport& first = reports[*firstDiffIndex];
        jw.key("minimalDiffPair").beginObject();
        jw.key("factor").string(first.factor);
        jw.key("baseline");
        writeRunConfigJson(jw, baseCfg);
        jw.key("perturbed");
        writeRunConfigJson(jw, first.perturbedConfig);
        jw.key("diff");
        writeComparisonJson(jw, first.diff);
        jw.endObject();
    } else {
        jw.key("minimalDiffPair").null();
    }

    jw.key("factors").beginArray();
    for (const FactorReport& r : reports) {
        jw.beginObject();
        jw.key("factor").string(r.factor);
        jw.key("status").string(r.status);
        if (!r.note.empty())
            jw.key("note").string(r.note);
        if (r.status == "differed") {
            jw.key("diff");
            writeComparisonJson(jw, r.diff);
        }
        jw.endObject();
    }
    jw.endArray();

    jw.endObject();
    say(out, jw.text() + "\n");
    return deterministic ? 0 : 3;
}
