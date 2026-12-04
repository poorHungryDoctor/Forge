// Self-contained test suite for `forge watch`, included by tests.cpp after `runForge` and `CHECK`.

double watchLinearSlopeMbPerMin(std::span<const std::pair<double, double>> samples);
std::vector<std::string> watchReadLogChunk(std::string_view logPath, std::uint64_t& readOffset, std::string& partialLine,
                                           bool flushPartial, std::uint64_t& bytesAdded);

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

    Result badInterval = runForge({ "watch", "--interval", "10", "--log", "dummy.log" });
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
    Result ok = runForge({ "watch", "--json", "--interval", "50", "--", "cmd.exe", "/c", "echo", "step=5", "loss=0.25" });
#else
    Result ok = runForge({ "watch", "--json", "--interval", "50", "--", "/bin/sh", "-c", "echo step=5 loss=0.25" });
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
    Result fail = runForge({ "watch", "--json", "--interval", "50", "--", "cmd.exe", "/c", "exit", "7" });
#else
    Result fail = runForge({ "watch", "--json", "--interval", "50", "--", "/bin/sh", "-c", "exit 7" });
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
}
