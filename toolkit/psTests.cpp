// Tests of ps.cpp, run by tests.cpp.
#include "tests.h"

namespace {
PsSnapshot makePsTestSnapshot(std::uint64_t timeShiftNs = 0)
{
    PsSnapshot snap;
    snap.capturedAtUnixMs = 1795555200000LL + static_cast<std::int64_t>(timeShiftNs / 1000000ULL);
    snap.logicalProcessors = 4;
    snap.systemMemoryBytes = 8ULL * 1024 * 1024 * 1024;
    snap.availableMemoryBytes = 2ULL * 1024 * 1024 * 1024;
    snap.systemIdleNs = 10'000'000'000ULL;
    snap.systemKernelNs = 12'000'000'000ULL;
    snap.systemUserNs = 3'000'000'000ULL;

    auto mk = [&](std::uint32_t pid, std::uint32_t ppid, const char* name, std::uint64_t createTime) {
        PsProcess p;
        p.pid = pid;
        p.ppid = ppid;
        p.name = name;
        p.createTime = createTime;
        p.startUnixMs = createTime >= 116444736000000000ULL
                            ? static_cast<std::int64_t>((createTime - 116444736000000000ULL) / 10000ULL)
                            : 0;
        p.sessionId = 1;
        p.basePriority = 8;
        p.threads = 2;
        p.handles = 50;
        return p;
    };

    const std::uint64_t baseFt = 134138200000000000ULL;
    // PID 0 Idle
    {
        PsProcess p = mk(0, 0, "System Idle Process", 0);
        p.accessDenied = true;
        p.sessionId = 0;
        snap.processes.push_back(std::move(p));
    }
    // PID 4 System (accessDenied)
    {
        PsProcess p = mk(4, 0, "System", baseFt);
        p.accessDenied = true;
        p.sessionId = 0;
        p.threads = 120;
        p.handles = 2400;
        p.workingSetBytes = 4096 * 100;
        snap.processes.push_back(std::move(p));
    }
    // PID 100 explorer.exe (grandparent of forge)
    {
        PsProcess p = mk(100, 4, "explorer.exe", baseFt + 1000);
        p.exe = "C:\\Windows\\explorer.exe";
        p.commandLine = "C:\\Windows\\explorer.exe";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 40ULL * 1024 * 1024;
        p.commitBytes = 60ULL * 1024 * 1024;
        p.threads = 20;
        p.handles = 500;
        snap.processes.push_back(std::move(p));
    }
    // PID 200 pwsh.exe (parent of forge)
    {
        PsProcess p = mk(200, 100, "pwsh.exe", baseFt + 2000);
        p.exe = "C:\\Program Files\\PowerShell\\7\\pwsh.exe";
        p.commandLine = "pwsh.exe -NoLogo";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 50ULL * 1024 * 1024;
        p.commitBytes = 70ULL * 1024 * 1024;
        p.threads = 8;
        p.handles = 200;
        snap.processes.push_back(std::move(p));
    }
    // PID 300 forge.exe (selfPid)
    {
        PsProcess p = mk(300, 200, "forge.exe", baseFt + 3000);
        p.exe = "C:\\Users\\USER\\Devel\\Forge\\toolkit\\build\\forge.exe";
        p.commandLine = "forge ps";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 5ULL * 1024 * 1024;
        p.commitBytes = 6ULL * 1024 * 1024;
        p.threads = 1;
        p.handles = 40;
        snap.processes.push_back(std::move(p));
    }
    // PID 400 node.exe (sibling of forge, listens on 3000 and udp 5353)
    {
        PsProcess p = mk(400, 200, "node.exe", baseFt + 4000);
        p.exe = "C:\\serverDir\\node.exe";
        p.commandLine = "node server.js --port 3000";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 80ULL * 1024 * 1024;
        p.commitBytes = 90ULL * 1024 * 1024;
        p.cpuKernelNs = 100'000'000ULL;
        p.cpuUserNs = 400'000'000ULL;
        p.ioReadBytes = 1000;
        p.ioWriteBytes = 500;
        p.threads = 11;
        p.handles = 312;
        p.ports.push_back(PsPort{ "tcp4", "listen", "127.0.0.1", 3000 });
        p.ports.push_back(PsPort{ "udp4", "bound", "0.0.0.0", 5353 });
        p.establishedTcpCount = 12;
        snap.processes.push_back(std::move(p));
    }
    // PID 401 worker.exe (child of node, suspended, highest memory & IO)
    {
        PsProcess p = mk(401, 400, "worker.exe", baseFt + 5000);
        p.state = "suspended";
        p.exe = "C:\\serverDir\\worker.exe";
        p.commandLine = "worker.exe --batch";
        p.user = "HOST\\svc";
        p.elevated = true;
        p.integrity = "high";
        p.priorityClass = "below_normal";
        p.privateWorkingSetBytes = 200ULL * 1024 * 1024;
        p.commitBytes = 250ULL * 1024 * 1024;
        p.ioReadBytes = 500'000;
        p.ioWriteBytes = 100'000;
        p.threads = 4;
        p.handles = 80;
        snap.processes.push_back(std::move(p));
    }
    // PID 500 orphan.exe (ppid=400, but created BEFORE 400 -> PID reuse, not a child of 400!)
    {
        PsProcess p = mk(500, 400, "orphan.exe", baseFt + 1500);
        p.exe = "C:\\tools\\orphan.exe";
        p.commandLine = "orphan.exe";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 10ULL * 1024 * 1024;
        p.commitBytes = 12ULL * 1024 * 1024;
        snap.processes.push_back(std::move(p));
    }
    return snap;
}

struct PsRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

PsRunCapture runPs(std::span<const std::string_view> args, const PsBackend& backend, bool colorHelp = false)
{
    PsRunCapture cap;
    Sink out{ &cap.out, writeString, colorHelp };
    Sink err{ &cap.err, writeString, colorHelp };
    cap.code = runPsWithBackend(args, out, err, backend);
    return cap;
}

PsRunCapture runPs(std::initializer_list<std::string_view> args, const PsBackend& backend, bool colorHelp = false)
{
    return runPs(std::span<const std::string_view>(args.begin(), args.size()), backend, colorHelp);
}

PsBackend makeFakePsBackend(PsSnapshot snap, std::vector<std::string>* actionLog = nullptr,
                            PsSnapshotRequest* lastReq = nullptr)
{
    PsBackend b;
    b.selfPid = []() -> std::uint32_t { return 300; };
    b.snapshot = [snap = std::move(snap), lastReq](const PsSnapshotRequest& req) -> std::expected<PsSnapshot, std::string> {
        if (lastReq) *lastReq = req;
        PsSnapshot out = snap;
        if (req.fast) {
            for (auto& p : out.processes) {
                p.exe.reset();
                p.commandLine.reset();
                p.cwd.reset();
                p.user.reset();
                p.elevated.reset();
                p.integrity.reset();
                p.priorityClass.reset();
            }
        } else if (req.includeCwd) {
            for (auto& p : out.processes)
                if (!p.accessDenied) p.cwd = "C:\\work\\" + p.name;
        }
        return out;
    };
    b.sleepMs = [](std::uint64_t) {};
    b.kill = [actionLog](const PsProcess& target, bool graceful, bool force, std::uint64_t timeoutMs,
                         std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (actionLog)
            actionLog->push_back("kill:" + std::to_string(target.pid) + ":g=" + (graceful ? "1" : "0") +
                                 ":f=" + (force ? "1" : "0") + ":t=" + std::to_string(timeoutMs));
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused",
                                   "createTime mismatch" };
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "" };
    };
    b.suspend = [actionLog](const PsProcess& target, std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused",
                                   "createTime mismatch" };
        if (actionLog) actionLog->push_back("suspend:" + std::to_string(target.pid));
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "" };
    };
    b.resume = [actionLog](const PsProcess& target, std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused",
                                   "createTime mismatch" };
        if (actionLog) actionLog->push_back("resume:" + std::to_string(target.pid));
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "" };
    };
    b.setPriority = [actionLog](const PsProcess& target, std::string_view prio,
                                std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused",
                                   "createTime mismatch" };
        if (actionLog) actionLog->push_back("priority:" + std::to_string(target.pid) + ":" + std::string(prio));
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "" };
    };
    b.wait = [](std::uint32_t pid, std::optional<std::uint64_t> timeoutMs,
                std::optional<std::uint64_t>) -> PsWaitResult {
        if (pid == 401)
            return PsWaitResult{ pid, 0, "timed_out", std::nullopt, timeoutMs.value_or(0), "timeout" };
        return PsWaitResult{ pid, 134138200000004000ULL, "exited", 0u, 12, "" };
    };
    return b;
}

