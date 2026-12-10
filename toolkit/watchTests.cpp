// Tests of watch.cpp, run by tests.cpp.
#include "tests.h"

double watchLinearSlopeMbPerMin(std::span<const std::pair<double, double>> samples);
std::vector<std::string> watchReadLogChunk(std::string_view logPath, std::uint64_t& readOffset, std::string& partialLine,
                                           bool flushPartial, std::uint64_t& bytesAdded);
void watchUpdatePeak(std::optional<std::pair<double, double>>& peak, double value, double atSec);

namespace {
struct WatchTempFile {
    std::filesystem::path path;
    explicit WatchTempFile(std::string_view name)
    {
        path = std::filesystem::temp_directory_path() / pathFromUtf8(name);
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    WatchTempFile(const WatchTempFile&) = delete;
    WatchTempFile& operator=(const WatchTempFile&) = delete;
    ~WatchTempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    std::string utf8() const { return pathToUtf8(path); }
};

void writeWatchTestFile(const std::filesystem::path& p, std::string_view content, bool append = false)
{
    std::ofstream out(p, append ? (std::ios::binary | std::ios::app) : (std::ios::binary | std::ios::trunc));
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
}

bool watchAlertsContainKind(const JsonValue& summary, std::string_view kind)
{
    const JsonValue* alerts = summary.get("alerts");
    if (!alerts || !alerts->isArray())
        return false;
    for (const auto& item : alerts->arrVal) {
        const JsonValue* k = item.get("kind");
        if (k && k->isString() && k->strVal == kind)
            return true;
    }
    return false;
}

void testWatchHelpAndInvalidArgs()
{
    Result help = runForge({ "watch", "--help" });
    CHECK(help.code == 0);
    CHECK(help.out.starts_with("usage: forge watch"));
    CHECK(help.err.empty());

    Result helpShort = runForge({ "watch", "-h" });
    CHECK(helpShort.code == 0);
    CHECK(helpShort.out == help.out);

    Result noTarget = runForge({ "watch" });
    CHECK(noTarget.code == 2);
    CHECK(!noTarget.err.empty());

    Result bothPidAndCmd = runForge({ "watch", "--pid", "123", "--", "echo", "hi" });
    CHECK(bothPidAndCmd.code == 2);

    Result badInterval = runForge({ "watch", "--interval-ms", "10", "--log", "dummy.log" });
    CHECK(badInterval.code == 2);

    Result badMetric = runForge({ "watch", "--metric", "missing_eq", "--log", "dummy.log" });
    CHECK(badMetric.code == 2);

    Result emptyDash = runForge({ "watch", "--" });
    CHECK(emptyDash.code == 2);

    Result unknownFlag = runForge({ "watch", "--not-a-flag", "--log", "dummy.log" });
    CHECK(unknownFlag.code == 2);

    Result missingLog = runForge({ "watch", "--log", "nonexistent_watch_test_file_12345.log", "--once" });
    CHECK(missingLog.code == 1);
}

void testWatchLogParsingAndEta()
{
    WatchTempFile log("forge_watch_parse.log");
    writeWatchTestFile(log.path,
                       "2026-12-01T12:00:00 step=100 epoch=1 loss=0.421 lr=1e-4 grad_norm=1.2 tok/s=4500 res: 0.05\n"
                       "2026-12-01T12:00:10 step=200 epoch=1 loss=0.310 lr=1e-4 grad_norm=0.9 tok/s=4600 res: 0.02\n");

    Result r = runForge({ "watch", "--log", log.utf8(), "--once", "--json", "--total-steps", "1000", "--metric",
                          "my_res=res:" });
    CHECK(r.code == 0);
    auto parsed = parseJsonDetailed(trim(r.out));
    CHECK(parsed.has_value());
    if (!parsed)
        return;
    CHECK(parsed->get("type") && parsed->get("type")->strOr() == "summary");
    CHECK(parsed->get("linesParsed") && parsed->get("linesParsed")->intOr() == 2);
    const JsonValue* metrics = parsed->get("metrics");
    CHECK(metrics && metrics->isObject());
    if (metrics) {
        CHECK(metrics->get("step") && std::abs(metrics->get("step")->doubleOr() - 200.0) < 1e-6);
        CHECK(metrics->get("loss") && std::abs(metrics->get("loss")->doubleOr() - 0.310) < 1e-6);
        CHECK(metrics->get("lr") && std::abs(metrics->get("lr")->doubleOr() - 1e-4) < 1e-9);
        CHECK(metrics->get("grad_norm") && std::abs(metrics->get("grad_norm")->doubleOr() - 0.9) < 1e-6);
        CHECK(metrics->get("tok/s") && std::abs(metrics->get("tok/s")->doubleOr() - 4600.0) < 1e-6);
        CHECK(metrics->get("my_res") && std::abs(metrics->get("my_res")->doubleOr() - 0.02) < 1e-6);
    }
    CHECK(parsed->get("stepsPerSec") && std::abs(parsed->get("stepsPerSec")->doubleOr() - 10.0) < 1e-3);
    CHECK(parsed->get("etaSeconds") && std::abs(parsed->get("etaSeconds")->doubleOr() - 80.0) < 1e-2);
}

void testWatchNanInfAndStrict()
{
    WatchTempFile log("forge_watch_nan.log");
    writeWatchTestFile(log.path,
                       "info: starting solver\n"
                       "step=10 loss=nan grad_norm=inf\n");

    Result r = runForge({ "watch", "--log", log.utf8(), "--once", "--json", "--strict" });
    CHECK(r.code == 3);
    auto parsed = parseJsonDetailed(trim(r.out));
    CHECK(parsed.has_value());
    if (!parsed)
        return;
    CHECK(parsed->get("criticalAlerts") && parsed->get("criticalAlerts")->boolOr(false));
    CHECK(watchAlertsContainKind(*parsed, "nan_inf"));
    const JsonValue* alerts = parsed->get("alerts");
    CHECK(alerts && alerts->isArray() && alerts->arrVal.size() == 2);
}

void testWatchSpikeDetection()
{
    WatchTempFile log("forge_watch_spike.log");
    writeWatchTestFile(log.path,
                       "step=1 loss=1.0\n"
                       "step=2 loss=1.1\n"
                       "step=3 loss=0.9\n"
                       "step=4 loss=1.0\n"
                       "step=5 loss=1.0\n"
                       "step=6 loss=12.0\n");

    Result r = runForge({ "watch", "--log", log.utf8(), "--once", "--json", "--spike-factor", "5.0" });
    CHECK(r.code == 0);
    auto parsed = parseJsonDetailed(trim(r.out));
    CHECK(parsed.has_value());
    if (!parsed)
        return;
    CHECK(watchAlertsContainKind(*parsed, "metric_spike"));
}

void testWatchFatalPatterns()
{
    WatchTempFile log("forge_watch_fatal.log");
    writeWatchTestFile(log.path,
                       "step=1 loss=0.5\n"
                       "RuntimeError: CUDA out of memory. Tried to allocate 2.00 GiB\n"
                       "SOLVER_DIVERGED_FATAL at rank 0\n");

    Result r = runForge({ "watch", "--log", log.utf8(), "--once", "--json", "--strict", "--detect-oom",
                          "--fail-pattern", "SOLVER_DIVERGED_FATAL" });
    CHECK(r.code == 3);
    auto parsed = parseJsonDetailed(trim(r.out));
    CHECK(parsed.has_value());
    if (!parsed)
        return;
    CHECK(watchAlertsContainKind(*parsed, "fatal_pattern"));
    const JsonValue* alerts = parsed->get("alerts");
    CHECK(alerts && alerts->isArray() && alerts->arrVal.size() == 2);
}

void testWatchLogRotationAndPartialLines()
{
    WatchTempFile log("forge_watch_rotate.log");
    std::uint64_t offset = 0;
    std::string partial;
    std::uint64_t bytesAdded = 0;

    // File not yet created: returns empty without error.
    auto l0 = watchReadLogChunk(log.utf8(), offset, partial, false, bytesAdded);
    CHECK(l0.empty() && offset == 0);

    // First write with trailing partial line.
    writeWatchTestFile(log.path, "step=1 loss=1.0\nstep=2 lo");
    auto l1 = watchReadLogChunk(log.utf8(), offset, partial, false, bytesAdded);
    CHECK(l1.size() == 1 && l1[0] == "step=1 loss=1.0");
    CHECK(partial == "step=2 lo");

    // Complete the partial line.
    writeWatchTestFile(log.path, "ss=0.8\n", true);
    auto l2 = watchReadLogChunk(log.utf8(), offset, partial, false, bytesAdded);
    CHECK(l2.size() == 1 && l2[0] == "step=2 loss=0.8");
    CHECK(partial.empty());

    // Simulate log rotation/truncation: smaller file than current offset.
    writeWatchTestFile(log.path, "step=1 loss=0.5\n", false);
    auto l3 = watchReadLogChunk(log.utf8(), offset, partial, false, bytesAdded);
    CHECK(l3.size() == 1 && l3[0] == "step=1 loss=0.5");
}

void testWatchMemoryLeakRegressionSlope()
{
    std::vector<std::pair<double, double>> flat = {
        { 0.0, 256.0 }, { 1.0, 256.0 }, { 2.0, 256.0 }, { 3.0, 256.0 }, { 4.0, 256.0 }
    };
    CHECK(std::abs(watchLinearSlopeMbPerMin(flat)) < 1e-6);

    std::vector<std::pair<double, double>> growing = {
        { 0.0, 100.0 }, { 1.0, 110.0 }, { 2.0, 120.0 }, { 3.0, 130.0 }, { 4.0, 140.0 }
    };
    CHECK(std::abs(watchLinearSlopeMbPerMin(growing) - 10.0) < 1e-6);
}

void testWatchReportsCurrentProcessAlive()
{
#ifdef _WIN32
    std::string pid = std::to_string(GetCurrentProcessId());
#else
    std::string pid = std::to_string(getpid());
#endif
    Result r = runForge({ "watch", "--pid", pid, "--once", "--json" });
    auto summary = parseJsonDetailed(trim(r.out));
    CHECK(r.code == 0 && summary);
    if (summary) {
        const auto* alive = summary->get("alive");
        CHECK(alive && alive->boolOr(false));
        const auto* count = summary->get("processCount");
        CHECK(count && count->intOr() == 1);
    }
}

void testWatchChildCommandWrapping()
{
#ifdef _WIN32
    Result ok = runForge({ "watch", "--json", "--interval-ms", "50", "--", "cmd.exe", "/c", "echo", "step=5", "loss=0.25" });
#else
    Result ok = runForge({ "watch", "--json", "--interval-ms", "50", "--", "/bin/sh", "-c", "echo step=5 loss=0.25" });
#endif
    CHECK(ok.code == 0);
    auto lines = splitLines(trim(ok.out));
    CHECK(!lines.empty());
    if (!lines.empty()) {
        auto summary = parseJsonDetailed(lines.back());
        CHECK(summary.has_value());
        if (summary) {
            CHECK(summary->get("type") && summary->get("type")->strOr() == "summary");
            CHECK(summary->get("exitCode") && summary->get("exitCode")->intOr(-1) == 0);
            const JsonValue* metrics = summary->get("metrics");
            CHECK(metrics && metrics->get("step") && std::abs(metrics->get("step")->doubleOr() - 5.0) < 1e-6);
            CHECK(metrics && metrics->get("loss") && std::abs(metrics->get("loss")->doubleOr() - 0.25) < 1e-6);
        }
    }

#ifdef _WIN32
    Result fail = runForge({ "watch", "--json", "--interval-ms", "50", "--", "cmd.exe", "/c", "exit", "7" });
#else
    Result fail = runForge({ "watch", "--json", "--interval-ms", "50", "--", "/bin/sh", "-c", "exit 7" });
#endif
    CHECK(fail.code == 7);
    auto failLines = splitLines(trim(fail.out));
    CHECK(!failLines.empty());
    if (!failLines.empty()) {
        auto summary = parseJsonDetailed(failLines.back());
        CHECK(summary.has_value());
        if (summary)
            CHECK(summary->get("exitCode") && summary->get("exitCode")->intOr(-1) == 7);
    }
}

// --stall-timeout-ms is milliseconds: a child silent for about a second stalls past 300 (it would
// not past 300 seconds) and not past 5000 (it would past 5000 microseconds or a truncation to 5).
void testWatchStallTimeoutIsMilliseconds()
{
    auto stalled = [](std::string_view timeoutMs) {
#ifdef _WIN32
        Result r = runForge({ "watch", "--json", "--interval-ms", "50", "--stall-timeout-ms", timeoutMs, "--", "cmd.exe",
                              "/c", "ping", "-n", "2", "127.0.0.1", ">nul" });
#else
        Result r = runForge({ "watch", "--json", "--interval-ms", "50", "--stall-timeout-ms", timeoutMs, "--", "/bin/sh",
                              "-c", "sleep 1" });
#endif
        CHECK(r.code == 0);
        auto lines = splitLines(trim(r.out));
        CHECK(!lines.empty());
        if (lines.empty())
            return false;
        auto summary = parseJsonDetailed(lines.back());
        CHECK(summary.has_value());
        return summary.has_value() && watchAlertsContainKind(*summary, "stall_detected");
    };
    CHECK(stalled("300"));
    CHECK(!stalled("5000"));
}

void testWatchUpdatePeak()
{
    std::optional<std::pair<double, double>> peak;
    watchUpdatePeak(peak, 10.0, 1.0);
    CHECK(peak && peak->first == 10.0 && peak->second == 1.0);
    watchUpdatePeak(peak, 50.0, 2.0);
    watchUpdatePeak(peak, 20.0, 3.0); // a later, lower value keeps the peak and its time
    CHECK(peak && peak->first == 50.0 && peak->second == 2.0);
    watchUpdatePeak(peak, 50.0, 4.0); // a tie keeps the first time it was seen
    CHECK(peak && peak->first == 50.0 && peak->second == 2.0);
    watchUpdatePeak(peak, 60.0, 5.0);
    CHECK(peak && peak->first == 60.0 && peak->second == 5.0);
}

void testWatchSummaryReportsPeaks()
{
#ifdef _WIN32
    std::string pid = std::to_string(GetCurrentProcessId());
#else
    std::string pid = std::to_string(getpid());
#endif
    Result r = runForge({ "watch", "--pid", pid, "--once", "--json" });
    auto summary = parseJsonDetailed(trim(r.out));
    CHECK(r.code == 0 && summary);
    if (summary) {
        const JsonValue* samples = summary->get("samples");
        CHECK(samples && samples->intOr() == 1);
        const JsonValue* peak = summary->get("peak");
        CHECK(peak && peak->isObject());
        if (peak) {
            const JsonValue* rss = peak->get("rssMb");
            CHECK(rss && rss->get("value") && rss->get("value")->doubleOr() > 0.0);
            // The OS keeps an exact peak, which can only be at least the current value.
            CHECK(rss && rss->get("source") && rss->get("source")->strOr() == "os");
            CHECK(rss && summary->get("rssMb") && rss->get("value")->doubleOr() >= summary->get("rssMb")->doubleOr());
            CHECK(rss && rss->get("atSec") && rss->get("atSec")->doubleOr(-1.0) >= 0.0);
            const JsonValue* count = peak->get("processCount");
            CHECK(count && count->get("value") && count->get("value")->doubleOr() == 1.0);
            CHECK(count && count->get("source") && count->get("source")->strOr() == "sampled");
        }
    }

    // CPU percent needs two samples, so watch a child that outlives a few of them.
#ifdef _WIN32
    Result slow = runForge({ "watch", "--json", "--interval-ms", "100", "--", "ping", "-n", "3", "127.0.0.1" });
#else
    Result slow = runForge({ "watch", "--json", "--interval-ms", "100", "--", "/bin/sh", "-c", "sleep 1" });
#endif
    auto slowLines = splitLines(trim(slow.out));
    CHECK(!slowLines.empty());
    if (!slowLines.empty()) {
        auto slowSummary = parseJsonDetailed(slowLines.back());
        CHECK(slowSummary.has_value());
        if (slowSummary) {
            CHECK(slowSummary->get("samples") && slowSummary->get("samples")->intOr() >= 2);
            const JsonValue* slowPeak = slowSummary->get("peak");
            const JsonValue* cpu = slowPeak ? slowPeak->get("cpuPct") : nullptr;
            CHECK(cpu && cpu->get("value") && cpu->get("value")->doubleOr(-1.0) >= 0.0);
        }
    }

    Result text = runForge({ "watch", "--pid", pid, "--once" });
    CHECK(text.code == 0);
    CHECK(text.out.find("peak rss=") != std::string::npos);

    // A process that is gone before the first sample still gives a summary, saying so.
    Result gone = runForge({ "watch", "--pid", "2147483000", "--once", "--json" });
    auto goneSummary = parseJsonDetailed(trim(gone.out));
    CHECK(goneSummary.has_value());
    if (goneSummary) {
        CHECK(goneSummary->get("samples") && goneSummary->get("samples")->intOr(-1) == 0);
        CHECK(!goneSummary->get("peak"));
        const JsonValue* note = goneSummary->get("note");
        CHECK(note && note->strOr().find("before the first sample") != std::string::npos);
    }
    Result goneText = runForge({ "watch", "--pid", "2147483000", "--once" });
    CHECK(goneText.out.find("before the first sample") != std::string::npos);
}

// Counter instance names: the first group is real names read on a laptop with an AMD Radeon and
// Windows 11 (PowerShell Get-Counter, 2026-12-10); the malformed names each break one part.
void testWatchGpuInstanceNames()
{
    auto engine = parseGpuInstance("pid_9876_luid_0x00000000_0x000158b9_phys_0_eng_3_engtype_3d");
    CHECK(engine.has_value());
    if (engine) {
        CHECK(engine->pid && *engine->pid == 9876);
        CHECK(engine->luidHigh == 0 && engine->luidLow == 0x158b9 && engine->phys == 0);
        CHECK(engine->engine && *engine->engine == 3 && engine->engineType == "3d");
    }
    auto process = parseGpuInstance("pid_4_luid_0x00000000_0x000178fc_phys_2");
    CHECK(process && process->pid == 4 && process->luidLow == 0x178fc && process->phys == 2 && !process->engine);
    auto adapter = parseGpuInstance("luid_0x0000000a_0xffffffff_phys_0");
    CHECK(adapter && !adapter->pid && adapter->luidHigh == 10 && adapter->luidLow == 0xffffffffu);
    auto named = parseGpuInstance("pid_1_luid_0x00000000_0x000158b9_phys_0_eng_12_engtype_VideoDecode");
    CHECK(named && named->engine == 12 && named->engineType == "VideoDecode");
    // A real engine name with an empty type, as Windows 11 lists it.
    auto untyped = parseGpuInstance("pid_10224_luid_0x00000000_0x0000FBD2_phys_0_eng_12_engtype_");
    CHECK(untyped && untyped->engine == 12 && untyped->engineType.empty() && untyped->luidLow == 0xFBD2);

    struct Bad {
        const char* name;
        const char* part;
    };
    const Bad bad[] = {
        { "pid_x_luid_0x00000000_0x000158b9_phys_0", "pid" },
        { "pid_12_luid_0xZZ_0x000158b9_phys_0", "luid high part" },
        { "luid_0x00000000_0x000158b9", "phys" },
        { "luid_0x00000000_0x000158b9_phys_0_eng_1", "engtype" },
        { "luid_0x00000000_0x000158b9_phys_0_engtype_3d", "eng" },
        { "", "luid high part" },
    };
    for (const Bad& b : bad) {
        auto parsed = parseGpuInstance(b.name);
        CHECK(!parsed.has_value());
        if (!parsed)
            CHECK(parsed.error().find(std::string("bad ") + b.part) != std::string::npos);
    }
}

// Expected values worked by hand from the rows below. Adapter A is luid 0x158b9, B is 0x178ae.
void testWatchGpuAggregation()
{
    const std::string a = "luid_0x00000000_0x000158b9_phys_", b = "luid_0x00000000_0x000178ae_phys_0";
    // Utilization: A engine 0 is 30 + 25 = 55 over two processes, engine 1 is 40, and engine 0 of
    // the second physical adapter is 5 (a different engine); the busiest is 55, not the sum 130 nor
    // the largest single row 40. B has one row of 90; a third adapter has none and is idle.
    std::vector<GpuCounterRow> engines = {
        { "pid_100_" + a + "0_eng_0_engtype_3D", 30.0 },
        { "pid_200_" + a + "0_eng_0_engtype_3D", 25.0 },
        { "pid_100_" + a + "0_eng_1_engtype_Copy", 40.0 },
        { "pid_100_" + a + "1_eng_0_engtype_3D", 5.0 },
        { "pid_300_" + b + "_eng_0_engtype_3D", 90.0 },
    };
    auto busiestA = gpuBusiestEngine(engines, 0, 0x158b9);
    CHECK(busiestA && *busiestA == 55.0);
    auto busiestB = gpuBusiestEngine(engines, 0, 0x178ae);
    CHECK(busiestB && *busiestB == 90.0);
    auto idle = gpuBusiestEngine(engines, 0, 0x178fc);
    CHECK(idle && *idle == 0.0);
    auto badEngines = gpuBusiestEngine(std::vector<GpuCounterRow>{ { "garbage", 1.0 } }, 0, 0x158b9);
    CHECK(!badEngines && badEngines.error().find("garbage") != std::string::npos);

    // Adapter memory: A is 1000 + 500 over its two physical adapters; B has no row: unmeasured.
    std::vector<GpuCounterRow> adapters = { { a + "0", 1000.0 }, { a + "1", 500.0 }, { "luid_0x00000000_0x000178fc_phys_0", 7.0 } };
    auto bytesA = gpuAdapterBytes(adapters, 0, 0x158b9);
    CHECK(bytesA && *bytesA && **bytesA == 1500.0);
    auto bytesB = gpuAdapterBytes(adapters, 0, 0x178ae);
    CHECK(bytesB && !*bytesB);

    // Process memory over every adapter: pid 100 holds 4000 on A and 1000 on B, 200 holds 200 on A,
    // 300 holds 77. The tree {100, 200} is 5200; losing a member or an adapter changes it.
    std::vector<GpuCounterRow> processes = {
        { "pid_100_" + a + "0", 4000.0 },
        { "pid_100_" + b, 1000.0 },
        { "pid_200_" + a + "0", 200.0 },
        { "pid_300_" + a + "0", 77.0 },
    };
    const std::uint64_t tree[] = { 100, 200 }, root[] = { 100 }, none[] = { 999 };
    auto treeBytes = gpuProcessBytes(processes, tree);
    CHECK(treeBytes && *treeBytes == 5200.0);
    auto rootBytes = gpuProcessBytes(processes, root);
    CHECK(rootBytes && *rootBytes == 5000.0);
    auto noneBytes = gpuProcessBytes(processes, none);
    CHECK(noneBytes && *noneBytes == 0.0);
    CHECK(!gpuProcessBytes(std::vector<GpuCounterRow>{ { "luid_0x00000000_0x000158b9_phys_0", 1.0 } }, root));
}

// DXGI rows as a Radeon laptop lists them (AMD 0x1002, then Microsoft's software renderer 0x1414),
// plus an Intel and an NVIDIA hardware adapter and one whose description failed.
void testWatchGpuCounterAdaptersExcludeNvidiaAndSoftware()
{
    DxgiAdapters dxgi;
    auto row = [&](std::uint32_t index, bool described, bool software, std::uint32_t vendor) {
        dxgi.rows.push_back(DxgiAdapter{ index, described, "adapter", software, vendor, 0, 0, 0, std::nullopt,
                                         std::nullopt, std::nullopt, std::nullopt, "" });
    };
    row(0, true, false, 0x1002);
    row(1, true, false, 0x10DE);
    row(2, true, true, 0x1414);
    row(3, true, false, 0x8086);
    row(4, false, false, 0);
    auto adapters = gpuCounterAdapters(dxgi);
    CHECK(adapters.size() == 2 && adapters[0]->index == 0 && adapters[1]->index == 3);
    // The software flag alone misses the Basic Render Driver: a GitHub windows-2025 runner's DXGI
    // listed it with flags 0 and 2, and forge watch took the first for a GPU. An Iris Plus
    // (8086:8A5A) is hardware, and the rule needs both IDs: device 0x008C under another vendor, or
    // another Microsoft device, is not the Basic Render Driver.
    CHECK(dxgiAdapterIsSoftware(0, 0x1414, 0x008C) && dxgiAdapterIsSoftware(2, 0x1414, 0x008C));
    CHECK(!dxgiAdapterIsSoftware(0, 0x8086, 0x8A5A) && dxgiAdapterIsSoftware(2, 0x8086, 0x8A5A));
    CHECK(!dxgiAdapterIsSoftware(0, 0x1002, 0x008C) && !dxgiAdapterIsSoftware(0, 0x1414, 0x0001));
}

// nvidia-smi's CSV by hand: a name may contain a comma, and a line that does not parse is skipped.
void testWatchNvidiaSmiParse()
{
    auto gpus = parseNvidiaSmi("0, 37, 1024, 8192, 61, NVIDIA GeForce RTX 3080\n"
                               "x, 1, 2, 3, 4, bad index\n"
                               "1, 0, 5, 24576, 40, NVIDIA RTX A5000, 24GB\n");
    CHECK(gpus.size() == 2);
    if (gpus.size() == 2) {
        CHECK(gpus[0].index == 0 && gpus[0].utilizationPct == 37.0 && gpus[0].memoryUsedMb == 1024.0);
        CHECK(gpus[0].memoryTotalMb == 8192.0 && gpus[0].temperatureC == 61.0 && gpus[0].name == "NVIDIA GeForce RTX 3080");
        CHECK(gpus[1].index == 1 && gpus[1].name == "NVIDIA RTX A5000, 24GB");
    }
}

#ifdef _WIN32
// Real hardware: a child allocates 256 MiB on the default GPU and holds it; forge watch launches it
// with --gpu. Where DXGI lists no hardware adapter (CI's runners have only the Basic Render Driver)
// the named reason is checked instead.
void testWatchGpuEndToEnd()
{
    DxgiAdapters dxgi = readDxgi();
    bool hardware = std::any_of(dxgi.rows.begin(), dxgi.rows.end(),
                                [](const DxgiAdapter& a) { return a.described && !a.software; });
    if (!hardware) {
        Result r = runForge({ "watch", "--pid", std::to_string(GetCurrentProcessId()), "--gpu", "--once", "--json" });
        auto sample = parseJsonDetailed(splitLines(trim(r.out)).front());
        CHECK(sample && sample->get("gpuAvailable") && !sample->get("gpuAvailable")->boolOr(true));
        const JsonValue* reason = sample ? sample->get("gpuReason") : nullptr;
        CHECK(reason && reason->strOr() == "nvidia-smi not found; no hardware WDDM adapter");
        return;
    }
    Result r = runForge({ "watch", "--gpu", "--json", "--interval-ms", "200", "--", testExecutablePath(), "--child",
                          "gpu-alloc", "3000" });
    CHECK(r.code == 0);
    auto lines = splitLines(trim(r.out));
    bool firstSample = true, laterUtilization = false;
    double peakDedicated = 0.0, peakShared = 0.0;
    for (std::string_view line : lines) {
        auto parsed = parseJsonDetailed(line);
        if (!parsed || !parsed->get("type") || parsed->get("type")->strOr() != "sample")
            continue;
        const JsonValue* gpus = parsed->get("gpus");
        CHECK(gpus && gpus->isArray());
        if (gpus)
            for (const JsonValue& gpu : gpus->arrVal) {
                if (gpu.get("source")->strOr() != "pdh")
                    continue;
                CHECK(gpu.get("name") && !gpu.get("name")->strOr().empty());
                CHECK(gpu.get("memoryTotalMb") && gpu.get("memoryTotalMb")->doubleOr() > 0.0);
                // A rate needs two collections: absent on the first sample, never 0.
                if (firstSample)
                    CHECK(!gpu.get("utilizationPct"));
                else if (gpu.get("utilizationPct"))
                    laterUtilization = true;
            }
        firstSample = false;
        if (parsed->get("gpuDedicatedMb"))
            peakDedicated = std::max(peakDedicated, parsed->get("gpuDedicatedMb")->doubleOr());
        if (parsed->get("gpuSharedMb"))
            peakShared = std::max(peakShared, parsed->get("gpuSharedMb")->doubleOr());
    }
    CHECK(laterUtilization);
    CHECK(peakDedicated + peakShared >= 256.0);
    auto summary = parseJsonDetailed(lines.back());
    CHECK(summary && summary->get("gpuUtilizationMeanPct") && summary->get("gpuUtilizationMeanPct")->doubleOr(-1.0) >= 0.0);
    CHECK(summary && summary->get("gpuCappedSamples") && summary->get("gpuCappedSamples")->intOr(-1) >= 0);
    CHECK(summary && summary->get("peak"));
    if (summary && summary->get("peak")) {
        const JsonValue* dedicated = summary->get("peak")->get("gpuDedicatedMb");
        const JsonValue* shared = summary->get("peak")->get("gpuSharedMb");
        CHECK(dedicated && shared && dedicated->get("value")->doubleOr() + shared->get("value")->doubleOr() >= 256.0);
    }
}
#endif

// The counters can report an engine above 100%: a short interval can receive a long work packet's
// whole running time. Seen on a Radeon 8060S: one "compute 0" instance at 115.1% in PDH alone,
// samples of 184.6 at --interval-ms 50. An engine cannot run more than all of the time, so each
// engine's sum is capped at 100, as Task Manager's is.
void testWatchGpuEngineCapsAtOneHundred()
{
    const std::string a = "luid_0x00000000_0x000158b9_phys_0";
    // One instance of 115.1; two processes of 60 and 70 on one engine (sum 130); a second engine of
    // 40. The adapter's busiest engine is 100 either way, not 115.1 or 130.
    auto single = gpuBusiestEngine(std::vector<GpuCounterRow>{ { "pid_1_" + a + "_eng_0_engtype_Compute", 115.1 } }, 0, 0x158b9);
    CHECK(single && *single == 100.0);
    auto summed = gpuBusiestEngine(std::vector<GpuCounterRow>{ { "pid_1_" + a + "_eng_0_engtype_3D", 60.0 },
                                                               { "pid_2_" + a + "_eng_0_engtype_3D", 70.0 },
                                                               { "pid_1_" + a + "_eng_1_engtype_Copy", 40.0 } },
                                   0, 0x158b9);
    CHECK(summed && *summed == 100.0);
    // Below the cap nothing changes.
    auto below = gpuBusiestEngine(std::vector<GpuCounterRow>{ { "pid_1_" + a + "_eng_0_engtype_3D", 99.5 } }, 0, 0x158b9);
    CHECK(below && *below == 99.5);
}

// A program named with a directory part and forward slashes, relative to the working directory, is
// that file: CreateProcessW searched for it as for a bare name and failed to start it. The child
// reads no stdin: watch runs here in-process, so the child inherits the suite's stdin.
void testWatchChildRelativeProgramPath()
{
    std::error_code ec;
    std::string relative = std::filesystem::relative(pathFromUtf8(testExecutablePath()), std::filesystem::current_path(ec)).generic_string();
    CHECK(!ec && relative.find('/') != std::string::npos && !isAbsolutePath(relative));
    Result r = runForge({ "watch", "--json", "--interval-ms", "50", "--", relative, "--child", "exit", "0" });
    CHECK(r.code == 0);
    auto lines = splitLines(trim(r.out));
    CHECK(!lines.empty());
    if (!lines.empty()) {
        auto summary = parseJsonDetailed(lines.back());
        CHECK(summary && summary->get("exitCode") && summary->get("exitCode")->intOr(-1) == 0);
    }
}

// Every sample says when it was taken: seconds since the watch started, the name the summary's
// peaks use.
void testWatchSamplesCarryTime()
{
#ifdef _WIN32
    Result r = runForge({ "watch", "--json", "--interval-ms", "100", "--", "ping", "-n", "3", "127.0.0.1" });
#else
    Result r = runForge({ "watch", "--json", "--interval-ms", "100", "--", "/bin/sh", "-c", "sleep 1" });
#endif
    double previous = -1.0;
    int samples = 0;
    for (std::string_view line : splitLines(trim(r.out))) {
        auto parsed = parseJsonDetailed(line);
        if (!parsed || !parsed->get("type") || parsed->get("type")->strOr() != "sample")
            continue;
        ++samples;
        const JsonValue* at = parsed->get("atSec");
        CHECK(at && at->doubleOr(-1.0) >= previous && at->doubleOr(-1.0) >= 0.0);
        previous = at ? at->doubleOr(-1.0) : previous;
    }
    CHECK(samples >= 2 && previous > 0.0);
}

// Killed from outside (here by a timeout), a watch writing --json to a file or pipe leaves every
// record that was written whole: each record is flushed, as the CRT would otherwise hold up to its
// buffer (8192 bytes were seen) and cut the last line.
void testWatchJsonSurvivesKill()
{
    const std::string dir = makeTempDir();
    const std::string log = dir + "watch killed.jsonl";
    ProcessControl control;
    control.timeoutMs = 1500;
    control.outputPath = log;
    auto result = runProcess(testExecutablePath(), std::vector<std::string>{ "--child", "watch-self" }, "", {}, {}, control);
    CHECK(result && result->timedOut);
    auto text = readFile(log);
    CHECK(text && !text->empty() && text->back() == '\n');
    int lines = 0;
    if (text)
        for (std::string_view line : splitLines(*text)) {
            ++lines;
            CHECK(parseJsonDetailed(line).has_value());
        }
    CHECK(lines >= 2);
    removeAll(dir);
}

// A run's mean utilization is exact by construction: the counters move an engine's running time
// between intervals but conserve the total. One engine reads 115 then 85 over two one-second
// intervals (worked by hand: 1.15 s + 0.85 s busy in 2 s = 100%, where capping each reading would
// give (100 + 85) / 2 = 92.5); another reads 30 twice (30%); a third is two processes of 60 and 70
// (130, capped).
void testWatchGpuMeanUtilizationIsExact()
{
    const std::string a = "luid_0x00000000_0x000158b9_phys_0";
    auto interval = [&](double first, double second, double third, double fourth) {
        return std::vector<GpuCounterRow>{ { "pid_1_" + a + "_eng_0_engtype_3D", first },
                                           { "pid_1_" + a + "_eng_1_engtype_Copy", second },
                                           { "pid_1_" + a + "_eng_2_engtype_3D", third },
                                           { "pid_2_" + a + "_eng_2_engtype_3D", fourth } };
    };
    GpuBusy busy;
    CHECK(!gpuMeanBusyPct(busy)); // nothing measured yet
    auto add = [&](const std::vector<GpuCounterRow>& rows) {
        auto sums = gpuEngineSums(rows, 0, 0x158b9);
        CHECK(sums.has_value());
        busy.seconds += 1.0;
        return sums ? gpuAddInterval(busy, 0, 0x158b9, *sums, 1.0) : false;
    };
    CHECK(add(interval(115.0, 30.0, 60.0, 70.0)));  // 115 and 130 read above 100
    CHECK(!add(interval(85.0, 30.0, 0.0, 0.0)));    // nothing above 100
    auto mean = gpuMeanBusyPct(busy);
    CHECK(mean && std::abs(*mean - 100.0) < 1e-9);
    // The engine of the two processes was busy 1.30 s of 2 s: not the busiest, so not the mean.
    CHECK(busy.engineSeconds.size() == 3);
}

// The next deadline is the next multiple of the period after the elapsed time: worked by hand.
void testWatchNextDeadline()
{
    CHECK(watchNextDeadlineMs(0, 100) == 100);
    CHECK(watchNextDeadlineMs(30, 100) == 100);
    CHECK(watchNextDeadlineMs(100, 100) == 200); // on the deadline: the next one, never back to back
    CHECK(watchNextDeadlineMs(230, 100) == 300); // a late sample skips the deadline it missed
    CHECK(watchNextDeadlineMs(1234, 50) == 1250);
}

// --interval-ms is a period: each sample is due at the first multiple of the interval after the
// sample before it, however long that sample took. As a pause after each sample, the spacing was 60
// to 70 ms for 50 ms on a Windows laptop: every sample came later than the last by its own run
// time. A sample's lateness is its time less the multiple it was due at. Drift adds to the lateness
// of every later sample (modulo the period), so the median lateness passes half a period once the
// drift over the run passes about one period. A stall makes one sample late and the deadlines it
// skips do not count, so the median tolerates a stall where a bound on the last sample would not.
void testWatchSamplesArePeriodic()
{
#ifdef _WIN32
    Result r = runForge({ "watch", "--json", "--interval-ms", "100", "--", "ping", "-n", "3", "127.0.0.1" });
#else
    Result r = runForge({ "watch", "--json", "--interval-ms", "100", "--", "/bin/sh", "-c", "sleep 2" });
#endif
    const long long periodMs = 100;
    std::vector<long long> atMs; // in whole milliseconds, so the multiples below are exact
    for (std::string_view line : splitLines(trim(r.out))) {
        auto parsed = parseJsonDetailed(line);
        if (!parsed || !parsed->get("type") || parsed->get("type")->strOr() != "sample")
            continue;
        CHECK(parsed->get("atSec") != nullptr);
        atMs.push_back(parsed->get("atSec") ? std::llround(parsed->get("atSec")->doubleOr(0.0) * 1000.0) : 0);
    }
    CHECK(atMs.size() >= 10);
    if (atMs.size() < 10)
        return;
    // Never faster than the period: a stall or a skipped deadline only makes samples later. (atSec
    // is printed to 10 ms.)
    CHECK(atMs.back() >= static_cast<long long>(atMs.size() - 1) * periodMs - 10);
    std::vector<long long> latenessMs;
    for (std::size_t k = 1; k < atMs.size(); ++k)
        latenessMs.push_back(atMs[k] - (atMs[k - 1] / periodMs + 1) * periodMs);
    const auto middle = latenessMs.begin() + static_cast<std::ptrdiff_t>(latenessMs.size() / 2);
    std::ranges::nth_element(latenessMs, middle);
    CHECK(*middle < periodMs / 2);
}
} // namespace

void runWatchTestSuite()
{
    testWatchHelpAndInvalidArgs();
    testWatchLogParsingAndEta();
    testWatchNanInfAndStrict();
    testWatchSpikeDetection();
    testWatchFatalPatterns();
    testWatchLogRotationAndPartialLines();
    testWatchMemoryLeakRegressionSlope();
    testWatchReportsCurrentProcessAlive();
    testWatchChildCommandWrapping();
    testWatchStallTimeoutIsMilliseconds();
    testWatchUpdatePeak();
    testWatchSummaryReportsPeaks();
    testWatchGpuMeanUtilizationIsExact();
    testWatchNextDeadline();
    testWatchSamplesArePeriodic();
    testWatchGpuEngineCapsAtOneHundred();
    testWatchChildRelativeProgramPath();
    testWatchSamplesCarryTime();
    testWatchJsonSurvivesKill();
    testWatchGpuInstanceNames();
    testWatchGpuAggregation();
    testWatchGpuCounterAdaptersExcludeNvidiaAndSoftware();
    testWatchNvidiaSmiParse();
#ifdef _WIN32
    testWatchGpuEndToEnd();
#endif
}

int runWatchTests()
{
    int before = checks, failedBefore = failures;
    runWatchTestSuite();
    std::fprintf(stderr, "watch: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
