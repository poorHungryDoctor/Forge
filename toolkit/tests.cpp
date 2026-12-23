// forge's tests: every case runs, and the process exits 1 if any check failed.
#include "tests.h"

#ifdef _WIN32
// Here, not in tests.h: only the gpu-alloc child mode below uses it, and the rpcndr.h it pulls in
// declares a global `byte` that makes formatTests.cpp's `byte` helper ambiguous.
#include <d3d11.h> // d3d11.dll itself is loaded at run time
#undef small // rpcndr.h defines it as char
#endif

#ifdef _WIN32
#define FORGE_TEST_NOINLINE __declspec(noinline)
#else
#define FORGE_TEST_NOINLINE __attribute__((noinline))
#endif

static volatile std::uint64_t forgeCpuBusySink = 0;

FORGE_TEST_NOINLINE std::uint64_t forgeCpuTestHotspot(int durationMs)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(durationMs);
    std::uint64_t acc = 1;
    while (std::chrono::steady_clock::now() < deadline) {
        for (int i = 0; i < 4096; ++i) {
            acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
            forgeCpuBusySink = acc;
        }
    }
    return acc;
}

FORGE_TEST_NOINLINE std::uint64_t forgeCpuTestCaller(int durationMs)
{
    const std::uint64_t value = forgeCpuTestHotspot(durationMs);
    forgeCpuBusySink = value ^ 0x55AA55AAULL;
    return value;
}

#ifdef _WIN32
// When the `loader-spin` child's TLS callback stopped spinning, in QueryPerformanceCounter ticks.
static std::int64_t forgeLoaderSpinEnd = 0;

// A TLS callback: the loader runs it at process start, before main, inside `LdrInitializeThunk`,
// the bottom frame of the process's start, on the first thread to run in the process. That is the
// initial thread unless something started another first: starting a heap trace did, on GitHub's
// Windows Server 2025 runner. For the `loader-spin` child it spins 200 ms there, so that samples of
// the process's start are many, not one by chance, then records when it stopped. It reads the
// command line, not main's arguments: main has not run yet.
void NTAPI forgeCpuTestTlsCallback(PVOID, DWORD reason, PVOID)
{
    if (reason == DLL_PROCESS_ATTACH && std::wcsstr(GetCommandLineW(), L"loader-spin")) {
        forgeCpuBusySink = forgeCpuTestHotspot(200);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        forgeLoaderSpinEnd = now.QuadPart;
    }
}

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:forgeCpuTestTlsCallbackEntry")
#pragma section(".CRT$XLF", read)
extern "C" __declspec(allocate(".CRT$XLF")) const PIMAGE_TLS_CALLBACK forgeCpuTestTlsCallbackEntry =
    forgeCpuTestTlsCallback;
#endif

// Fixed CPU work: rounds blocks of 4096 dependent multiply-adds. Appends to stallsUs every gap over
// 20 us between consecutive rounds (a round takes about 1 us), that is each time the thread was
// stopped: by a sampler holding it, or by the scheduler.
FORGE_TEST_NOINLINE std::uint64_t forgeCpuTestWork(std::uint64_t rounds, std::vector<double>& stallsUs)
{
    std::uint64_t acc = 1;
    auto last = std::chrono::steady_clock::now();
    for (std::uint64_t round = 0; round < rounds; ++round) {
        for (int i = 0; i < 4096; ++i) acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
        forgeCpuBusySink = acc;
        const auto now = std::chrono::steady_clock::now();
        const double gapUs = std::chrono::duration<double, std::micro>(now - last).count();
        if (gapUs > 20) stallsUs.push_back(gapUs);
        last = now;
    }
    return acc;
}

// Recurses depth frames, then runs forgeCpuTestWork(rounds, stallsUs). The volatile local is read
// after the call, so the compiler cannot turn the recursion into a loop.
FORGE_TEST_NOINLINE std::uint64_t forgeCpuTestRecurse(int depth, std::uint64_t rounds, std::vector<double>& stallsUs)
{
    if (depth == 0) return forgeCpuTestWork(rounds, stallsUs);
    volatile int frame = depth;
    const std::uint64_t value = forgeCpuTestRecurse(depth - 1, rounds, stallsUs);
    return value + static_cast<std::uint64_t>(frame);
}

#ifdef _WIN32
// The comparator `forgeCpuTestLateCaller` hands to msvcrt's `qsort`. On its first call it runs
// `forgeCpuTestWork`, so every sample of that work has msvcrt's frames between it and the caller.
// Those frames are in a module the child loads only after it has started, which is what the
// `cpu-late-dll` child exists to put under the sampler.
FORGE_TEST_NOINLINE int __cdecl forgeCpuTestLateCompare(const void*, const void*)
{
    static bool first = true;
    if (first) {
        first = false;
        std::vector<double> stallsUs;
        forgeCpuBusySink = forgeCpuTestWork(500000, stallsUs);
    }
    return 0;
}

// Sorts two elements with sort, so that `forgeCpuTestLateCompare` runs with msvcrt's frames between
// it and this function. sort: msvcrt.dll's `qsort`, as the child loaded it.
FORGE_TEST_NOINLINE void forgeCpuTestLateCaller(void(__cdecl* sort)(void*, size_t, size_t, int(__cdecl*)(const void*, const void*)))
{
    int pair[2] = { 2, 1 };
    sort(pair, 2, sizeof pair[0], forgeCpuTestLateCompare);
    forgeCpuBusySink = static_cast<std::uint64_t>(pair[0]);
}
#endif

int checks = 0;
int failures = 0;

// Records one expectation. ok: whether it held. expression, file, line: where it is written.
void check(bool ok, const char* expression, const char* file, int line)
{
    ++checks;
    if (ok)
        return;
    ++failures;
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expression);
}

int skips = 0;

void skip(std::string_view why)
{
    ++skips;
    std::fprintf(stderr, "skipped: %.*s\n", static_cast<int>(why.size()), why.data());
}

// Appends written text to the std::string passed as context.
void writeString(void* context, std::string_view text)
{
    static_cast<std::string*>(context)->append(text);
}

// Runs forge in-process and captures its output. args: the arguments after the program name.
Result runForge(std::vector<std::string_view> args)
{
    Result result;
    result.code = run(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString });
    return result;
}

// --- Running child processes and finding clang-format (design "Layout and build", "Finding
// tools"). The tests binary acts as its own test child (mode "--child ..."), so no second program
// is needed; wmain/main below dispatches to runChildMode before the normal test suite runs. ---

// This test binary's own path, so the process tests can spawn it as a controllable child.
std::string testExecutablePath()
{
#ifdef _WIN32
    wchar_t buffer[MAX_PATH];
    DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    return utf16ToUtf8(std::wstring_view(buffer, length));
#else
    char buffer[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer));
    CHECK(length > 0);
    return length > 0 ? std::string(buffer, static_cast<std::size_t>(length)) : std::string();
#endif
}

// This process's id, for a child that publishes it to the test.
static unsigned long testProcessId()
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(getpid());
#endif
}

// <toolkit>/fixtures/, the PE fixtures `forge inspect`'s own tests read (design "Tests, written
// first"), found beside testExecutablePath()'s <toolkit>/build/tests(.exe).
std::string fixturesDirectory()
{
    auto buildDir = pathFromUtf8(testExecutablePath()).parent_path();
    if (buildDir.filename() == "san")
        buildDir = buildDir.parent_path();
    return joinPath(pathToUtf8(buildDir.parent_path()), "fixtures/");
}

// The hardware page size, so GuardedBuffer places its guard page on a real page boundary.
std::size_t systemPageSize()
{
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return static_cast<std::size_t>(info.dwPageSize);
#else
    long size = sysconf(_SC_PAGESIZE);
    return size > 0 ? static_cast<std::size_t>(size) : 4096;
#endif
}