void psHelpAndArgValidation()
{
    PsBackend b = makeFakePsBackend(makePsTestSnapshot());
    {
        auto r = runPs({ "--help" }, b);
        CHECK(r.code == 0 && r.err.empty() && r.out.find("usage: forge ps") != std::string::npos);
        CHECK(r.out.find("kill") != std::string::npos && r.out.find("top") != std::string::npos);
    }
    {
        auto r = runPs({ "-h" }, b);
        CHECK(r.code == 0 && r.err.empty() && r.out.find("usage: forge ps") != std::string::npos);
    }
    const std::vector<std::vector<std::string_view>> badArgs = {
        { "--bogus" },
        { "--pid", "abc" },
        { "--port", "0" },
        { "--port", "70000" },
        { "--top", "0" },
        { "--sample-ms", "5" },
        { "--sample-ms", "70000" },
        { "--sort", "bogus" },
        { "--asc", "--desc" },
        { "--state", "zombie" },
        { "kill" },
        { "kill", "400", "401", "--create-time", "123" },
        { "kill", "--name", "node", "--create-time", "123" },
        { "priority", "400" },
        { "priority", "400", "super_high" },
        { "wait" },
        { "top", "--interval-ms", "5" },
    };
    for (const auto& args : badArgs) {
        auto r = runPs(args, b);
        CHECK(r.code == 2 && r.out.empty() && r.err.starts_with("forge ps:"));
    }
}

