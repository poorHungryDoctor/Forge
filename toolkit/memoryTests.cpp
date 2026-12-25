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
    // The cancel must reach the monitor before its child exits, so the child sleeps 60 s
    // (`plan-sleep`) until the monitor kills it. A child that exits at once (`forge memory --help`
    // did) races the cancel: when it exits first, the run completes normally, as it did on a GitHub
    // Windows runner.
    for (const std::string& input : { std::string(), std::string(1, '\0') }) {
        const std::string cancelledOutput = dir + (input.empty() ? "cancel-eof.json" : "cancel-byte.json");
        const std::vector<std::string> args{ "memory", "--monitor", cancelledOutput, "--cancel-stdin", "--",
                                             executable, "--child", "plan-sleep", cancelledOutput + ".pid" };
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

// Runs forge with args, a window capture, checks it exits with expectedExit and returns its result.
// Where this process may not start the heap trace (canControlTraceSessions), it checks forge's
// named refusal instead and returns nothing: the suite then passes for a contributor without those
// rights, still checking something.
std::optional<ProcessResult> windowCapture(const std::vector<std::string>& args, int expectedExit = 0)
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    auto result = runProcess(forge, args, "");
    CHECK(result.has_value());
    if (!result) return std::nullopt;
    if (canControlTraceSessions()) {
        CHECK(result->exitCode == expectedExit);
        if (result->exitCode != expectedExit)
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

// A window starts when the target's own code does, at its entry point, not when its main thread is
// resumed: the `loader-spin` child spins 200 ms in a TLS callback the loader runs before the entry
// point, the entry point comes after the spin's end, which the child writes, and a 10 ms window
// still holds allocations whose stacks resolve through its PDB. The spin need not come after
// resume: on GitHub's Windows Server 2025 runner, starting the heap trace ran the loader, the
// callback included, on a thread of its own before resume, and the entry point came 0.3 ms after
// it. An x86 target (SysWOW64's hostname.exe, which has no local PDB) reaches its entry point too
// and runs on.
void windowStartsAtTheTargetEntryPoint()
{
    const std::string dir = makeTempDir();
    const auto result = windowCapture({ "memory", "--window", dir + "window.etl", "--duration-ms", "10", "--",
                                        testExecutablePath(), "--child", "loader-spin", dir + "spinEnd.txt" });
    if (result) {
        const auto report = parseJson(result->out);
        const JsonValue* window = report ? report->get("window") : nullptr;
        const JsonValue* entry = window ? window->get("entryQpc") : nullptr;
        const auto spinEndText = readFile(dir + "spinEnd.txt");
        const std::int64_t spinEnd = spinEndText ? std::strtoll(spinEndText->c_str(), nullptr, 10) : 0;
        CHECK(spinEnd > 0 && entry && entry->isNumber() && entry->intOr(0) >= spinEnd);
        if (!(spinEnd > 0 && entry && entry->isNumber() && entry->intOr(0) >= spinEnd))
            std::fprintf(stderr, "memory: loader-spin spun until %lld, window.entryQpc %s:\n%s", static_cast<long long>(spinEnd),
                         entry && entry->isNumber() ? entry->numRaw.c_str() : "absent or null", result->err.c_str());
    }
    wchar_t wow64[MAX_PATH];
    const UINT length = GetSystemWow64DirectoryW(wow64, MAX_PATH);
    CHECK(length > 0 && length < MAX_PATH);
    // Exits 1: the capture fails for want of a local PDB, after the target has run.
    const auto x86 = windowCapture({ "memory", "--window", dir + "x86.etl", "--duration-ms", "10", "--",
                                     utf16ToUtf8(std::wstring_view(wow64, length)) + "\\hostname.exe" },
                                   1);
    if (x86) {
        const auto report = parseJson(x86->out);
        const JsonValue* exitCode = report ? report->get("childExitCode") : nullptr;
        CHECK(exitCode && exitCode->isNumber() && exitCode->intOr(-1) == 0);
        const JsonValue* window = report ? report->get("window") : nullptr;
        const JsonValue* toEntry = window ? window->get("resumeToEntryMs") : nullptr;
        CHECK(toEntry && toEntry->doubleOr(0) > 0);
    }
    removeAll(dir);
}

// A .NET assembly (it has a CLR header) is refused by name. A window's duration starts at the
// executable's entry point, and neither the .NET Framework's x64 RegAsm.exe (AddressOfEntryPoint 0)
// nor its x86 one (an entry stub) could carry the breakpoint there: WriteProcessMemory failed with
// Windows error 998 on both.
void windowRefusesDotNetAssemblies()
{
    wchar_t windows[MAX_PATH];
    const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
    CHECK(length > 0 && length < MAX_PATH);
    const std::string dir = makeTempDir();
    for (const char* framework : { "Framework64", "Framework" }) {
        const auto result = windowCapture({ "memory", "--window", dir + framework + ".etl", "--duration-ms", "10", "--",
                                            utf16ToUtf8(std::wstring_view(windows, length)) + "\\Microsoft.NET\\" +
                                                framework + "\\v4.0.30319\\RegAsm.exe" },
                                          1);
        if (!result) continue;
        const auto report = parseJson(result->out);
        const JsonValue* error = report ? report->get("error") : nullptr;
        CHECK(error && error->strOr().starts_with("window needs a native executable; this one is a .NET assembly"));
    }
    removeAll(dir);
}
#endif
