// Tests of memory.cpp, run by tests.cpp.
#include "tests.h"

void memoryHelpValidationAndNativeBoundaryHonorSinks()
{
#ifdef _WIN32
    Result help = runForge({ "memory", "--help" });
    CHECK(help.code == 0);
    CHECK(help.err.empty());
    CHECK(help.out.starts_with("usage: forge memory"));
    CHECK(help.out.find("--monitor") != std::string::npos);
    CHECK(help.out.find("--window") != std::string::npos);
    CHECK(help.out.find("--cancel-stdin") != std::string::npos);
    CHECK(help.out.find("--fixture") == std::string::npos);
    CHECK(help.out.find("memoryProbe") == std::string::npos);
    CHECK(runForge({ "memory", "-h" }).out == help.out);
    for (auto args : { std::vector<std::string_view>{ "memory" }, { "memory", "--unknown" }, { "memory", "--capture", "one", "two" }, { "memory", "--launch" }, { "memory", "--inspect-etl", "missing.etl", "-1" } }) {
        Result result = runForge(args);
        CHECK(result.code == 1);
        CHECK(result.out.empty());
        CHECK(result.err.starts_with("forge memory: "));
    }
    for (std::string_view mode : { "--monitor", "--window" }) {
        Result result = runForge({ "memory", mode });
        CHECK(result.code == 1);
        CHECK(result.err.starts_with("forge memory: "));
        CHECK(result.out.starts_with("{\"schemaVersion\":1,\"mode\":"));
        CHECK(result.out.find("\"monitoringComplete\":false") != std::string::npos);
        CHECK(result.out.find("\"captureComplete\":false") != std::string::npos);
    }
    for (std::string_view mode : { "--self-test", "--fixture", "--capture" }) {
        Result result = runForge({ "memory", mode });
        CHECK(result.code == 1);
        CHECK(result.out.empty());
        CHECK(result.err.find("runtime modes require the native forge.exe memory CLI") != std::string::npos);
    }
    CHECK(runForge({ "--fixture" }).err.starts_with("forge: unknown command '--fixture'"));
#else
    CHECK(runForge({ "--help" }).out.find("  memory ") == std::string::npos);
    for (auto args : { std::vector<std::string_view>{ "memory" }, { "memory", "--help" }, { "memory", "--monitor" } }) {
        Result result = runForge(args);
        CHECK(result.code == 1);
        CHECK(result.out.empty());
        CHECK(result.err == "forge memory: only Windows is supported\n");
    }
#endif
}

#ifdef _WIN32
void nativeMemoryDispatchAndLiteralUnicodeTarget()
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    for (auto args : { std::vector<std::string>{}, { "memory" }, { "memory", "--help" }, { "memory", "-h" }, { "memory", "--unknown" }, { "memory", "--capture", "one", "two" }, { "memory", "--monitor" }, { "memory", "--window" }, { "memory", "--launch" }, { "memory", "--ablation" }, { "memory", "--inspect-etl", "missing.etl", "4294967296" }, { "memory", "--monitor", "unused.json", "--interval-ms", "-10", "--", "target" }, { "memory", "--window", "unused.etl", "--duration-ms", "1001", "--", "target" }, { "memory", "--monitor", "unused.json", "--cancel-stdin", "--cancel-stdin", "--", "target" } }) {
        std::vector<std::string_view> views(args.begin(), args.end());
        Result expected = runForge(views);
        auto result = runProcess(forge, args, "");
        CHECK(result.has_value());
        if (!result) continue;
        CHECK(result->exitCode == expected.code);
        CHECK(result->out == expected.out);
        CHECK(result->err == expected.err);
    }

    const std::string dir = makeTempDir();
    const std::string target = dir + "child with space-\xE6\xB5\x8B\xF0\x9F\x94\xA7.exe";
    const std::string output = dir + "report-\xC2\xA7.json";
    auto bytes = readFile(executable);
    CHECK(bytes.has_value());
    if (bytes) {
        writeFixture(target, *bytes);
#if __has_feature(address_sanitizer)
        const auto runtime = pathFromUtf8(executable).parent_path() / "clang_rt.asan_dynamic-x86_64.dll";
        std::error_code ec;
        CHECK(std::filesystem::copy_file(runtime, pathFromUtf8(dir) / runtime.filename(), ec));
#endif
        const std::vector<std::string> literals{ "", "has space", "has\ttab", "has\"quote", "\\\"",
                                                 "trailing space slash\\", "Unicode \xE6\xB5\x8B\xF0\x9F\x94\xA7", "--window" };
        std::vector<std::string> args{ "memory", "--monitor", output, "--", target, "--child", "echo", "0" };
        args.insert(args.end(), literals.begin(), literals.end());
        auto result = runProcess(forge, args, "");
        CHECK(result.has_value());
        if (result) {
            CHECK(result->exitCode == 0);
            CHECK(result->err.empty());
            CHECK(result->out.starts_with("{\"schemaVersion\":1,\"mode\":\"monitor\""));
            CHECK(result->out.find("\"monitoringComplete\":true") != std::string::npos);
            CHECK(result->out.find("\"childExitCode\":0") != std::string::npos);
            auto report = readFile(output);
            CHECK(report.has_value());
            if (report) CHECK(*report == result->out);
            auto log = readFile(output + ".target.log");
            CHECK(log.has_value());
            std::string expected;
            for (const auto& literal : literals) expected += literal + "\n";
            if (log) CHECK(*log == "child stderr line\n" + expected);
        }
    }
    for (const std::string& input : { std::string(), std::string(1, '\0') }) {
        const std::string cancelledOutput = dir + (input.empty() ? "cancel-eof.json" : "cancel-byte.json");
        const std::vector<std::string> args{ "memory", "--monitor", cancelledOutput, "--cancel-stdin", "--", forge, "memory", "--help" };
        auto result = runProcess(forge, args, input);
        CHECK(result.has_value());
        if (!result) continue;
        CHECK(result->exitCode == 1);
        CHECK(result->out.find("monitor interrupted") != std::string::npos);
        CHECK(result->out.find("\"monitoringComplete\":false") != std::string::npos);
        CHECK(result->out.find("\"childExitCode\":1223") != std::string::npos);
        auto report = readFile(cancelledOutput);
        CHECK(report.has_value());
        if (report) CHECK(*report == result->out);
    }
    removeAll(dir);
}