void psFilteringSortingAndJsonSchema()
{
    PsSnapshotRequest lastReq;
    PsBackend b = makeFakePsBackend(makePsTestSnapshot(), nullptr, &lastReq);

    // Default snapshot + JSON schema + accessDenied nulls
    {
        auto r = runPs({}, b);
        CHECK(r.code == 0 && r.err.empty());
        auto doc = parseJson(r.out);
        CHECK(doc.has_value() && doc->isObject());
        if (doc) {
            const JsonValue* sum = doc->get("summary");
            const JsonValue* procs = doc->get("processes");
            CHECK(sum && sum->get("processCount")->intOr() == 8);
            CHECK(sum && sum->get("accessibleCount")->intOr() == 6);
            CHECK(sum && sum->get("accessDeniedCount")->intOr() == 2);
            CHECK(sum && sum->get("matchedCount")->intOr() == 8);
            CHECK(sum && sum->get("logicalProcessors")->intOr() == 4);
            CHECK(procs && procs->isArray() && procs->arrVal.size() == 8);
            // PID 4 is index 1 (default sort is pid asc)
            const JsonValue& sys = procs->arrVal[1];
            CHECK(sys.get("pid")->intOr() == 4);
            CHECK(sys.get("accessDenied")->boolOr() == true);
            CHECK(sys.get("exe")->isNull() && sys.get("commandLine")->isNull() && sys.get("user")->isNull());
            // PID 400 has ports and establishedTcpCount
            const JsonValue& node = procs->arrVal[5];
            CHECK(node.get("pid")->intOr() == 400);
            CHECK(node.get("establishedTcpCount")->intOr() == 12);
            CHECK(node.get("ports")->arrVal.size() == 2);
        }
    }
    // --pid comma-separated
    {
        auto r = runPs({ "--pid", "400,401" }, b);
        auto doc = parseJson(r.out);
        CHECK(r.code == 0 && doc && doc->get("processes")->arrVal.size() == 2);
    }
    // --name case-insensitive on name and exe
    {
        auto r = runPs({ "--name", "NODE" }, b);
        auto doc = parseJson(r.out);
        CHECK(r.code == 0 && doc && doc->get("processes")->arrVal.size() == 1 &&
              doc->get("processes")->arrVal[0].get("pid")->intOr() == 400);
        auto r2 = runPs({ "--name", "serverdir" }, b);
        auto doc2 = parseJson(r2.out);
        CHECK(r2.code == 0 && doc2 && doc2->get("processes")->arrVal.size() == 2);
    }
    // --cmd, --port (TCP + UDP), --listening, --user, --state
    {
        auto rCmd = runPs({ "--cmd", "SERVER.JS" }, b);
        auto dCmd = parseJson(rCmd.out);
        CHECK(dCmd && dCmd->get("processes")->arrVal.size() == 1 &&
              dCmd->get("processes")->arrVal[0].get("pid")->intOr() == 400);

        auto rTcp = runPs({ "--port", "3000" }, b);
        auto dTcp = parseJson(rTcp.out);
        CHECK(dTcp && dTcp->get("processes")->arrVal.size() == 1 &&
              dTcp->get("processes")->arrVal[0].get("pid")->intOr() == 400);

        auto rUdp = runPs({ "--port", "5353" }, b);
        auto dUdp = parseJson(rUdp.out);
        CHECK(dUdp && dUdp->get("processes")->arrVal.size() == 1 &&
              dUdp->get("processes")->arrVal[0].get("pid")->intOr() == 400);

        auto rLis = runPs({ "--listening" }, b);
        auto dLis = parseJson(rLis.out);
        CHECK(dLis && dLis->get("processes")->arrVal.size() == 1);

        auto rUsr = runPs({ "--user", "SVC" }, b);
        auto dUsr = parseJson(rUsr.out);
        CHECK(dUsr && dUsr->get("processes")->arrVal.size() == 1 &&
              dUsr->get("processes")->arrVal[0].get("pid")->intOr() == 401);

        auto rState = runPs({ "--state", "suspended" }, b);
        auto dState = parseJson(rState.out);
        CHECK(dState && dState->get("processes")->arrVal.size() == 1 &&
              dState->get("processes")->arrVal[0].get("pid")->intOr() == 401);
    }
    // --parent, --descendants, --ancestors (with PID-reuse createTime guard!)
    {
        auto rPar = runPs({ "--parent", "400" }, b);
        auto dPar = parseJson(rPar.out);
        // Must include 401 and exclude 500 (orphan whose createTime < 400's createTime)
        CHECK(dPar && dPar->get("processes")->arrVal.size() == 1 &&
              dPar->get("processes")->arrVal[0].get("pid")->intOr() == 401);

        auto rDesc = runPs({ "--descendants", "200" }, b);
        auto dDesc = parseJson(rDesc.out);
        CHECK(dDesc && dDesc->get("processes")->arrVal.size() == 4); // 200, 300, 400, 401

        auto rAnc = runPs({ "--ancestors", "401" }, b);
        auto dAnc = parseJson(rAnc.out);
        CHECK(dAnc && dAnc->get("processes")->arrVal.size() == 5); // 401 -> 400 -> 200 -> 100 -> 4
    }
    // --sort + --top + matchedCount before truncation
    {
        auto r = runPs({ "--sort", "mem", "--top", "2" }, b);
        auto d = parseJson(r.out);
        CHECK(d && d->get("summary")->get("matchedCount")->intOr() == 8);
        CHECK(d && d->get("processes")->arrVal.size() == 2);
        CHECK(d && d->get("processes")->arrVal[0].get("pid")->intOr() == 401);
        CHECK(d && d->get("processes")->arrVal[1].get("pid")->intOr() == 400);

        auto rAsc = runPs({ "--sort", "mem", "--asc", "--top", "1", "--user", "dev" }, b);
        auto dAsc = parseJson(rAsc.out);
        CHECK(dAsc && dAsc->get("processes")->arrVal[0].get("pid")->intOr() == 300);

        auto rIo = runPs({ "--sort", "io", "--top", "1" }, b);
        auto dIo = parseJson(rIo.out);
        CHECK(dIo && dIo->get("processes")->arrVal[0].get("pid")->intOr() == 401);
    }
    // --fast and --cwd propagate to backend
    {
        auto rFast = runPs({ "--fast", "--pid", "400" }, b);
        auto dFast = parseJson(rFast.out);
        CHECK(rFast.code == 0 && lastReq.fast && !lastReq.includeCwd);
        CHECK(dFast && dFast->get("processes")->arrVal[0].get("exe")->isNull());

        auto rCwd = runPs({ "--cwd", "--pid", "400" }, b);
        auto dCwd = parseJson(rCwd.out);
        CHECK(rCwd.code == 0 && !lastReq.fast && lastReq.includeCwd);
        CHECK(dCwd && dCwd->get("processes")->arrVal[0].get("cwd")->strOr() == "C:\\work\\node.exe");
    }
}