namespace {
// Acts as a controllable child process for the runProcess tests. Mode "echo": args[2] is the exit
// code, args[3..] are written one per line, then everything read from stdin is copied to stdout,
// then a fixed line goes to stderr. Mode "exit": exits with args[2] at once, reading nothing, for a
// child that inherits the suite's stdin (a shell may hold it open forever, and "echo" then waits on
// it). Mode "flood": floodSize bytes go to stdout before stdin is read at all (proving the pipes
// are full-duplex, not sequential), then the stdin byte count goes to stderr. Mode "guard": reads
// one byte past the end of a GuardedBuffer, proving it crashes (design "Tests" item 4) rather than
// exiting 0. args: this process's own arguments; args[0] is "--child", args[1] the mode.
int runChildMode(const std::vector<std::string>& args)
{
    std::string mode = args.size() > 1 ? args[1] : std::string();
#ifdef _WIN32
    if (mode == "loader-spin") {
        // The work is in forgeCpuTestTlsCallback. args[2], when given: a file to write when it
        // stopped spinning to, in QueryPerformanceCounter ticks.
        if (args.size() == 3) std::ofstream(pathFromUtf8(args[2]), std::ios::binary) << forgeLoaderSpinEnd;
        return 0;
    }
    if (mode == "realloc-move") {
        // Grows a 64-byte block to 4096 bytes while the block allocated after it is live, so the
        // heap must move it; exits 1 if it did not. The Windows heap calls, unlike malloc and free,
        // are never elided by the optimizer.
        HANDLE heap = GetProcessHeap();
        void* block = HeapAlloc(heap, 0, 64);
        void* neighbour = HeapAlloc(heap, 0, 64);
        const auto original = reinterpret_cast<std::uintptr_t>(block);
        void* grown = block ? HeapReAlloc(heap, 0, block, 4096) : nullptr;
        const bool moved = grown && reinterpret_cast<std::uintptr_t>(grown) != original;
        HeapFree(heap, 0, grown ? grown : block);
        HeapFree(heap, 0, neighbour);
        return moved ? 0 : 1;
    }
    if (mode == "gpu-alloc" && args.size() == 3) {
        // Allocates a 256 MiB buffer on the default hardware GPU (Direct3D 11, loaded at run time)
        // and fills it from host memory so the video memory manager makes it resident (clearing a
        // view left it only committed on an Intel iGPU: 1.6 MiB resident of 257.7 MiB committed),
        // prints "allocated", then holds it for args[2] ms. Exits 3 with a message when there is no
        // hardware device.
        HMODULE d3d = LoadLibraryW(L"d3d11.dll");
        using CreateDevice = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*,
                                              UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        auto create = d3d ? reinterpret_cast<CreateDevice>(GetProcAddress(d3d, "D3D11CreateDevice")) : nullptr;
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        if (!create || FAILED(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                     &device, nullptr, &context))) {
            std::fputs("no hardware Direct3D 11 device\n", stderr);
            return 3;
        }
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = 256u << 20;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Buffer* buffer = nullptr;
        if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer))) {
            std::fputs("cannot create the 256 MiB buffer\n", stderr);
            return 4;
        }
        std::vector<char> host(desc.ByteWidth, 1);
        context->UpdateSubresource(buffer, 0, nullptr, host.data(), 0, 0);
        D3D11_QUERY_DESC queryDesc{ D3D11_QUERY_EVENT, 0 };
        ID3D11Query* done = nullptr;
        device->CreateQuery(&queryDesc, &done);
        context->End(done);
        context->Flush();
        BOOL finished = FALSE;
        while (context->GetData(done, &finished, sizeof finished, 0) != S_OK)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::fputs("allocated\n", stdout);
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(args[2].c_str())));
        return 0;
    }
    if (mode == "pool-churn") {
        // Keeps the thread pool's worker factory creating threads (each callback blocks 2 ms), so a
        // process suspend races thread creation; the ps suspend test uses it.
        for (;;) {
            TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE, PVOID) { Sleep(2); }, nullptr, nullptr);
            Sleep(0);
        }
    }
