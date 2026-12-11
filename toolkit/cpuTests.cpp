// Tests of cpu.cpp, run by tests.cpp.
#include "tests.h"

int runCpuTests()
{
    int beforeChecks = checks, beforeFailures = failures;

    // 1. Help text preserves existing WPR flags and documents --sample-child.
    {
        Result help = runForge({ "cpu", "--help" });
        CHECK(help.code == 0);
        CHECK(help.err.empty());
        CHECK(help.out.find("--sample-child") != std::string::npos);
        CHECK(help.out.find("--capture") != std::string::npos);
        CHECK(help.out.find("--cancel-stdin") != std::string::npos);
        CHECK(help.out.find("--elevate-recorder") != std::string::npos);
    }

    // 2. Self-test passes cleanly.
    {
        Result selfTest = runForge({ "cpu", "--self-test" });
        CHECK(selfTest.code == 0);
    }

    // 3. Invalid CLI forms fail with clear errors.
    {
        Result badFlag = runForge({ "cpu", "--sample-child", "--bogus", "--", "x" });
        CHECK(badFlag.code == 1);
        CHECK(badFlag.err.starts_with("forge cpu: "));
        Result missingExe = runForge({ "cpu", "--sample-child", "--", "definitely-no-such-forge-binary-xyz" });
        CHECK(missingExe.code == 1);
        CHECK(missingExe.err.starts_with("forge cpu: "));
    }

    const std::string selfExe = testExecutablePath();
    const std::string dir = makeTempDir();
    const std::string outFile = dir + "profile.json";
    const std::string childLog = dir + "child.log";

    // 4. End-to-end unelevated child sampling (JSON + --out + --child-log).
    {
        Result sampled = runForge({ "cpu", "--sample-child", "--interval-ms", "2", "--duration-ms", "5000",
                                    "--out", outFile, "--child-log", childLog,
                                    "--", selfExe, "--child", "cpu-busy", "180" });
        CHECK(sampled.code == 0);
        auto saved = readFile(outFile);
        CHECK(saved.has_value() && *saved == sampled.out);
        auto logged = readFile(childLog);
        CHECK(logged.has_value() && (logged->find("done") != std::string::npos || logged->find("zero") != std::string::npos));
        auto j = parseJson(sampled.out);
        CHECK(j.has_value());
        if (j) {
            CHECK(j->get("schemaVersion")->intOr() == 3);
            CHECK(j->get("mode")->strOr() == "cpu");
            CHECK(j->get("targetComplete")->boolOr() == true);
            CHECK(j->get("targetRunningAtTraceStop")->boolOr() == false);
            CHECK(j->get("targetExitCode")->intOr() == 0);
            CHECK(j->get("stopReason")->strOr() == "exited");
            CHECK(j->get("captureComplete")->boolOr() == true);
            CHECK(j->get("analysisComplete")->boolOr() == true);
            CHECK(j->get("threadBreakdownComplete")->boolOr() == true);
            CHECK(j->get("callPathAnalysisComplete")->boolOr() == true);
            CHECK(j->get("eventsLost")->intOr() == 0);
            CHECK(j->get("buffersLost")->intOr() == 0);
            const auto stackHits = j->get("stackHits")->intOr();
            CHECK(stackHits > 0);
            const auto* funcs = j->get("functions");
            CHECK(funcs != nullptr && !funcs->arrVal.empty());
            bool sawHotspot = false;
            bool sawCaller = false;
            bool sawSource = false;
            if (funcs) {
                std::int64_t selfSum = 0;
                for (const auto& fn : funcs->arrVal) {
                    const std::string_view name = fn.get("name")->strOr();
                    const std::int64_t selfH = fn.get("selfHits")->intOr();
                    const std::int64_t inclH = fn.get("inclusiveHits")->intOr();
                    selfSum += selfH;
                    CHECK(selfH <= inclH && inclH <= stackHits);
                    if (name.find("forgeCpuTestHotspot") != std::string::npos) {
                        sawHotspot = true;
                        if (const auto* sp = fn.get("sourcePath"); sp && !sp->strOr().empty() &&
                                                                   fn.get("sourceLine")->intOr() > 0)
                            sawSource = true;
                        if (const auto* callers = fn.get("callers")) {
                            for (const auto& c : callers->arrVal) {
                                if (c.get("name")->strOr().find("forgeCpuTestCaller") != std::string::npos &&
                                    c.get("multiInclusiveHits")->intOr() > 0)
                                    sawCaller = true;
                            }
                        }
                    }
                }
                CHECK(selfSum == stackHits);
            }
            CHECK(sawHotspot);
#ifdef _WIN32
            CHECK(sawCaller);
            CHECK(sawSource);
#else
            (void)sawCaller;
            (void)sawSource;
#endif
        }
    }

    // 5. --text hotspot table output.
    {
        Result textRun = runForge({ "cpu", "--sample-child", "--interval-ms", "2", "--duration-ms", "5000",
                                    "--text", "--top", "10", "--", selfExe, "--child", "cpu-busy", "160" });
        CHECK(textRun.code == 0);
        CHECK(textRun.out.find("Top functions (by self hits):") != std::string::npos);
        CHECK(textRun.out.find("Top functions (by inclusive hits):") != std::string::npos);
        CHECK(textRun.out.find("Threads (") != std::string::npos);
        CHECK(textRun.out.find("forgeCpuTestHotspot") != std::string::npos);
    }

    // 6. --duration-ms stops sampling promptly and terminates the owned child cleanly.
    {
        const auto t0 = std::chrono::steady_clock::now();
        Result bounded = runForge({ "cpu", "--sample-child", "--interval-ms", "2", "--duration-ms", "120",
                                    "--", selfExe, "--child", "cpu-busy", "5000" });
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
        CHECK(bounded.code == 0);
        CHECK(elapsedMs < 3500);
        auto j = parseJson(bounded.out);
        CHECK(j.has_value());
        if (j) {
            CHECK(j->get("stopReason")->strOr() == "duration");
            CHECK(j->get("targetRunningAtTraceStop")->boolOr() == true);
            CHECK(j->get("targetComplete")->boolOr() == false);
            CHECK(j->get("stackHits")->intOr() > 0);
        }
    }

#ifdef _WIN32
    // 7. A 60-frame stack sampled at the default interval: whole stacks, the sampling rate kept, and
    // each sampled thread held only to read its registers and copy its stack. The child times its
    // own stalls; their median is the hold per sample. Measured with this child: the old sampler,
    // walking live memory while holding the thread, held it 6.3 ms per sample; walking cached memory
    // while holding it, 0.64 ms; copying the stack and walking after resume, 0.04 ms. Three profiles:
    // a sampler that walks before it has read the module list fails the walk check in 26 of 30, so
    // it passes three with probability about 0.2%; one that reads the list again only 50 ms after a
    // first read made while the child loads failed it in 53 of 200 on a busy machine, so passes three
    // with probability about 40%. Test 9 checks the late-load case deterministically.
    for (int round = 0; round < 3; ++round) {
        Result sampled = runForge({ "cpu", "--sample-child", "--max-depth", "256", "--child-log", childLog,
                                    "--", selfExe, "--child", "cpu-deep", "500000", "60" });
        CHECK(sampled.code == 0);
        std::size_t stalls = 0;
        double ms = 0, medianStallUs = 0;
        if (auto logged = readFile(childLog)) {
            char* end = nullptr;
            ms = std::strtod(logged->c_str(), &end);
            stalls = std::strtoull(end, &end, 10);
            medianStallUs = std::strtod(end, &end);
        }
        std::fprintf(stderr, "cpu: 60-frame child %.1f ms sampled, %zu stalls, median %.1f us\n", ms, stalls, medianStallUs);
        CHECK(stalls >= 20 && medianStallUs < 300);
        auto profile = parseJson(sampled.out);
        CHECK(profile.has_value());
        // Asked for one sample per 2 ms, the old sampler managed one per 12 ms on 60-frame stacks.
        if (profile) CHECK(profile->get("samplePeriodUs")->doubleOr(1e9) < 8000);
        // Every walk through the work loop reaches its only caller, and every walk through that
        // reaches the thread's root frame, 60 frames out. Inclusive hits count a sample once
        // however often the function recurs in it.
        std::int64_t work = -1, recurse = -1, root = -1;
        if (profile && profile->get("functions"))
            for (const auto& fn : profile->get("functions")->arrVal) {
                const std::string_view name = fn.get("name")->strOr();
                const std::int64_t inclusive = fn.get("inclusiveHits")->intOr();
                if (name.ends_with("!forgeCpuTestWork")) work = inclusive;
                if (name.ends_with("!forgeCpuTestRecurse")) recurse = inclusive;
                if (name.ends_with("!RtlUserThreadStart")) root = inclusive;
            }
        CHECK(work > 0 && recurse >= work && root >= recurse);
    }

    // 8. A walk ends at the bottom frame of the process start: samples of a child spinning in a TLS
    // callback before main, under `LdrInitializeThunk`, show no caller below it, and no frame in no
    // module except as a whole walk. Ten profiles: without framesOfWalk, a profile failed this in 10
    // of 30, so ten pass with probability about 0.67^10, 2%; with it, 0 of 60 failed.
    for (int round = 0; round < 10; ++round) {
        Result sampled = runForge({ "cpu", "--sample-child", "--", selfExe, "--child", "loader-spin" });
        CHECK(sampled.code == 0);
        auto profile = parseJson(sampled.out);
        CHECK(profile.has_value());
        std::int64_t loaderHits = 0;
        std::string stray;
        if (profile && profile->get("functions"))
            for (const auto& fn : profile->get("functions")->arrVal) {
                const std::string_view name = fn.get("name")->strOr();
                // Code in no module may be sampled, but only as a whole walk: a leaf with nothing
                // walked above it.
                if (name.starts_with("unknown!") &&
                    (!fn.get("callers")->arrVal.empty() || !fn.get("callees")->arrVal.empty()))
                    stray += " " + std::string(name);
                if (name != "ntdll.dll!LdrInitializeThunk") continue;
                loaderHits = fn.get("inclusiveHits")->intOr();
                for (const auto& caller : fn.get("callers")->arrVal)
                    stray += " caller " + std::string(caller.get("name")->strOr());
            }
        if (!stray.empty())
            std::fprintf(stderr, "cpu: process start %lld hits, stray frames:%s\n", static_cast<long long>(loaderHits),
                         stray.c_str());
        CHECK(loaderHits > 0 && stray.empty());
    }

    // 9. A walk through a module loaded after the sampler's last read of the module list is whole.
    // The child loads msvcrt.dll (delay-loaded, so absent at start) and runs its work under a `qsort`
    // callback: every sample of the work has msvcrt's frames in its stack, in a module the sampler
    // knows of only by reading the list again. One profile suffices: the first walk through msvcrt
    // is truncated unless the sampler reads the list again at once. The child exits 3 if msvcrt was
    // loaded already, which fails the test, since no module would then be loaded late.
    // Measured with an i5-1035G4: 30 profiles of the fixed sampler, 0 failed, inclusive hits of the
    // comparator and its caller 158 to 204 (median 168.5) and equal in every one; with the refresh
    // before the fix (dbghelp's own read of the list, a read only 50 ms after the last, the
    // truncated walk kept), 10 of 10 failed, the caller at 146 to 167 against 162 to 184.
    {
        Result sampled = runForge({ "cpu", "--sample-child", "--max-depth", "256", "--", selfExe, "--child",
                                    "cpu-late-dll" });
        CHECK(sampled.code == 0);
        auto profile = parseJson(sampled.out);
        CHECK(profile.has_value());
        if (profile) CHECK(profile->get("targetExitCode")->intOr(-1) == 0);
        std::int64_t work = -1, compare = -1, caller = -1, root = -1;
        if (profile && profile->get("functions"))
            for (const auto& fn : profile->get("functions")->arrVal) {
                const std::string_view name = fn.get("name")->strOr();
                const std::int64_t inclusive = fn.get("inclusiveHits")->intOr();
                if (name.ends_with("!forgeCpuTestWork")) work = inclusive;
                if (name.ends_with("!forgeCpuTestLateCompare")) compare = inclusive;
                if (name.ends_with("!forgeCpuTestLateCaller")) caller = inclusive;
                if (name.ends_with("!RtlUserThreadStart")) root = inclusive;
            }
        std::fprintf(stderr, "cpu: late DLL work %lld, compare %lld, caller %lld, root %lld\n",
                     static_cast<long long>(work), static_cast<long long>(compare), static_cast<long long>(caller),
                     static_cast<long long>(root));
        CHECK(work > 0 && compare >= work && caller >= compare && root >= caller);
    }
#endif

    // 10. A counter run reports the machine's own facts beside its samples: the target's user CPU
    // time from its process times and, on Windows, the clock tick they count in, the nominal clock
    // and virtualization-based security. A machine without the counter refuses it by name, and one
    // whose source delivers no samples fails saying so: CI's virtual machines may do either. The
    // child spins 300 ms; children spinning 30 to 150 ms read 0.65 to 1.56 of that as user CPU
    // time on an i5-1035G4 running 4-job builds, so a third is a floor its kernel time (0 to 3
    // ticks, 47 ms) does not reach.
    {
        Result counted = runForge({ "cpu", "--sample-child", "--counter", "cycles", "--", selfExe, "--child", "cpu-busy", "300" });
        if (counted.code == 1 && (counted.err.find("no profile source for --counter cycles") != std::string::npos ||
                                  counted.err.find("perf_event_open refused") != std::string::npos)) {
            std::fprintf(stderr, "cpu: --counter cycles refused here, as documented: %s", counted.err.c_str());
        } else {
            auto j = parseJson(counted.out);
            CHECK(j.has_value());
            auto value = [&](std::string_view key) -> const JsonValue* { return j ? j->get(key) : nullptr; };
            auto number = [&](std::string_view key) { return value(key) && value(key)->isNumber() ? value(key)->numVal : -1.0; };
            const bool sampled = counted.code == 0 && number("samples") > 0;
            const bool silent = counted.code == 1 && number("samples") == 0 &&
                                counted.err.find("source delivered no samples") != std::string::npos;
            CHECK(sampled || silent);
            if (!sampled && !silent) std::fprintf(stderr, "cpu: --counter cycles exit %d: %s", counted.code, counted.err.c_str());
            const double userCpuMs = number("userCpuMs"), tickMs = number("userCpuTickMs");
            CHECK(userCpuMs >= 100);
#ifdef _WIN32
            // A whole number of ticks, to the JSON's 0.0001 ms.
            CHECK(tickMs > 0 && std::abs(userCpuMs - std::round(userCpuMs / tickMs) * tickMs) < 1e-4);
            CHECK(number("nominalClockHz") > 1e8);
            CHECK(value("virtualizationBasedSecurity") && value("virtualizationBasedSecurity")->isBool() && value("memoryIntegrity") &&
                  value("memoryIntegrity")->isBool());
#else
            CHECK(tickMs == 0 && value("nominalClockHz") && value("nominalClockHz")->isNull());
#endif
            std::fprintf(stderr, "cpu: --counter cycles %s, %.0f samples, user CPU %.3f ms\n", sampled ? "sampled" : "silent",
                         number("samples"), userCpuMs);
        }
    }

#ifdef __linux__
    // 11. llc-misses is refused, before any perf event opens, on every processor but Intel's.
    {
        Result llc = runForge({ "cpu", "--sample-child", "--counter", "llc-misses", "--", selfExe, "--child", "cpu-busy", "1" });
        const bool refused = llc.err.find("machine has no perf event for --counter llc-misses") != std::string::npos;
        CHECK(refused == (cpuVendor() != "GenuineIntel"));
        CHECK(!refused || (llc.code == 1 && llc.out.empty()));
    }
#endif

    removeAll(dir);
    std::fprintf(stderr, "cpu: %d checks, %d failures\n", checks - beforeChecks, failures - beforeFailures);
    return failures == beforeFailures ? 0 : 1;
}