void psTreeBuilderAndCycleGuard()
{
    PsBackend b = makeFakePsBackend(makePsTestSnapshot());
    auto r = runPs({ "--tree", "--sort", "pid", "--asc" }, b);
    auto d = parseJson(r.out);
    CHECK(r.code == 0 && d.has_value());
    if (d) {
        const auto& arr = d->get("processes")->arrVal;
        CHECK(arr.size() == 8);
        // Verify PID 500 (orphan) is a root (depth 0), not under 400, while 401 is under 400 (depth
        // 4)
        std::map<std::int64_t, std::int64_t> depthByPid;
        for (const auto& item : arr) depthByPid[item.get("pid")->intOr()] = item.get("treeDepth")->intOr();
        CHECK(depthByPid[4] == 0);
        CHECK(depthByPid[100] == 1);
        CHECK(depthByPid[200] == 2);
        CHECK(depthByPid[300] == 3);
        CHECK(depthByPid[400] == 3);
        CHECK(depthByPid[401] == 4);
        CHECK(depthByPid[500] == 0);
    }

    // Cycle immunity: 700 <-> 701 with equal createTime
    PsSnapshot cyc;
    PsProcess p1;
    p1.pid = 700;
    p1.ppid = 701;
    p1.name = "a.exe";
    p1.createTime = 134138200000001000ULL;
    PsProcess p2;
    p2.pid = 701;
    p2.ppid = 700;
    p2.name = "b.exe";
    p2.createTime = 134138200000001000ULL;
    cyc.processes = { p1, p2 };
    PsBackend bc = makeFakePsBackend(std::move(cyc));
    auto rc = runPs({ "--tree" }, bc);
    auto dc = parseJson(rc.out);
    CHECK(rc.code == 0 && dc && dc->get("processes")->arrVal.size() == 2);
    auto ra = runPs({ "--ancestors", "700" }, bc);
    auto da = parseJson(ra.out);
    CHECK(ra.code == 0 && da && da->get("processes")->arrVal.size() == 2);
}