#endif
    if (mode == "exit" && args.size() == 3)
        return std::atoi(args[2].c_str());
    if (mode == "echo") {
        int exitCode = args.size() > 2 ? std::atoi(args[2].c_str()) : 0;
        for (std::size_t i = 3; i < args.size(); ++i) {
            std::fwrite(args[i].data(), 1, args[i].size(), stdout);
            std::fputc('\n', stdout);
        }
        char buffer[65536];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
            std::fwrite(buffer, 1, n, stdout);
        std::fputs("child stderr line\n", stderr);
        return exitCode;
    }
    if (mode == "flood") {
        std::string chunk(floodSize, 'F');
        std::fwrite(chunk.data(), 1, chunk.size(), stdout);
        std::size_t total = 0;
        char buffer[65536];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
            total += n;
        std::fprintf(stderr, "%zu", total);
        return 0;
    }
    if (mode == "bench" && (args.size() == 5 || args.size() == 6)) {
        int delay = std::atoi(args[4].c_str());
        if (args.size() == 6 && readFile(args[2]).value_or("").find(args[3]) == std::string::npos)
            delay = std::atoi(args[5].c_str());
        std::ofstream log(pathFromUtf8(args[2]), std::ios::app | std::ios::binary);
        log << args[3];
        log.close();
        if (!log || std::getchar() != EOF)
            return 9;
        std::puts("child stdout");
        std::fputs("child stderr", stderr);
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        return 0;
    }
    if (mode == "guard") {
#ifdef _WIN32
        // Without this, an unhandled access violation would pop a Windows Error Reporting dialog
        // and hang the build instead of just exiting with the exception code.
        SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif
        GuardedBuffer buffer("x");
        std::string_view bytes = buffer.bytes();
        volatile char crash = *(bytes.data() + bytes.size()); // one byte past the end: the guard page
        (void)crash;
        return 0; // unreached if the guard page is truly inaccessible
    }
    if (mode == "drift") {
        // Stands in for a clang-format that never settles (formatText's fixpoint loop, design "Per
        // file" 2): copies stdin to stdout with one extra space before the first newline (or at the
        // end, if there is none), so every pass's output differs from its input.
        std::string input;
        char buffer[65536];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
            input.append(buffer, n);
        std::size_t newlineAt = input.find('\n');
        if (newlineAt == std::string::npos)
            input += ' ';
        else
            input.insert(newlineAt, " ");
        std::fwrite(input.data(), 1, input.size(), stdout);
        return 0;
    }
    if (mode == "fail") {
        // Stands in for a clang-format that errors out (formatText's exit-code error, design "Per
        // file" 2).
        std::fputs("fail: pretend clang-format failure\n", stderr);
        return 3;
    }
    if (mode == "compiler") {
        // Stands in for a gcc asked `-x <language> -E -v -`, or for the pinned clang or clang-tidy
        // (`fakeCompiler`): args[2..] are its own arguments.
        const std::string self = testExecutablePath();
        if (args.size() == 3 && args[2] == "--version") {
            std::fputs(("clang version " + std::string(clangFormatVersion) + "\n").c_str(), stdout);
            return 0;
        }
        if (std::find(args.begin() + 2, args.end(), "-###") != args.end()) {
            std::string job = " \"";
            for (const char c : self) {
                if (c == '"' || c == '\\' || c == '$')
                    job.push_back('\\');
                job.push_back(c);
            }
            job += "\" \"-cc1\"\n" + readFile(self + ".jobs").value_or("");
            std::fwrite(job.data(), 1, job.size(), stderr);
            std::ofstream(pathFromUtf8(self + ".listings"), std::ios::binary | std::ios::app) << "-###\n";
            return 0;
        }
        std::string line, language;
        for (std::size_t i = 2; i < args.size(); ++i) {
            line += (i == 2 ? "" : " ") + args[i];
            if (args[i] == "-x" && i + 1 < args.size())
                language = args[i + 1];
        }
        std::ofstream(pathFromUtf8(self + ".runs"), std::ios::binary | std::ios::app) << line << '\n';
        if (language.empty())
            return 1;
        const std::expected<std::string, std::string> said = readFile(self + "." + language);
        if (!said)
            return 1;
        std::fwrite(said->data(), 1, said->size(), stderr);
        return 0;
    }
    if (mode == "shrink-bug") {
        std::string input;
        if (args.size() > 2 && !args[2].empty()) {
            auto r = readFile(args[2]);
            if (!r)
                return 4;
            input = std::move(*r);
        } else {
            char buffer[65536];
            std::size_t n;
            while ((n = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
                input.append(buffer, n);
        }
        if (input.find("SYNTAX_ERR") != std::string::npos) {
            std::fputs("parse error: malformed candidate\n", stderr);
            return 2;
        }
        if (input.find("TRIGGER_ALPHA") != std::string::npos && input.find("TRIGGER_BETA") != std::string::npos) {
            std::fputs("Assertion failed: alpha+beta interaction\n", stderr);
            return 42;
        }
        return 0;
    }
    if (mode == "shake-build" && args.size() > 2) {
        // Compile args[2] with the pinned clang into the current directory (shake's worktree), run
        // the program, and pass the compiler's stderr on, where shake looks for the driver's "###
        // Adding argument" proof line.
#ifdef _WIN32
        const std::string compiler = joinPath(toolchainDirectory(toolchainCacheRoot()), "clang-cl.exe");
        const std::vector<std::string> flags{ "--no-default-config", "/nologo", "/clang:-O2", "/MT", "/EHsc", args[2], "/Feprog.exe" };
        const std::string program = ".\\prog.exe";
#else
        const std::string compiler = joinPath(toolchainDirectory(toolchainCacheRoot()), "clang++");
        const std::vector<std::string> flags{ "-O2", args[2], "-o", "prog" };
        const std::string program = "./prog";
#endif
        auto compiled = runProcess(compiler, flags, "");
        if (!compiled)
            return 5;
        std::fputs(compiled->err.c_str(), stderr);
        if (compiled->exitCode != 0)
            return 6;
        auto ran = runProcess(program, {}, "");
        if (!ran)
            return 7;
        std::fputs(ran->out.c_str(), stdout);
        return ran->exitCode;
    }
    if (mode == "shake-probe" && args.size() > 2) {
        std::string kind = args[2];
        std::error_code ec;
        std::filesystem::create_directories("out", ec);
        std::string payload = "deterministic-base\n";
        if (kind == "pure") {
            std::vector<std::string> rels;
            if (std::filesystem::exists("in", ec)) {
                for (std::filesystem::recursive_directory_iterator it("in", ec), end; !ec && it != end; it.increment(ec)) {
                    if (it->is_regular_file(ec)) {
                        std::string rel = pathToUtf8(std::filesystem::relative(it->path(), ".", ec));
                        rels.push_back(rel + "=" + readFile(pathToUtf8(it->path())).value_or(""));
                    }
                }
            }
            std::sort(rels.begin(), rels.end());
            for (const std::string& r : rels)
                payload += r + ";";
        } else if (kind == "tz") {
            payload += std::string("TZ=") + getEnvVar("TZ").value_or("<unset>") + "\n";
        } else if (kind == "path") {
            payload += pathToUtf8(std::filesystem::current_path(ec)) + "\n";
        } else if (kind == "order") {
            // Sensitive to input file modification timestamp ordering staged by --in.
            auto ta = std::filesystem::last_write_time("in/a.txt", ec);
            auto tb = std::filesystem::last_write_time("in/b.txt", ec);
            payload += (ta < tb ? "a_older\n" : (tb < ta ? "b_older\n" : "tied\n"));
        } else if (kind == "threads") {
            std::string tv = getEnvVar("FORGE_TEST_THREADS").value_or("1");
            std::fwrite(tv.data(), 1, tv.size(), stdout);
            payload += "threads=" + tv + "\n";
        }
        std::ofstream ofs("out/artifact.txt", std::ios::binary | std::ios::trunc);
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        ofs.close();
        std::fputs("ok\n", stdout);
        return ofs ? 0 : 5;
    }
    if (mode == "plan-step" && args.size() >= 6) {
        // A `forge plan run` task: args[2] the directory for <name>.times, args[3] the name,
        // args[4] the ms to sleep, args[5] the exit code, args[6..] files to write. <name>.times
        // holds the steady-clock start and end in ns, system-wide on both platforms
        // (QueryPerformanceCounter, CLOCK_MONOTONIC), so the tests can compare intervals across
        // processes.
        auto nowNs = [] {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        };
        const long long start = nowNs();
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(args[4].c_str())));
        for (std::size_t i = 6; i < args.size(); ++i) {
            std::error_code ec;
            std::filesystem::create_directories(pathFromUtf8(args[i]).parent_path(), ec);
            std::ofstream(pathFromUtf8(args[i]), std::ios::binary) << args[3];
        }
        const long long end = nowNs();
        std::ofstream(pathFromUtf8(args[2] + args[3] + ".times"), std::ios::binary) << start << " " << end << "\n";
        std::printf("step %s\n", args[3].c_str());
        return std::atoi(args[5].c_str());
    }
    if (mode == "plan-make" && args.size() >= 5) {
        // A `forge plan run` task that acts like a compile, run in the plan's directory, whose argv
        // names no absolute path but this program's, so plans in two directories share its key. It
        // fails (exit 1) when fail.flag exists there; else it appends a line to runs.log, writes
        // args[2] (the output) as the bytes of each dependency args[5..] followed by args[3] filler
        // bytes, and writes the Make-format depfile args[4] ("-" for none) naming the dependencies,
        // spaces escaped as clang escapes them. A dependency given as "+name" is named "name" and
        // has a byte appended after the depfile is written, as an edit made during a compile would.
        std::error_code ec;
        if (std::filesystem::exists("fail.flag", ec))
            return 1;
        std::ofstream("runs.log", std::ios::binary | std::ios::app) << "run\n";
        std::string output;
        std::string depfile = args[2] + ":";
        std::vector<std::string> edited;
        for (std::size_t i = 5; i < args.size(); ++i) {
            std::string name = args[i];
            if (name.starts_with('+')) {
                name.erase(0, 1);
                edited.push_back(name);
            }
            output += readFile(name).value_or("");
            depfile += " \\\n ";
            for (char c : name)
                depfile += c == ' ' ? std::string("\\ ") : std::string(1, c);
        }
        output.append(std::stoul(args[3]), 'x');
        std::filesystem::create_directories(pathFromUtf8(args[2]).parent_path(), ec);
        std::ofstream(pathFromUtf8(args[2]), std::ios::binary) << output;
        if (args[4] != "-")
            std::ofstream(pathFromUtf8(args[4]), std::ios::binary) << depfile << "\n";
        for (const std::string& name : edited)
            std::ofstream(pathFromUtf8(name), std::ios::binary | std::ios::app) << "!";
        return 0;
    }
    if (mode == "plan-sleep" && args.size() == 3) {
        // Publishes its pid in args[2] (written aside, then renamed, so a reader never sees half of
        // it) and sleeps far past any test's timeout.
        std::ofstream(pathFromUtf8(args[2] + ".tmp"), std::ios::binary) << testProcessId();
        std::error_code ec;
        std::filesystem::rename(pathFromUtf8(args[2] + ".tmp"), pathFromUtf8(args[2]), ec);
        std::this_thread::sleep_for(std::chrono::seconds(60));
        return 0;
    }
    if (mode == "plan-tree" && (args.size() == 3 || args.size() == 4)) {
        // Starts a plan-sleep grandchild, waits until it has published its pid, then sleeps: a
        // timeout must kill both. It publishes its own pid beside the grandchild's. A fourth
        // argument makes it exit at once, leaving the grandchild running.
        std::ofstream(pathFromUtf8(args[2] + ".self"), std::ios::binary) << testProcessId();
        std::thread([pidFile = args[2]] {
            (void)runProcess(testExecutablePath(), std::vector<std::string>{ "--child", "plan-sleep", pidFile }, "");
        }).detach();
        std::error_code ec;
        for (int i = 0; i < 1000 && !std::filesystem::exists(pathFromUtf8(args[2]), ec); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (args.size() == 3)
            std::this_thread::sleep_for(std::chrono::seconds(60));
        return 0;
    }
    if (mode == "watch-self") {
        // Runs `forge watch --pid <this process> --json --interval-ms 50` writing to the real
        // stdout as forge's own main does (same sink, which flushes each record), until killed from
        // outside.
        std::string pid = std::to_string(testProcessId());
        std::vector<std::string_view> views{ "watch", "--pid", pid, "--json", "--interval-ms", "50" };
        auto write = [](void* context, std::string_view text) { std::fwrite(text.data(), 1, text.size(), static_cast<FILE*>(context)); };
        auto flush = [](void* context) { std::fflush(static_cast<FILE*>(context)); };
        return run(views, Sink{ stdout, write, false, flush }, Sink{ stderr, write, false, flush });
    }
    if (mode == "plan-run" && args.size() > 3) {
        // Acts as forge: publishes its pid in args[2], then runs `forge plan` with args[3..], so a
        // test can kill the forge process while its task runs.
        std::ofstream(pathFromUtf8(args[2]), std::ios::binary) << testProcessId();
        std::vector<std::string_view> views{ "plan" };
        views.insert(views.end(), args.begin() + 3, args.end());
        std::string out, err;
        return run(views, Sink{ &out, writeString }, Sink{ &err, writeString });
    }
    if (mode == "cpu-busy") {
        int ms = args.size() > 2 ? std::atoi(args[2].c_str()) : 150;
        if (ms < 10) ms = 10;
        if (ms > 10000) ms = 10000;
        const std::uint64_t res = forgeCpuTestCaller(ms);
        std::fputs(res ? "done\n" : "zero\n", stdout);
        return 0;
    }
    if (mode == "cpu-deep" && args.size() == 4) {
        // Prints its run time in ms, its stall count and its median stall in us.
        std::vector<double> stallsUs;
        stallsUs.reserve(100000);
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t res = forgeCpuTestRecurse(std::atoi(args[3].c_str()), std::strtoull(args[2].c_str(), nullptr, 10), stallsUs);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        double medianUs = 0;
        if (!stallsUs.empty()) {
            std::nth_element(stallsUs.begin(), stallsUs.begin() + stallsUs.size() / 2, stallsUs.end());
            medianUs = stallsUs[stallsUs.size() / 2];
        }
        std::printf("%.1f %zu %.1f %d\n", ms, stallsUs.size(), medianUs, static_cast<int>(res & 1));
        return 0;
    }
#ifdef _WIN32
    if (mode == "cpu-late-dll") {
        // Loads msvcrt.dll, which tests.exe does not load eagerly (it imports only ntdll and
        // kernel32, everything else is delay-loaded), and runs a few hundred ms of work under a
        // call through it.
        if (GetModuleHandleW(L"msvcrt.dll")) {
            std::fputs("msvcrt.dll was loaded before the test loaded it\n", stderr);
            return 3;
        }
        HMODULE crt = LoadLibraryW(L"msvcrt.dll");
        auto sort = crt ? reinterpret_cast<void(__cdecl*)(void*, size_t, size_t, int(__cdecl*)(const void*, const void*))>(
                              reinterpret_cast<void*>(GetProcAddress(crt, "qsort")))
                        : nullptr;
        if (!sort) {
            std::fputs("msvcrt.dll qsort not found\n", stderr);
            return 4;
        }
        forgeCpuTestLateCaller(sort);
        std::fputs("late done\n", stdout);
        return 0;
    }
#endif
    std::fprintf(stderr, "unknown --child mode '%s'\n", mode.c_str());
    return 1;
}

} // namespace

