// Tests of bench.cpp, run by tests.cpp.
#include "tests.h"

void benchAlternatesPairsAndGatesOnTheInterval()
{
    const std::string dir = makeTempDir();
    const std::string log = dir + "bench order.txt";
    const std::string worker = testExecutablePath();
    // Wall time includes process startup, which on a loaded machine is hundreds of ms and varies by
    // a few hundred ms between launches (measured: 340 to 1870 ms with a busy loop on every logical
    // CPU, against about 55 to 130 ms idle). A fixed 180 ms delay then falls under the 10% gate in
    // some pairs and the interval's lower bound drops below it (6 of 12 full runs failed). The
    // delay is the larger of 180 ms and four times the slowest of five startups measured now, which
    // exceeds the worst pair-to-pair startup spread plus 10% of a startup.
    double slowestStartupMs = 0;
    for (int i = 0; i < 5; ++i) {
        const std::string echo[] = { "--child", "echo", "0" };
        const auto start = std::chrono::steady_clock::now();
        CHECK(runProcessQuiet(worker, echo) == 0);
        slowestStartupMs = std::max(slowestStartupMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    const std::string slow = std::to_string(std::max(180, static_cast<int>(4 * slowestStartupMs)));
    auto compare = [&](std::string_view a, std::string_view b) {
        return runForge({ "bench", "--runs", "4", "--warmup", "1", "--max-regression", "10",
                          "--", worker, "--child", "bench", log, "A", a,
                          "--vs", worker, "--child", "bench", log, "B", b });
    };
    auto checkReport = [&](const Result& result, bool regression, bool medianOverThreshold) {
        CHECK(result.code == (regression ? 3 : 0));
        CHECK(result.err.find("child stderr") == std::string::npos);
        auto report = parseJson(result.out);
        CHECK(report);
        if (!report)
            return;
        const auto* comparison = report->get("comparison");
        const auto* ci = comparison ? comparison->get("ci95_pct") : nullptr;
        const auto* gate = comparison ? comparison->get("regression") : nullptr;
        CHECK(gate && gate->isBool() && gate->boolVal == regression);
        CHECK(ci && ci->isArray() && ci->arrVal.size() == 2);
        if (ci && ci->arrVal.size() == 2) {
            double low = ci->arrVal.front().doubleOr();
            double high = ci->arrVal.back().doubleOr();
            const auto* estimate = comparison->get("median_change_pct");
            CHECK(estimate && low <= estimate->doubleOr() && estimate->doubleOr() <= high);
            CHECK(estimate && (estimate->doubleOr() > 10) == medianOverThreshold);
            CHECK((low > 10) == regression);
        }
        for (auto side : { "a", "b" }) {
            const auto* summary = report->get(side);
            const auto* samples = summary ? summary->get("samples_ms") : nullptr;
            CHECK(samples && samples->isArray() && samples->arrVal.size() == 4);
            if (!samples || samples->arrVal.size() != 4)
                continue;
            std::vector<double> sorted;
            for (const auto& sample : samples->arrVal)
                sorted.push_back(sample.doubleOr());
            std::sort(sorted.begin(), sorted.end());
            const auto* min = summary->get("min_ms");
            const auto* median = summary->get("median_ms");
            const auto* p95 = summary->get("p95_ms");
            CHECK(min && min->doubleOr() == sorted.front() && sorted.front() > 0);
            CHECK(median && median->doubleOr() == (sorted[1] + sorted[2]) / 2);
            CHECK(p95 && p95->doubleOr() == sorted.back());
        }
    };
    checkReport(compare("0", slow), true, true);
    CHECK(readFile(log) == "ABABBAABBA");
    checkReport(compare(slow, "0"), false, false);
    CHECK(readFile(log) == "ABABBAABBAABABBAABBA");
    const std::string mixed = dir + "bench mixed.txt";
    auto overlap = runForge({ "bench", "--runs", "4", "--warmup", "0", "--max-regression", "10",
                              "--", worker, "--child", "bench", mixed, "A", "0", slow,
                              "--vs", worker, "--child", "bench", mixed, "B", slow, "0" });
    checkReport(overlap, false, true);
    removeAll(dir);
}

void benchRejectsInvalidInputsAndStopsOnChildFailure()
{
    const std::string worker = testExecutablePath();
    const std::string dir = makeTempDir();
    const std::string missing = dir + "missing benchmark binary";
    for (auto args : std::vector<std::vector<std::string_view>>{
             { "bench", "--runs", "1", "--", worker, "--vs", worker },
             { "bench", "--max-regression", "nan", "--", worker, "--vs", worker },
             { "bench", "--", worker, "--vs" },
             { "bench", "--", worker, "--vs", worker, "--vs", worker } }) {
        auto bad = runForge(args);
        CHECK(bad.code == 2 && bad.out.empty() && bad.err.starts_with("forge bench:"));
    }
    auto failed = runForge({ "bench", "--warmup", "0", "--", worker, "--child", "echo", "7",
                             "--vs", missing });
    CHECK(failed.code == 1 && failed.out.empty() && failed.err.find("A exited with code 7") != std::string::npos);
    CHECK(failed.err.find("cannot start") == std::string::npos);
    auto noProgram = runForge({ "bench", "--warmup", "0", "--", missing, "--vs", worker });
    CHECK(noProgram.code == 1 && noProgram.out.empty() && noProgram.err.find("cannot start") != std::string::npos);

    auto checkPartial = [](const Result& result, std::size_t a, std::size_t b) {
        CHECK(result.code == 1 && result.err.find("cannot start") != std::string::npos);
        auto report = parseJson(result.out);
        CHECK(report);
        if (!report)
            return;
        const auto* pairs = report->get("pairs");
        CHECK(pairs && pairs->intOr(-1) == static_cast<std::int64_t>(std::min(a, b)));
        const auto* comparison = report->get("comparison");
        CHECK(comparison && comparison->isNull());
        for (auto [side, count] : { std::pair{ "a", a }, std::pair{ "b", b } }) {
            const auto* summary = report->get(side);
            const auto* samples = summary ? summary->get("samples_ms") : nullptr;
            CHECK(samples && samples->isArray() && samples->arrVal.size() == count);
            const auto* min = summary ? summary->get("min_ms") : nullptr;
            CHECK(min && (count == 0 ? min->isNull() : min->doubleOr() > 0));
        }
    };
    checkPartial(runForge({ "bench", "--warmup", "0", "--", worker, "--child", "echo", "0",
                            "--vs", missing }),
                 1, 0);

    const std::string copy = dir + "benchmark copy.exe";
    std::filesystem::copy_file(pathFromUtf8(worker), pathFromUtf8(copy));
    Result late;
    struct FailureFixture {
        std::string& err;
        const std::string& copy;
    } fixture{ late.err, copy };
    Sink removeBeforeSecondPair{ &fixture, [](void* ctx, std::string_view text) {
                                    auto& f = *static_cast<FailureFixture*>(ctx);
                                    f.err += text;
                                    if (text == "forge bench: pair 2/2 (B A)\n")
                                        CHECK(std::filesystem::remove(pathFromUtf8(f.copy)));
                                } };
    const std::string_view args[] = { "--runs", "2", "--warmup", "0", "--max-regression", "0",
                                      "--", worker, "--child", "echo", "0", "--vs", copy, "--child", "echo", "0" };
    late.code = benchCommand(args, Sink{ &late.out, writeString }, removeBeforeSecondPair);
    checkPartial(late, 1, 1);
    removeAll(dir);
}

int runBenchTests()
{
    int before = failures;
    benchAlternatesPairsAndGatesOnTheInterval();
    benchRejectsInvalidInputsAndStopsOnChildFailure();
    return failures == before ? 0 : 1;
}