void psDeltaComputesCpuAndIoRates()
{
    PsSnapshot before = makePsTestSnapshot();
    PsSnapshot after = before;
    after.systemIdleNs += 1'200'000'000ULL;
    after.systemKernelNs += 1'500'000'000ULL; // includes idle -> 300ms busy kernel
    after.systemUserNs += 500'000'000ULL;     // 500ms busy user -> 800/2000 = 40% total
    after.processes[0].cpuKernelNs += 1'200'000'000ULL; // PID 0 idle ticks must NOT appear as busy cpuPercent
    // PID 400 (index 5): +200ms kernel, +400ms user over 500ms wall on 4 cores -> 30%
    after.processes[5].cpuKernelNs += 200'000'000ULL;
    after.processes[5].cpuUserNs += 400'000'000ULL;
    after.processes[5].ioReadBytes += 1000;
    after.processes[5].ioWriteBytes += 200;
    // PID 401 (index 6): recycled PID (different createTime) -> rates must stay null!
    after.processes[6].createTime += 99999;
    after.processes[6].cpuUserNs += 900'000'000ULL;

    applyPsDelta(after, before, 500'000'000ULL);
    CHECK(!after.processes[0].cpuPercent.has_value());
    CHECK(after.systemCpuPercent && std::fabs(*after.systemCpuPercent - 40.0) < 0.01);
    CHECK(after.systemCpuKernelPercent && std::fabs(*after.systemCpuKernelPercent - 15.0) < 0.01);
    CHECK(after.systemCpuUserPercent && std::fabs(*after.systemCpuUserPercent - 25.0) < 0.01);
    CHECK(after.processes[5].cpuPercent && std::fabs(*after.processes[5].cpuPercent - 30.0) < 0.01);
    CHECK(after.processes[5].ioReadBytesPerSec && std::fabs(*after.processes[5].ioReadBytesPerSec - 2000.0) < 0.01);
    CHECK(after.processes[5].ioWriteBytesPerSec && std::fabs(*after.processes[5].ioWriteBytesPerSec - 400.0) < 0.01);
    CHECK(!after.processes[6].cpuPercent.has_value());
    CHECK(!after.processes[6].ioReadBytesPerSec.has_value());
}