// The value of environment variable name, or nothing if unset.
std::optional<std::string> getEnvVar(const char* name)
{
#ifdef _WIN32
    // The process's environment, which child processes inherit, not the CRT's copy of it
    // (`_dupenv_s`): the CRT takes its copy at startup and does not see a variable set later
    // through `SetEnvironmentVariableW`, as `adoptFetchedMsvc` sets INCLUDE and LIB.
    const std::wstring wide = utf8ToUtf16(name);
    const DWORD needed = GetEnvironmentVariableW(wide.c_str(), nullptr, 0);
    if (needed == 0)
        return GetLastError() == ERROR_ENVVAR_NOT_FOUND ? std::nullopt : std::optional<std::string>(std::string());
    std::wstring value(needed, L'\0');
    value.resize(GetEnvironmentVariableW(wide.c_str(), value.data(), needed));
    return utf16ToUtf8(value);
#else
    const char* value = std::getenv(name);
    return value ? std::optional<std::string>(value) : std::nullopt;
#endif
}

// Sets environment variable name to value, or unsets it for none. On Windows both in the CRT's copy
// (`_putenv_s`), which `getenv` reads, and in the process's environment, which child processes
// inherit: `_putenv_s` unsetting a variable its copy does not have leaves the process's one set, so
// a LIB `adoptFetchedMsvc` set outlived the test that unset it.
void setEnvVar(const char* name, const std::optional<std::string>& value)
{
#ifdef _WIN32
    _putenv_s(name, value ? value->c_str() : "");
    SetEnvironmentVariableW(utf8ToUtf16(name).c_str(), value ? utf8ToUtf16(*value).c_str() : nullptr);
#else
    if (value)
        setenv(name, value->c_str(), 1);
    else
        unsetenv(name);
#endif
}

// Sets childModeEnvVar to value, or clears it when value is empty: setChildMode wraps the
// platform's own call (_putenv_s on Windows, setenv/unsetenv on POSIX) so the drift/fail tests in
// formatTests.cpp need no #ifdef of their own.
void setChildMode(const char* value)
{
#ifdef _WIN32
    _putenv_s(childModeEnvVar, value);
#else
    if (*value)
        setenv(childModeEnvVar, value, 1);
    else
        unsetenv(childModeEnvVar);
#endif
}

namespace {
// The variables that point git at a repository other than the one around the working directory, as
// `git rev-parse --local-env-vars` lists them (git 2.29.2). The tests run git init, commit and
// config in their own temporary folders; with GIT_DIR inherited, those commands wrote to the
// repository it named (2026-10-27: a mutant run moved this repository's main and wrote [user]
// name=Tester into its .git/config).
constexpr const char* gitRedirectingVariables[] = { "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CONFIG", "GIT_CONFIG_PARAMETERS",
                                                    "GIT_OBJECT_DIRECTORY", "GIT_DIR", "GIT_WORK_TREE", "GIT_IMPLICIT_WORK_TREE",
                                                    "GIT_GRAFT_FILE", "GIT_INDEX_FILE", "GIT_NO_REPLACE_OBJECTS", "GIT_REPLACE_REF_BASE",
                                                    "GIT_PREFIX", "GIT_INTERNAL_SUPER_PREFIX", "GIT_SHALLOW_FILE", "GIT_COMMON_DIR" };

// Clears gitRedirectingVariables from this process's environment, which every git the tests start
// inherits.
void isolateFromCallersRepository()
{
    for (const char* name : gitRedirectingVariables) {
#ifdef _WIN32
        _putenv_s(name, "");
#else
        unsetenv(name);
#endif
    }
}

void callersGitVariablesAreCleared()
{
#ifdef _WIN32
    _putenv_s("GIT_DIR", "C:/nowhere/.git");
    _putenv_s("GIT_WORK_TREE", "C:/nowhere");
#else
    setenv("GIT_DIR", "/nowhere/.git", 1);
    setenv("GIT_WORK_TREE", "/nowhere", 1);
#endif
    isolateFromCallersRepository();
    CHECK(!getEnvVar("GIT_DIR") && !getEnvVar("GIT_WORK_TREE"));
}
} // namespace

// Runs the test executable itself in child mode and arguments, with no stdin.
ProcessResult runSelfChild(std::vector<std::string> arguments)
{
    auto result = runProcess(testExecutablePath(), arguments, "");
    CHECK(result.has_value());
    return result ? *result : ProcessResult{};
}

// Runs `git -C directory <args...>`, checking it started and exited 0. directory: its `-C` target.
// args: the arguments after "-C directory". line: the calling test's line, for CHECK's location.
// Returns stdout.
std::string runGit(const std::string& directory, std::vector<std::string> args, int line)
{
    std::vector<std::string> full = { "-C", directory };
    full.insert(full.end(), args.begin(), args.end());
    auto result = runProcess("git", full, "");
    check(result.has_value(), "git ran", __FILE__, line);
    if (!result)
        return std::string();
    check(result->exitCode == 0, "git exit 0", __FILE__, line);
    return result->out;
}

// Stages files and commits them in the repository at directory, with no signing, the identity t@t,
// and no line-ending conversion, so a fixture's bytes are what HEAD holds. files: git add's
// arguments. message: the commit message. line: as for runGit.
void commitFiles(const std::string& directory, std::vector<std::string> files, const std::string& message, int line)
{
    std::vector<std::string> add = { "-c", "core.autocrlf=false", "add" };
    add.insert(add.end(), files.begin(), files.end());
    runGit(directory, add, line);
    runGit(directory,
           { "-c", "core.autocrlf=false", "-c", "commit.gpgsign=false", "-c", "user.email=t@t", "-c", "user.name=t",
             "commit", "-q", "-m", message },
           line);
}

// Makes directory a repository whose one commit holds files, written beforehand. Arguments as for
// commitFiles.
void makeRepository(const std::string& directory, std::vector<std::string> files, const std::string& message, int line)
{
    runGit(directory, { "-c", "core.autocrlf=false", "init", "-q" }, line);
    commitFiles(directory, std::move(files), message, line);
}

namespace {
// The path separator this platform's fixture paths join with; makeTempDir's result already ends
// with one, so a name appended to it needs no separator of its own unless it is itself a directory
// that later gets its own children.
#ifdef _WIN32
constexpr std::string_view pathSeparator = "\\";
#else
constexpr std::string_view pathSeparator = "/";
#endif
} // namespace

// A fresh, empty directory under the system temp path, unique per call (design "Tests",
// formatFile), as a UTF-8 path ending in pathSeparator.
#ifdef _WIN32
// Names are <process id>-<counter>, so a name that exists, left by an earlier run whose process had
// the same id, is skipped.
std::string makeTempDir()
{
    wchar_t base[MAX_PATH];
    DWORD length = GetTempPathW(MAX_PATH, base);
    CHECK(length != 0);
    static int counter = 0;
    std::string prefix =
        utf16ToUtf8(std::wstring_view(base, length)) + "forge-format-test-" + std::to_string(GetCurrentProcessId()) + "-";
    std::string dir;
    BOOL created = FALSE;
    do {
        dir = prefix + std::to_string(++counter) + "\\";
        created = CreateDirectoryW(utf8ToUtf16(dir).c_str(), nullptr);
    } while (!created && GetLastError() == ERROR_ALREADY_EXISTS);
    CHECK(created != 0);
    return dir;
}
#else
// mkdtemp both picks a unique name and creates the directory atomically, so unlike the Windows
// retry loop above, no separate existence check or counter is needed here.
std::string makeTempDir()
{
    const char* tmpdir = std::getenv("TMPDIR");
    std::string base = (tmpdir != nullptr && *tmpdir != '\0') ? tmpdir : "/tmp";
    std::string templatePath = base + "/forge-format-test-XXXXXX";
    std::vector<char> buffer(templatePath.begin(), templatePath.end());
    buffer.push_back('\0');
    char* dir = mkdtemp(buffer.data());
    CHECK(dir != nullptr);
    return dir != nullptr ? std::string(dir) + "/" : std::string();
}
#endif