// Whether this process may start the heap trace a window capture needs. StartTraceW's documentation
// of ERROR_ACCESS_DENIED: "Only users with administrative privileges, users in the Performance Log
// Users group, and services running as LocalSystem, LocalService, NetworkService can control event
// tracing sessions." Administrators counts only when enabled, that is in an elevated token.
bool canControlTraceSessions()
{
    for (WELL_KNOWN_SID_TYPE type : { WinBuiltinAdministratorsSid, WinBuiltinPerfLoggingUsersSid, WinLocalSystemSid,
                                      WinLocalServiceSid, WinNetworkServiceSid }) {
        BYTE sid[SECURITY_MAX_SID_SIZE];
        DWORD size = sizeof(sid);
        BOOL member = FALSE;
        if (CreateWellKnownSid(type, nullptr, sid, &size) && CheckTokenMembership(nullptr, sid, &member) && member)
            return true;
    }
    return false;
}

// Runs forge with args, a window capture, checks it exits 0 and returns its result. Where this
// process may not start the heap trace (canControlTraceSessions), it checks forge's named refusal
// instead and returns nothing: the suite then passes for a contributor without those rights, still
// checking something.
std::optional<ProcessResult> windowCapture(const std::vector<std::string>& args)
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    auto result = runProcess(forge, args, "");
    CHECK(result.has_value());
    if (!result) return std::nullopt;
    if (canControlTraceSessions()) {
        CHECK(result->exitCode == 0);
        if (result->exitCode != 0)
            std::fprintf(stderr, "memory: window capture exited %d:\n%s", result->exitCode, result->err.c_str());
        return *result;
    }
    CHECK(result->exitCode == 1);
    const auto report = parseJson(result->out);
    const JsonValue* error = report ? report->get("error") : nullptr;
    CHECK(error && error->strOr() == "StartTraceW: Windows error 5 (access denied): a heap trace needs Performance Log "
                                     "Users membership or an elevated Administrators token");
    return std::nullopt;
}

// A window capture reads its exited target's trace without asking tdh.dll for any heap event's
// schema. Each lookup asks the Windows Management Instrumentation service: the "heap schema opcode"
// line once printed per event type took 0.12-0.35 s a line and 0.8-3.5 s a capture, all after the
// target had exited; without them the trace is read in 31-109 ms (i5-1035G4, Windows 11 26300,
// 2026-12-10).
void windowLooksUpNoHeapSchemaAfterTheTargetExits()
{
    const std::string dir = makeTempDir();
    const auto result = windowCapture({ "memory", "--window", dir + "window.etl", "--duration-ms", "1000", "--",
                                        testExecutablePath(), "--child", "echo", "0" });
    if (result) {
        const auto report = parseJson(result->out);
        const JsonValue* events = report ? report->get("heapEvents") : nullptr;
        CHECK(events && events->intOr(0) > 0);
        CHECK(result->err.find("heap schema") == std::string::npos);
    }
    removeAll(dir);
}

// A first launch from a directory Windows has not seen: apphelp.dll's work for it moves a block it
// reallocates, as the `realloc-move` child then does, and the heap logs each such move as an Alloc
// of the new block, a Free of the old one and the ReAlloc naming both. The window folds the first
// two into the ReAlloc (counts.movedRealloc), so its accounting stays complete.
void windowFoldsTheMovedReallocationsOfAFirstLaunch()
{
    const std::string executable = testExecutablePath();
    const std::string dir = makeTempDir();
    const std::string target = dir + "tests.exe";
    std::error_code ec;
    CHECK(std::filesystem::copy_file(pathFromUtf8(executable), pathFromUtf8(target), ec));
    CHECK(std::filesystem::copy_file(pathFromUtf8(executable.substr(0, executable.size() - 4) + ".pdb"),
                                     pathFromUtf8(dir + "tests.pdb"), ec));
#if __has_feature(address_sanitizer)
    const auto runtime = pathFromUtf8(executable).parent_path() / "clang_rt.asan_dynamic-x86_64.dll";
    CHECK(std::filesystem::copy_file(runtime, pathFromUtf8(dir) / runtime.filename(), ec));
#endif
    const auto result = windowCapture({ "memory", "--window", dir + "window.etl", "--duration-ms", "1000", "--", target,
                                        "--child", "realloc-move" });
    if (result) {
        const auto report = parseJson(result->out);
        const JsonValue* counts = report ? report->get("counts") : nullptr;
        const JsonValue* moved = counts ? counts->get("movedRealloc") : nullptr;
        CHECK(moved && moved->intOr(0) > 0);
    }
    removeAll(dir);
}
#endif