void psActionsSafetyAndOrdering()
{
    std::vector<std::string> log;
    PsBackend b = makeFakePsBackend(makePsTestSnapshot(), &log);

    // Protected PIDs: 0, 4, self (300), parent (200), grandparent (100)
    for (std::string_view pidStr : { "0", "4", "300", "200", "100" }) {
        log.clear();
        auto r = runPs({ "kill", pidStr, "--force", "--apply" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 1 && log.empty());
        CHECK(d && d->get("results")->arrVal.size() == 1 &&
              d->get("results")->arrVal[0].get("status")->strOr() == "refused");
    }

    // Default kill is graceful, --force is force, --graceful --force escalates
    log.clear();
    CHECK(runPs({ "kill", "400", "--apply" }, b).code == 0);
    CHECK(log == std::vector<std::string>{ "kill:400:g=1:f=0:t=3000" });

    log.clear();
    CHECK(runPs({ "kill", "400", "--force", "--apply" }, b).code == 0);
    CHECK(log == std::vector<std::string>{ "kill:400:g=0:f=1:t=3000" });

    log.clear();
    CHECK(runPs({ "kill", "400", "--graceful", "--force", "--timeout-ms", "500", "--apply" }, b).code == 0);
    CHECK(log == std::vector<std::string>{ "kill:400:g=1:f=1:t=500" });

    // kill --tree --force: suspends parent-first then kills leaves-to-root (401 then 400; NOT
    // orphan 500!)
    log.clear();
    CHECK(runPs({ "kill", "400", "--tree", "--force", "--apply" }, b).code == 0);
    CHECK((log == std::vector<std::string>{ "suspend:400", "suspend:401", "kill:401:g=0:f=1:t=3000",
                                            "kill:400:g=0:f=1:t=3000" }));

    // suspend --tree is root-to-leaves; resume --tree is leaves-to-root
    log.clear();
    CHECK(runPs({ "suspend", "400", "--tree", "--apply" }, b).code == 0);
    CHECK((log == std::vector<std::string>{ "suspend:400", "suspend:401" }));

    log.clear();
    CHECK(runPs({ "resume", "400", "--tree", "--apply" }, b).code == 0);
    CHECK((log == std::vector<std::string>{ "resume:401", "resume:400" }));

    // priority
    log.clear();
    CHECK(runPs({ "priority", "400", "below_normal", "--apply" }, b).code == 0);
    CHECK(log == std::vector<std::string>{ "priority:400:below_normal" });

    // --create-time mismatch refuses without calling backend
    log.clear();
    {
        auto r = runPs({ "kill", "400", "--force", "--create-time", "999", "--apply" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 1 && log.empty());
        CHECK(d && d->get("results")->arrVal[0].get("status")->strOr() == "pid_reused");
    }

    // Without --apply nothing is done, for one PID as for many: the result is what --apply would do
    // (would_act), exit 0, and a note on stderr.
    log.clear();
    {
        auto one = runPs({ "kill", "400" }, b);
        auto d1 = parseJson(one.out);
        CHECK(one.code == 0 && log.empty() && one.err.find("--apply") != std::string::npos);
        CHECK(d1 && d1->get("dryRun")->boolOr() == true && d1->get("results")->arrVal.size() == 1 &&
              d1->get("results")->arrVal[0].get("status")->strOr() == "would_act");
        CHECK(runPs({ "suspend", "400" }, b).code == 0 && runPs({ "resume", "400" }, b).code == 0 &&
              runPs({ "priority", "400", "idle" }, b).code == 0 && log.empty());

        auto r = runPs({ "kill", "400", "--tree", "--force" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 0 && log.empty());
        CHECK(d && d->get("dryRun")->boolOr() == true && d->get("results")->arrVal.size() == 2 &&
              d->get("results")->arrVal[0].get("status")->strOr() == "would_act");
    }

    // A bulk --name previews every match; --apply acts on them all.
    log.clear();
    {
        auto r = runPs({ "kill", "--name", "serverdir", "--force" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 0 && log.empty());
        CHECK(d && d->get("results")->arrVal.size() == 2 &&
              d->get("results")->arrVal[0].get("status")->strOr() == "would_act");

        auto rApply = runPs({ "kill", "--name", "serverdir", "--force", "--apply" }, b);
        CHECK(rApply.code == 0 && log.size() == 2);

        auto rNone = runPs({ "kill", "--name", "no_such_proc_xyz", "--force", "--apply" }, b);
        CHECK(rNone.code == 1);
    }
}

void psWaitAndTopOnce()
{
    PsBackend b = makeFakePsBackend(makePsTestSnapshot());
    {
        auto r = runPs({ "wait", "400", "--timeout-ms", "2000" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 0 && d && d->get("results")->arrVal.size() == 1);
        CHECK(d && d->get("results")->arrVal[0].get("status")->strOr() == "exited");
        CHECK(d && d->get("results")->arrVal[0].get("exitCode")->intOr(-1) == 0);
    }
    {
        auto r = runPs({ "wait", "401", "--timeout-ms", "50" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 1 && d && d->get("results")->arrVal[0].get("status")->strOr() == "timed_out");
    }
    {
        auto r = runPs({ "top", "--once", "--interval-ms", "0", "--width", "100", "--height", "12", "--sort", "mem" }, b);
        CHECK(r.code == 0 && r.err.empty());
        CHECK(r.out.find("\x1b[") == std::string::npos); // plain text on non-color sink
        CHECK(r.out.find("forge ps top") != std::string::npos);
        CHECK(r.out.find("worker.exe") != std::string::npos);
        CHECK(r.out.find("node.exe") != std::string::npos);
        CHECK(r.out.find("3000") != std::string::npos);
    }
    {
        PsSnapshot snap = makePsTestSnapshot();
        PsTopState st;
        st.treeMode = true;
        st.sortField = "pid";
        st.ascending = true;
        st.showDetail = true;
        st.selectedPid = 400;
        std::string ansiFrame = renderPsTopFrame(snap, st, 110, 20, true);
        CHECK(ansiFrame.find("\x1b[H") != std::string::npos);
        CHECK(ansiFrame.find("node server.js --port 3000") != std::string::npos);
    }
    // Interactive key state machine: navigation, sort, filter, detail, pause, guarded prompts, quit
    {
        std::vector<std::string> log;
        PsSnapshot snap = makePsTestSnapshot();
        PsBackend bt = makeFakePsBackend(snap, &log);
        PsTopState st;
        st.sortField = "pid";
        st.ascending = true;
        bool refresh = false;

        CHECK(handlePsTopKey(st, snap, "Home", bt, 10, &refresh) && st.selectedPid == 0);
        CHECK(handlePsTopKey(st, snap, "j", bt, 10, &refresh) && st.selectedPid == 4);
        CHECK(handlePsTopKey(st, snap, "End", bt, 10, &refresh) && st.selectedPid == 500);
        CHECK(handlePsTopKey(st, snap, "k", bt, 10, &refresh) && st.selectedPid == 401);
        CHECK(handlePsTopKey(st, snap, "m", bt, 10, &refresh) && st.sortField == "mem" && !st.ascending);
        CHECK(handlePsTopKey(st, snap, "r", bt, 10, &refresh) && st.ascending);
        CHECK(handlePsTopKey(st, snap, "t", bt, 10, &refresh) && st.treeMode);
        CHECK(handlePsTopKey(st, snap, "Space", bt, 10, &refresh) && st.paused);
        CHECK(handlePsTopKey(st, snap, "Enter", bt, 10, &refresh) && st.showDetail);
        CHECK(handlePsTopKey(st, snap, "+", bt, 10, &refresh) && st.intervalMs == 1500);
        CHECK(handlePsTopKey(st, snap, "-", bt, 10, &refresh) && st.intervalMs == 1000);

        // Filter to "node"
        CHECK(handlePsTopKey(st, snap, "/", bt, 10, &refresh) && st.filterEditing);
        for (std::string_view ch : { "n", "o", "d", "e", "x", "Backspace", "Enter" })
            CHECK(handlePsTopKey(st, snap, ch, bt, 10, &refresh));
        CHECK(!st.filterEditing && st.filter == "node");

        // Trigger guarded force-kill on node.exe (PID 400) via K -> f
        CHECK(handlePsTopKey(st, snap, "K", bt, 10, &refresh) && st.promptMode == "kill");
        CHECK(handlePsTopKey(st, snap, "f", bt, 10, &refresh) && st.promptMode.empty() && refresh);
        CHECK(log.size() == 1 && log[0].starts_with("kill:400:g=0:f=1"));

        // Priority prompt P -> 2 (below_normal)
        log.clear();
        CHECK(handlePsTopKey(st, snap, "P", bt, 10, &refresh) && st.promptMode == "priority");
        CHECK(handlePsTopKey(st, snap, "2", bt, 10, &refresh) && log == std::vector<std::string>{ "priority:400:below_normal" });

        // Cancel prompt K -> n
        log.clear();
        CHECK(handlePsTopKey(st, snap, "K", bt, 10, &refresh) && st.promptMode == "kill");
        CHECK(handlePsTopKey(st, snap, "n", bt, 10, &refresh) && st.promptMode.empty() && log.empty());

        // Clear filter via / -> Esc, select self PID 300, confirm K -> f is refused!
        CHECK(handlePsTopKey(st, snap, "/", bt, 10, &refresh));
        CHECK(handlePsTopKey(st, snap, "Esc", bt, 10, &refresh) && st.filter.empty());
        st.selectedPid = 300;
        log.clear();
        CHECK(handlePsTopKey(st, snap, "K", bt, 10, &refresh));
        CHECK(handlePsTopKey(st, snap, "f", bt, 10, &refresh) && log.empty() &&
              st.statusMessage.find("refused") != std::string::npos);

        // Quit
        CHECK(!handlePsTopKey(st, snap, "q", bt, 10, &refresh));
    }
}
} // namespace

int runPsTests()
{
    int before = checks, failedBefore = failures;
    psHelpAndArgValidation();
    psFilteringSortingAndJsonSchema();
    psTreeBuilderAndCycleGuard();
    psDeltaComputesCpuAndIoRates();
    psActionsSafetyAndOrdering();
    psWaitAndTopOnce();
#ifdef _WIN32
    {
        std::string nativeErr;
        Sink errSink{ &nativeErr, writeString };
        int nativeFail = psNativeTests(errSink);
        if (!nativeErr.empty())
            std::fwrite(nativeErr.data(), 1, nativeErr.size(), stderr);
        CHECK(nativeFail == 0);
    }
#endif
    std::fprintf(stderr, "ps: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

int runLocksTests()
{
    const int before = failures;

    // Pure cross-platform LocksBackend checks: self exclusion, reason/path dedup, ancestor
    // protection, --kill previewing until --apply, PID reuse guard, and --apply execution.
    PsSnapshot snap;
    PsProcess parentP;
    parentP.pid = 100;
    parentP.ppid = 1;
    parentP.name = "shell";
    parentP.createTime = 1000;
    PsProcess selfP;
    selfP.pid = 200;
    selfP.ppid = 100;
    selfP.name = "forge";
    selfP.createTime = 2000;
    PsProcess holderA;
    holderA.pid = 301;
    holderA.ppid = 1;
    holderA.name = "stale-app";
    holderA.createTime = 3000;
    holderA.exe = "C:/work/build/stale-app.exe";
    PsProcess holderB;
    holderB.pid = 302;
    holderB.ppid = 1;
    holderB.name = "worker";
    holderB.createTime = 3500;
    snap.processes = { parentP, selfP, holderA, holderB };

    std::vector<std::uint32_t> killedPids;
    LocksBackend backend;
    backend.ps.selfPid = []() -> std::uint32_t { return 200; };
    backend.ps.snapshot = [&](const PsSnapshotRequest&) -> std::expected<PsSnapshot, std::string> { return snap; };
    backend.ps.kill = [&](const PsProcess& target, bool, bool, std::uint64_t,
                          std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused", "reused" };
        killedPids.push_back(target.pid);
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "terminated" };
    };
    backend.probePath = [&](std::string_view p, const PsSnapshot&) -> std::expected<LocksProbeResult, std::string> {
        if (p == "missing")
            return std::unexpected("cannot inspect 'missing': path does not exist");
        LocksProbeResult r;
        r.targetPath = "C:/work/build";
        r.isDirectory = true;
        if (p == "protected") {
            // Ancestor PID 100 + self PID 200
            r.hits = { { 100, 1000, "shell", "cwd", "C:/work/build" },
                       { 200, 2000, "forge", "handle", "C:/work/build" } };
        } else if (p == "multi") {
            r.hits = { { 301, 3000, "stale-app", "image", "C:/work/build/stale-app.exe" },
                       { 301, 3000, "stale-app", "handle", "C:/work/build/out.pdb" },
                       { 302, 3500, "worker", "cwd", "C:/work/build" } };
        }
        return r;
    };

    auto runWith = [&](std::initializer_list<std::string_view> a) {
        Result res;
        std::vector<std::string_view> v(a.begin(), a.end());
        res.code = runLocksWithBackend(v, Sink{ &res.out, writeString }, Sink{ &res.err, writeString }, backend);
        return res;
    };

    // Unlocked path returns 0 with locked: false
    auto unlocked = runWith({ "clean-dir" });
    CHECK(unlocked.code == 0 && parseJson(unlocked.out)->get("locked")->boolOr(true) == false);

    // Missing path returns 1
    CHECK(runWith({ "missing" }).code == 1);

    // Self PID 200 is excluded, and ancestor PID 100 is refused under --kill!
    auto prot = runWith({ "protected", "--kill", "--force", "--apply" });
    CHECK(prot.code == 1 && killedPids.empty());
    if (auto j = parseJson(prot.out)) {
        CHECK(j->get("holderCount")->intOr() == 1);
        CHECK(j->get("holders")->arrVal[0].get("pid")->intOr() == 100);
        CHECK(j->get("killResults")->arrVal[0].get("status")->strOr() == "refused");
    }

    // Multiple holders merge reasons per PID; --kill without --apply previews (exit 0, nothing
    // killed), and with --apply kills them all.
    auto multiPreview = runWith({ "multi", "--kill", "--force" });
    CHECK(multiPreview.code == 0 && killedPids.empty() && multiPreview.err.find("--apply") != std::string::npos);
    if (auto j = parseJson(multiPreview.out)) {
        CHECK(j->get("holderCount")->intOr() == 2);
        CHECK(j->get("holders")->arrVal[0].get("reasons")->arrVal.size() == 2);
        CHECK(j->get("killResults")->arrVal[0].get("status")->strOr() == "would_act");
    }
    CHECK(runWith({ "multi", "--apply" }).code == 2);

    auto multiApply = runWith({ "multi", "--kill", "--force", "--apply" });
    CHECK(multiApply.code == 0 && killedPids == (std::vector<std::uint32_t>{ 301, 302 }));

    return failures == before ? 0 : 1;
}