// The non-"." ".." entries directly inside dir.
#ifdef _WIN32
std::vector<std::string> filesInDir(const std::string& dir)
{
    std::vector<std::string> names;
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW(utf8ToUtf16(dir + "*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE)
        return names;
    do {
        std::string name = utf16ToUtf8(data.cFileName);
        if (name != "." && name != "..")
            names.push_back(name);
    } while (FindNextFileW(handle, &data));
    FindClose(handle);
    return names;
}
#else
std::vector<std::string> filesInDir(const std::string& dir)
{
    std::vector<std::string> names;
    DIR* handle = opendir(dir.c_str());
    if (handle == nullptr)
        return names;
    dirent* entry;
    while ((entry = readdir(handle)) != nullptr) {
        std::string name = entry->d_name;
        if (name != "." && name != "..")
            names.push_back(name);
    }
    closedir(handle);
    return names;
}
#endif

// Deletes dir and everything under it: the fixtures and git repositories the tests created. dir:
// ends with pathSeparator.
#ifdef _WIN32
// A read-only file (git writes its object files read-only) is made writable first; a directory link
// is removed, not followed.
void removeAll(const std::string& dir)
{
    for (const std::string& name : filesInDir(dir)) {
        std::string path = dir + name;
        std::wstring widePath = utf8ToUtf16(path);
        DWORD attributes = GetFileAttributesW(widePath.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
                RemoveDirectoryW(widePath.c_str());
            else
                removeAll(path + "\\");
            continue;
        }
        SetFileAttributesW(widePath.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(widePath.c_str());
    }
    RemoveDirectoryW(utf8ToUtf16(dir).c_str());
}
#else
// POSIX needs write permission on the containing directory to delete an entry, not write permission
// on the entry itself, so (unlike Windows) a read-only fixture file needs no special handling here.
void removeAll(const std::string& dir)
{
    std::error_code error;
    std::filesystem::remove_all(dir, error);
}
#endif

// Creates or overwrites path with bytes exactly: fixture setup, not the atomic-write path under
// test.
#ifdef _WIN32
void writeFixture(const std::string& path, std::string_view bytes)
{
    HANDLE handle =
        CreateFileW(utf8ToUtf16(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(handle != INVALID_HANDLE_VALUE);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
}
#else
void writeFixture(const std::string& path, std::string_view bytes)
{
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    if (fd < 0)
        return;
    ssize_t written = write(fd, bytes.data(), bytes.size());
    CHECK(written == static_cast<ssize_t>(bytes.size()));
    close(fd);
}
#endif

std::string testCompiler(std::string_view name)
{
    // Removed when the run ends.
    static const struct Llvm {
        std::string root = slashes(makeTempDir());
        Llvm()
        {
            std::error_code error;
            std::filesystem::create_directories(pathFromUtf8(root + "lib/clang/23/include"), error);
            std::filesystem::create_directories(pathFromUtf8(root + "bin"), error);
            std::filesystem::create_directories(pathFromUtf8(root + "sysroot"), error);
            for (std::string_view file : { "clang", "clang++", "clang-cl" })
                writeFixture(root + "bin/" + std::string(file) + ".exe", "");
        }
        ~Llvm() { removeAll(root); }
    } llvm;
    return llvm.root + "bin/" + std::string(name) + ".exe";
}

std::string testSysroot()
{
    const std::string clang = testCompiler("clang");
    return clang.substr(0, clang.rfind("bin/")) + "sysroot";
}

std::string fakeCompiler(const std::string& directory, std::string_view name)
{
#ifdef _WIN32
    const std::string path = joinPath(directory, std::string(name) + ".exe");
#else
    const std::string path = joinPath(directory, name);
#endif
    std::error_code error;
    std::filesystem::create_directories(pathFromUtf8(directory), error);
    // A copy, not a link: the fake finds its configuration by its own path, which a link resolves
    // to this binary's.
    CHECK(std::filesystem::copy_file(pathFromUtf8(testExecutablePath()), pathFromUtf8(path), std::filesystem::copy_options::overwrite_existing, error));
    std::filesystem::permissions(pathFromUtf8(path), std::filesystem::perms::owner_all, std::filesystem::perm_options::add, error);
    return path;
}

// Creates a subdirectory under a makeTempDir directory, for a test fixture that needs one.
#ifdef _WIN32
void makeDirectory(const std::string& path)
{
    CHECK(CreateDirectoryW(utf8ToUtf16(path).c_str(), nullptr) != 0);
}
#else
void makeDirectory(const std::string& path)
{
    CHECK(mkdir(path.c_str(), 0755) == 0);
}
#endif

namespace {
// removeAll deletes a tree holding a subdirectory and a read-only file, as a git repository does.
void removeAllDeletesSubdirectoriesAndReadOnlyFiles()
{
    std::string dir = makeTempDir();
    std::string objects = dir + "objects" + std::string(pathSeparator);
#ifdef _WIN32
    CHECK(CreateDirectoryW(utf8ToUtf16(objects).c_str(), nullptr) != 0);
#else
    CHECK(mkdir(objects.c_str(), 0755) == 0);
#endif
    writeFixture(objects + "blob", "x");
#ifdef _WIN32
    CHECK(SetFileAttributesW(utf8ToUtf16(objects + "blob").c_str(), FILE_ATTRIBUTE_READONLY) != 0);
#else
    CHECK(chmod((objects + "blob").c_str(), 0444) == 0);
#endif
    removeAll(dir);
#ifdef _WIN32
    CHECK(GetFileAttributesW(utf8ToUtf16(dir).c_str()) == INVALID_FILE_ATTRIBUTES);
#else
    struct stat info{};
    CHECK(stat(dir.c_str(), &info) != 0);
#endif
}

// makeTempDir skips names that already exist, as an earlier run with the same process id leaves
// (Windows only: POSIX's makeTempDir uses mkdtemp, which needs no such retry).
#ifdef _WIN32
void makeTempDirSkipsNamesThatExist()
{
    std::string first = makeTempDir();
    std::size_t dash = first.find_last_of('-');
    int counter = std::stoi(first.substr(dash + 1));
    std::string takenA = first.substr(0, dash + 1) + std::to_string(counter + 1) + "\\";
    std::string takenB = first.substr(0, dash + 1) + std::to_string(counter + 2) + "\\";
    CHECK(CreateDirectoryW(utf8ToUtf16(takenA).c_str(), nullptr) != 0);
    CHECK(CreateDirectoryW(utf8ToUtf16(takenB).c_str(), nullptr) != 0);
    std::string next = makeTempDir(); // its own check fails if every name it tries exists
    CHECK(next != takenA && next != takenB);
    for (const std::string& made : { first, takenA, takenB, next })
        removeAll(made);
}
#endif
} // namespace

// Every test, in order, shared by wmain (Windows) and main (POSIX) so the list of calls (and any
// future addition to it) exists once. Returns the process exit code: 1 if any check failed.
// With slots removed, a run stores every unit and the next takes each from the cache, with the same
// stdout and exit code and a summary saying all units came from it. A run that adds keyed (a keyed
// option, with its value if it takes one; none when empty) first stores every unit under it, and
// the run without it takes none from those slots. After a line is appended to header, exactly the
// includers are parsed again, and the output is that of a run with no cache; header is then
// restored.
void checkResultCache(int (*command)(std::span<const std::string_view>, Sink, Sink), std::vector<std::string_view> args,
                      std::vector<std::string_view> keyed, const std::filesystem::path& slots, const std::filesystem::path& header,
                      const std::set<std::string>& includers, std::size_t units, const std::function<void(bool, const char*)>& check)
{
    const auto once = [&] {
        Result result;
        result.code = command(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString });
        return result;
    };
    // Whether each unit's progress line ("[i/n] file ...") says it came from the cache, by file.
    const auto fromCache = [](const std::string& err) {
        std::map<std::string, bool> byFile;
        for (std::string_view line : splitLines(err)) {
            const std::size_t open = line.find(": [");
            const std::size_t close = open == std::string_view::npos ? open : line.find("] ", open);
            if (close == std::string_view::npos)
                continue;
            const std::string_view rest = line.substr(close + 2);
            byFile[std::string(rest.substr(0, rest.find(" (")))] = rest.ends_with(" (from the cache)");
        }
        return byFile;
    };
    const auto summary = [&](std::size_t cached) {
        return std::to_string(units) + " unit" + (units == 1 ? "" : "s") + " (" + std::to_string(cached) + " from the cache)";
    };
    std::error_code ec;
    std::filesystem::remove_all(slots, ec);
    if (!keyed.empty()) {
        std::vector<std::string_view> withKeyed = args;
        withKeyed.insert(withKeyed.end(), keyed.begin(), keyed.end());
        std::string ignored;
        command(withKeyed, Sink{ &ignored, writeString }, Sink{ &ignored, writeString });
    }
    const Result cold = once();
    const Result warm = once();
    check(cold.err.find(summary(0)) != std::string::npos,
          "a run with no slots, or slots stored under another keyed option, takes no unit from the cache");
    check(warm.code == cold.code && warm.out == cold.out, "a run from the cache prints what one with none does");
    check(warm.err.find(summary(units)) != std::string::npos, "the next run takes every unit from the cache");
    const std::map<std::string, bool> warmUnits = fromCache(warm.err);
    check(warmUnits.size() >= units && std::all_of(warmUnits.begin(), warmUnits.end(), [](const auto& unit) { return unit.second; }),
          "the progress line of each unit says it came from the cache");

    const std::string original = readFile(pathToUtf8(header)).value_or(std::string());
    std::ofstream(header, std::ios::binary | std::ios::app) << "\n// edited\n";
    const Result edited = once();
    const std::map<std::string, bool> editedUnits = fromCache(edited.err);
    bool exact = editedUnits.size() == warmUnits.size();
    for (const auto& [file, cached] : editedUnits)
        exact = exact && cached == !includers.contains(file);
    check(exact, "after a header edit, exactly the units that include it are parsed again");
    std::filesystem::remove_all(slots, ec);
    const Result fresh = once();
    check(fresh.code == edited.code && fresh.out == edited.out, "a run with some units from the cache prints what one with none does");
    std::ofstream(header, std::ios::binary | std::ios::trunc) << original;
}

int runAllTests()
{
    isolateFromCallersRepository();
    callersGitVariablesAreCleared();
    helpPrintsUsageToStdoutAndSucceeds();
    helpStylingChangesOnlyPresentation();
    versionReportsEmbeddedBuildWithoutHelpStyling();
    noArgumentsPrintsUsageToStderrAndFails();
    unknownCommandIsNamedAndFails();
    helpOptionsListsSharedAndRetiredNames();
    retiredOptionsNameTheirReplacement();
    runHardwareTests();
    runCpuTests();
    memoryHelpValidationAndNativeBoundaryHonorSinks();
#ifdef _WIN32
    nativeMemoryDispatchAndLiteralUnicodeTarget();
    windowLooksUpNoHeapSchemaAfterTheTargetExits();
    windowFoldsTheMovedReallocationsOfAFirstLaunch();
    windowStartsAtTheTargetEntryPoint();
    windowRefusesDotNetAssemblies();
#endif
    argumentsArriveExactly();
    stdinComesBackIntact();
    floodChildFinishesWithBothOutputsComplete();
    stderrIsKeptSeparateFromStdout();
    exitCodeIsPassedThrough();
    nonexistentProgramIsANamedError();
    parseToolVersionExtractsXDotYDotZ();
    parseToolVersionOnTextWithNoVersionIsEmpty();
    selectClangFormatChoosesFirstMatchAfterNonMatch();
    selectClangFormatErrorListsCandidates();
    selectClangFormatErrorForNone();
    toolchainDirectoryIsThePinnedLlvmUnderTheCacheRoot();
#ifdef _WIN32
    msvcSysrootIsThePinnedToolsetUnderTheCacheRoot();
#endif
    findsPinnedClangFormatOnThisMachine();
    lfRoundTrips();
    crlfDecodesToLfAndRoundTrips();
    mixedDecodesToLfAndIsWrittenAsLf();
    loneCrSurvivesBothWays();
    crCrLfDecodesToLoneCrThenLf();
    bomRemovedThenRestored();
    bomNotAtStartIsOrdinaryText();
    continuationByteWhereLeadExpectedGivesLineAndByte();
    invalidLeadBytesAreRejected();
    sequenceCutShortByNonContinuationByteIsRejected();
    sequenceCutShortByEndIsRejected();
    overlongEncodingsAreRejected();
    surrogateIsRejected();
    aboveMaxCodePointIsRejected();
    validMultiByteTextIsAccepted();
    emptyInputDecodesToEmptyLf();
    lineCommentInsideStringLiteralIsNotAComment();
    lineCommentInsideCharLiteralIsNotAComment();
    blockCommentStartInsideStringLiteralIsNotAComment();
    blockCommentStartInsideCharLiteralIsNotAComment();
    quoteCharLiteralBeforeLineCommentIsRecognized();
    backslashStringLiteralBeforeLineCommentIsRecognized();
    escapedQuoteInsideStringDoesNotEndLiteral();
    encodingPrefixesDoNotChangeStringLexing();
    encodingPrefixesDoNotChangeCharLexing();
    digitSeparatorBeforeDigitIsNotACharLiteral();
    digitSeparatorBeforeLetterIsNotACharLiteral();
    rawStringWithCustomDelimiterProtectsCloseParenQuoteAndCommentMarkers();
    rawStringSpanningLinesIsOneLiteral();
    identifierEndingInRIsNotARawStringPrefix();
    blockCommentSpanningLinesIgnoresLineCommentMarker();
    lineCommentIgnoresBlockCommentMarkers();
    backslashNewlineContinuesLineComment();
    unterminatedBlockCommentIsANamedError();
    unterminatedRawStringIsANamedError();
    rawStringDelimiterWithASpaceIsANamedError();
    emptyInputHasNoComments();
    realBlockComment();
    realLineComments();
    realFormulaComment();
    lineRunSplitsWhenMarkerChanges();
    lineRunSplitsWhenIndentationChanges();
    trailingLineCommentIsExcludedFromUnits();
    trailingBlockCommentIsExcludedFromUnits();
    blockCommentWithCodeAfterCloseIsExcludedFromUnits();
    backslashContinuedLineCommentIsExcludedAndEndsARun();
    oneLineBlockIsASingleUnit();
    blockClosingOnItsOwnLineHasNoEmptyTrailingContentLine();
    blockClosingOnTheLastTextLineKeepsThatLinesText();
    openerIsStarStarForDoubleStarOpener();
    openerIsStarForTripleStarOpener();
    lineRunParagraphsSplitAtEmptyCommentLine();
    blockParagraphsSplitAtEmptyContinuationLine();
    indentedByTwoColumnsIsProtected();
    indentedByOnlyOneColumnIsNotProtected();
    twoRunsOfDoubleSpacesAreProtectedAsTable();
    paragraphIndentedPastTheCommentsTextIsProtected();
    oneAlignedGapIsProtectedAsTable();
    doubleSpaceAfterASentenceIsNotATable();
    bannerProtectsATenCharRuler();
    codeProtectsALineEndingInSemicolon();
    numberedProtectsADigitDotItem();
    introProtectsAColonBeforeABulletList();
    bulletProtectsADashItem();
    urlProtectsAnHttpLink();
    labelWordOnFirstLineDoesNotProtect();
    labelWordOnLaterLineProtects();
    directiveLineProtectsEveryParagraphInTheUnit();
    mixedContinuationPrefixProtectsEveryParagraphInTheUnit();
    hardBreakNeedsAnEarlyLineThatEndsASentence();
    closingTailDoesNotWidenTheWidestLine();
    realHardBreakAfterIndependentSentence();
    realHardBreakAfterFormulaColon();
    realDoxygenParamBlockIsProtected();
    doxygenProtectsAParamTag();
    realNotationTableIsProtected();
    identicalTextsHaveNoChangedLines();
    emptyBaseAgainstTrailingNewlineGivesOneRangeCoveringEveryLine();
    emptyBaseAgainstNoTrailingNewlineGivesOneRangeCoveringEveryLine();
    bothEmptyHaveNoChangedLines();
    finalNewlineAddedOrRemovedChangesNoLine();
    insertionGivesARangeOnlyOnTheInsertedLine();
    deletionOnlyGivesNoRange();
    replacementGivesARangeOnTheReplacedLine();
    twoSeparatedHunksGiveTwoRanges();
    unequalInsertionAndDeletionAtTheSameSpotGiveOneRange();
    changedLinesMatchesADynamicProgrammingLcsReferenceOnRandomInputs();
    changedLinesOnLargeDisjointTextsUsesLinearSpaceAndReportsItsTime();
    lineRunJoinsIntoFewerLines();
    starBlockContinuationLineKeepsStarPrefix();
    unprefixedBlockContinuationLineKeepsPlainPrefix();
    paragraphOnBlocksFirstLineUsesOpenerThenContinuationPrefix();
    hardBreakIsKept();
    wordLongerThanWidthIsAloneOnItsLine();
    closingTailForcesLastWordToNewLine();
    alignedCommentTablesAreLeftAsWritten();
    indentedBlocksAreNeitherFilledNorBroken();
    protectedParagraphIsUntouched();
    codeOutsideCommentsIsUntouched();
    tabInPrefixIsCopiedAsTab();
    idempotenceOnRealFixtures();
    reflowsRealBlockComment();
    reflowsRealLineComments();
    reflowsRealKeepsBreakAfterDistinctSentence();
    continuationPrefixSurvivesASecondPass();
    reflowRangeTouchingOnlyTheSecondParagraphsLastLineReflowsOnlyIt();
    reflowWithEmptyRangesChangesNothing();
    formatAllWithPathsGivesItsError();
    nonCppPathIsRejectedBeforeAnythingIsFormatted();
    formatAllOutsideGitRepositoryGivesTheGitError();
    topHelpIsAnIndexAndCommandHelpsCarryTheContract();
    formatPathsFormatsNamedFilesInArgumentOrderAndSecondRunPrintsNothing();
    styleForRootNamesTheRepositoryFileOrTheBuiltInStyle();
    everyFormUsesTheRepositoryClangFormat();
    allFormatsTrackedCppFilesOnlyLeavingUntrackedCppAndTrackedTxtUntouched();
    formatWithNoArgumentsFormatsChangedLinesAndUntrackedFilesThenPrintsNothingOnASecondRun();
    formatWithNoArgumentsOnACleanTreeGivesTheNoFilesMessage();
    formatWithNoArgumentsOutsideARepositoryGivesTheGitError();
    formatChangedWithPathsScopesDiffToNamedFilesAndLeavesOtherFilesUntouched();
    formatChangedWithPathsIgnoresUnrelatedConflictAndFailsOnNamedConflict();
    listChangedFilesFindsExactlyTheExpectedTargetsInOrderWithTheirBases();
    unmergedFileGivesTheNamedError();
    removeAllDeletesSubdirectoriesAndReadOnlyFiles();
#ifdef _WIN32
    makeTempDirSkipsNamesThatExist(); // POSIX's makeTempDir uses mkdtemp, which needs no such retry
#endif

    spellWordListSkipsHeaderCommentsAndBlanks();
    {
        Dictionary dictionary; // SCOWL's list loads once; each test sets its own added words
        addWordList(std::string_view(englishWordsText, englishWordsSize), dictionary.listed);
        spellListedWordsAndTheirListedFormsAreKnown(dictionary);
        spellListedStemsGetNoRuleFormsEvenWhenAdded(dictionary);
        spellAddedStemsGetTheRegularForms(dictionary);
        spellPrefixedWordsNeedTheListOrTheAddedWords(dictionary);
        spellReportsCommentWordsWithLinesAndCodePointColumns(dictionary);
        spellSkipsCodeChunks(dictionary);
        spellHandlesApostrophesHyphensCapitalsAndIdentifiers(dictionary);
        spellKnowsAnIdentifierPartWrittenAlone(dictionary);
    }
    spellCommandReportsUnknownWordsAndPassesCleanFiles();
    spellFilesReportsOnlyLinesThatDifferFromTheBase();
    spellFilesKnowsIdentifiersFromLaterFiles();
    spellArgumentsFollowFormats();
    spellChangedWithPathsScopesChecksToModifiedLinesOfNamedFiles();
    runClaimsTests();
    runBoundsTests();
    runCacheTests();

    readPeChecksItsOwnMagicAndSignature();
    inspectPeFixturesMatchTheirExpectedJson();
    inspectResolvesADependencyOnlyBesideTheImporterIgnoringCase();
    guardedBufferCrashesOnAReadPastTheEnd();
    inspectEveryTruncationOfEachPeFixtureGivesTheFullReportOrANamedError();
    inspectRejectsUnsupportedPeByName();
    inspectRejectsAnExportTableCountThatWouldOverAllocate();
    lookupTableEntryPastTheTruncatedFileIsANamedErrorNotACrash();
    inspectElfFixturesMatchTheirExpectedJson();
    elfResolvesThroughRunpathAndIgnoresRpathWhenBothArePresent();
    inspectEveryTruncationOfEachElfFixtureGivesTheFullReportOrANamedError();
    elfRejectsUnsupportedFilesByName();
    elfDoesNotExportAHiddenSymbol();
    elfExportsAGnuUniqueSymbol();
    elfIgnoresTheVersionSymbolsHiddenBit();
    elfStaticBinaryHasNoDynamicSection();
#ifndef _WIN32
    testsBinaryNeedsOnlyGlibc();
#endif
    inspectCommandSkipsReportsAndCountsErrors();
    inspectSortsFilesByTheirFullReportPathNotPerDirectoryLevel();
#ifndef _WIN32
    inspectRejectsAFileNameThatIsNotValidUtf8();
#endif
    runSeekTests();
    runPsTests();
    runLocksTests();
    runInspectTests();
    runJsonTests();
    runPlanTests();
    runDepsTests();
    runDuTests();
    runSortTests();
    runCleanTests();
    runPackTests();
    runEvalTests();
    runShrinkTests();
    runSourceTests();
    runParseTests();
    runMatchTests();
    runShakeTests();
    runWatchTests();
    runBenchTests();
    runGrepTests();
    runLlvmCommandTests("tidy");
    runLlvmCommandTests("opt");
    runLayoutCommandTests();
    runTraitsCommandTests();
    failures += runBloatTests();
    failures += runBuildtimeTests();
    failures += runOdrTests();
    failures += runHeadersTests();
    failures += runTrapsTests();
    failures += runTableTests();
    failures += runRunTests();
    failures += runFileTests();
    failures += runLinesTests();
    inspectReadsPeAndElfInOneRun();
    inspectHelpAndMissingPaths();
    inspectJsonEscapesAndWritesAnEmptyList();
    mapFileGivesTheBytesAndEmptyAndMissingFiles();

    // findToolCandidates + selectTool, once, shared by every test below that needs the real pinned
    // clang-format (design "Tests").
    {
        auto candidates = findToolCandidates("clang-format");
        auto selected = selectTool("clang-format", candidates);
        CHECK(selected.has_value());
        std::string sharedClangFormat = selected.value_or(std::string());
        clangFormatChangesAreApplied(sharedClangFormat);
        reflowAppliesAfterClangFormat(sharedClangFormat);
        textNeedingASecondPassSettles(sharedClangFormat);
        formatStyleKeepsBlockCommentContinuationAligned(sharedClangFormat);
        formatStyleKeepsLineCommentPrefixAsWritten(sharedClangFormat);
        formatStyleAddsNoNamespaceEndComment(sharedClangFormat);
        driftGivesNonConvergenceError();
        failGivesTheClangFormatErrorWithItsStderr();
        formatTextWithBaseEqualToCurrentReturnsCurrentWithoutRunningClangFormat(sharedClangFormat);
        formatTextFormatsOnlyAnInsertedMisformattedLine(sharedClangFormat);
        formatTextReflowsOnlyTheParagraphContainingAnEditedLine(sharedClangFormat);
        formatTextOnADeletionOnlyEditReturnsCurrentUnchanged(sharedClangFormat);
        formatTextRecomputesRangesAfterClangFormatShiftsLines(sharedClangFormat);
        formatTextLeavesAnUnchangedParagraphAloneWhenClangFormatRemovesLinesBeforeIt(sharedClangFormat);
        commentsWrapAtTheRepositoryColumnLimit(sharedClangFormat);
#ifdef _WIN32
        formatTextWithMoreRangesThanFitOnACommandLineGivesANamedErrorWithNoCrash(sharedClangFormat);
#endif
        crlfFileWithBomComesBackFormattedWithCrlfAndTheMark(sharedClangFormat);
        secondFormatFileReturnsFalseAndLeavesTheFileUnchanged(sharedClangFormat);
        invalidUtf8FileGivesTheDecodeErrorAndIsUntouched(sharedClangFormat);
#ifdef _WIN32
        lockedFileGivesAWriteOrReadErrorAndLeavesNoTempFile(sharedClangFormat);
#else
        unwritableDirectoryGivesAWriteErrorAndLeavesNoTempFile(sharedClangFormat);
#endif
        formatFileWithACrlfHeadVersionChangesOnlyTheEditedLine(sharedClangFormat);
        oneWorkerAndEightWorkersProduceByteIdenticalResults(sharedClangFormat);
        oneInvalidUtf8FileGivesItsErrorWhileOthersStillFormat(sharedClangFormat);
    }
    compileCommandsAreReadFromTheArgumentsForm();
    compileCommandsRejectWhatTheyCannotRead();
    unitFlagsAddWhatEachCommandNeeds();
    irArgumentsForAClStyleCompiler();
    irArgumentsForAGccStyleCompiler();
    irArgumentsDecideTheStyleFromTheCompilerName();
    pinnedClangsGiveEachCommandItsOwnDriver();
    blockOrderValueNumbersAndConstantsDoNotChangeTokens();
    aReversedComparisonIsADifferentToken();
    lifetimeMarkersAreNotTokens();
    codeReachedOnlyByUnwindingIsNotRead();
    aDirectCallKeepsItsLinkageNameAndAnIndirectOneDoesNot();
    onlyTheUnitsOwnFunctionsAreRead();
    aWindowsPathMatchesWhateverItsCaseAndSeparators();
    foreignInlinedCodeIsOneTokenPerCallSiteAndOwnInlinedCodeStaysExpanded();
    malformedIrIsANamedError();
    aMetadataIntegerIsItsWholeField();
    aDefinitionsSubprogramIsItsAttachmentNotItsName();
    aRenamedFunctionHasTheSameTokensAndTheCacheFollowsItsFiles();
    aHeaderThatShadowsAnIncludedOneIsACacheMissForSimilar();
    repeatsOfAKnownSequenceAreTheLeftMaximalOnes();
    repeatsMatchABruteForceReferenceOnRandomSequences();
    runSimilarTests();
    jsonNumbersAreParsedExactlyAndWithinTheirRanges();
    jsonNumbersRejectMalformedSyntaxAndDoubleRangeErrors();
    jsonNumberConversionsIgnoreTheNumericLocale();
    jsonFixedNumbersKeepTheirPrintfFormatting();
    jsonWriterEscapesAStringTheWayRfc8259Does();
    jsonWriterSeparatesAndNestsWithoutWhitespace();
    jsonWriterWritesNumbersInTheFormTheCallerChooses();
    jsonWriterRejectsMisuseByName();
    runKeysTests();
    if (failures != 0) {
        std::fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    std::fprintf(stderr, "%d checks passed, %d tests skipped\n", checks, skips);
    return 0;
}

#ifdef _WIN32
// wmain rather than main: a "--child" run must recover the exact bytes of its own arguments (the
// non-ASCII UTF-8 case in argumentsArriveExactly), which narrow argv cannot do because the CRT
// builds it through the ANSI code page, not UTF-8.
int wmain(int argc, wchar_t** argv)
{
    // Binary mode: the flood and stdin-round-trip child modes must not have "\n" become "\r\n".
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    startingEnvironment(); // before adoptFetchedMsvc, as forge's own wmain reads it
    adoptFetchedMsvc();

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i)
        args.push_back(utf16ToUtf8(argv[i]));
    if (!args.empty() && args[0] == "--child")
        return runChildMode(args);
    if (args == std::vector<std::string>{ "--seek" }) return runSeekTests();
    if (args == std::vector<std::string>{ "--claims" }) return runClaimsTests();
    if (args == std::vector<std::string>{ "--bounds" }) return runBoundsTests();
    if (args == std::vector<std::string>{ "--cache" }) return runCacheTests();
    if (args == std::vector<std::string>{ "--ps" }) return runPsTests();
    if (args == std::vector<std::string>{ "--locks" }) return runLocksTests();
    if (args == std::vector<std::string>{ "--inspect" }) return runInspectTests();
    if (args == std::vector<std::string>{ "--hardware" }) return runHardwareTests();
    if (args == std::vector<std::string>{ "--cpu" }) return runCpuTests();
    if (args == std::vector<std::string>{ "--json" }) return runJsonTests();
    if (args == std::vector<std::string>{ "--plan" }) return runPlanTests();
    if (args == std::vector<std::string>{ "--deps" }) return runDepsTests();
    if (args == std::vector<std::string>{ "--du" }) return runDuTests();
    if (args == std::vector<std::string>{ "--sort" }) return runSortTests();
    if (args == std::vector<std::string>{ "--clean" }) return runCleanTests();
    if (args == std::vector<std::string>{ "--pack" }) return runPackTests();
    if (args == std::vector<std::string>{ "--eval" }) return runEvalTests();
    if (args == std::vector<std::string>{ "--shrink" }) return runShrinkTests();
    if (args == std::vector<std::string>{ "--shake" }) return runShakeTests();
    if (args == std::vector<std::string>{ "--watch" }) return runWatchTests();
    if (args == std::vector<std::string>{ "--bench" }) return runBenchTests();
    if (args == std::vector<std::string>{ "--grep" }) return runGrepTests();
    if (args == std::vector<std::string>{ "--similar" }) return runSimilarTests();
    if (args == std::vector<std::string>{ "--source" }) return runSourceTests();
    if (args == std::vector<std::string>{ "--parse" }) return runParseTests();
    if (args == std::vector<std::string>{ "--match" }) return runMatchTests();
    if (args == std::vector<std::string>{ "--keys" }) return runKeysTests();
    if (args == std::vector<std::string>{ "--tidy" }) return runLlvmCommandTests("tidy");
    if (args == std::vector<std::string>{ "--opt" }) return runLlvmCommandTests("opt");
    if (args == std::vector<std::string>{ "--layout" }) return runLayoutCommandTests();
    if (args == std::vector<std::string>{ "--traits" }) return runTraitsCommandTests();
    if (args == std::vector<std::string>{ "--bloat" }) return runBloatTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--buildtime" }) return runBuildtimeTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--odr" }) return runOdrTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--headers" }) return runHeadersTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--traps" }) return runTrapsTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--table" }) return runTableTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--run" }) return runRunTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--file" }) return runFileTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--lines" }) return runLinesTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--seek-benchmark" }) return benchmarkSeek();
    if (auto childMode = getEnvVar(childModeEnvVar)) {
        args.insert(args.begin(), { "--child", *childMode });
        return runChildMode(args);
    }
    return runAllTests();
}
#else
// Linux argv is already UTF-8 bytes, so no conversion is needed here as wmain's is on Windows.
int main(int argc, char** argv)
{
    std::signal(SIGPIPE, SIG_IGN); // as forge's own main does; see its comment for why
    startingEnvironment();         // before any test changes the environment
    std::vector<std::string> args(argv + 1, argv + argc);
    if (!args.empty() && args[0] == "--child")
        return runChildMode(args);
    if (args == std::vector<std::string>{ "--seek" }) return runSeekTests();
    if (args == std::vector<std::string>{ "--claims" }) return runClaimsTests();
    if (args == std::vector<std::string>{ "--bounds" }) return runBoundsTests();
    if (args == std::vector<std::string>{ "--cache" }) return runCacheTests();
    if (args == std::vector<std::string>{ "--ps" }) return runPsTests();
    if (args == std::vector<std::string>{ "--locks" }) return runLocksTests();
    if (args == std::vector<std::string>{ "--inspect" }) return runInspectTests();
    if (args == std::vector<std::string>{ "--hardware" }) return runHardwareTests();
    if (args == std::vector<std::string>{ "--cpu" }) return runCpuTests();
    if (args == std::vector<std::string>{ "--json" }) return runJsonTests();
    if (args == std::vector<std::string>{ "--plan" }) return runPlanTests();
    if (args == std::vector<std::string>{ "--deps" }) return runDepsTests();
    if (args == std::vector<std::string>{ "--du" }) return runDuTests();
    if (args == std::vector<std::string>{ "--sort" }) return runSortTests();
    if (args == std::vector<std::string>{ "--clean" }) return runCleanTests();
    if (args == std::vector<std::string>{ "--pack" }) return runPackTests();
    if (args == std::vector<std::string>{ "--eval" }) return runEvalTests();
    if (args == std::vector<std::string>{ "--shrink" }) return runShrinkTests();
    if (args == std::vector<std::string>{ "--shake" }) return runShakeTests();
    if (args == std::vector<std::string>{ "--watch" }) return runWatchTests();
    if (args == std::vector<std::string>{ "--bench" }) return runBenchTests();
    if (args == std::vector<std::string>{ "--grep" }) return runGrepTests();
    if (args == std::vector<std::string>{ "--similar" }) return runSimilarTests();
    if (args == std::vector<std::string>{ "--source" }) return runSourceTests();
    if (args == std::vector<std::string>{ "--parse" }) return runParseTests();
    if (args == std::vector<std::string>{ "--match" }) return runMatchTests();
    if (args == std::vector<std::string>{ "--keys" }) return runKeysTests();
    if (args == std::vector<std::string>{ "--tidy" }) return runLlvmCommandTests("tidy");
    if (args == std::vector<std::string>{ "--opt" }) return runLlvmCommandTests("opt");
    if (args == std::vector<std::string>{ "--layout" }) return runLayoutCommandTests();
    if (args == std::vector<std::string>{ "--traits" }) return runTraitsCommandTests();
    if (args == std::vector<std::string>{ "--bloat" }) return runBloatTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--buildtime" }) return runBuildtimeTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--odr" }) return runOdrTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--headers" }) return runHeadersTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--traps" }) return runTrapsTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--table" }) return runTableTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--run" }) return runRunTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--file" }) return runFileTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--lines" }) return runLinesTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--seek-benchmark" }) return benchmarkSeek();
    if (auto childMode = getEnvVar(childModeEnvVar)) {
        args.insert(args.begin(), { "--child", *childMode });
        return runChildMode(args);
    }
    return runAllTests();
}
#endif
