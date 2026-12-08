// forge ps: fast Windows process list, manager, wait, and live terminal view.
// Pure core (CLI parsing, filtering, sorting, tree building, delta math, action safety,
// JSON formatting, and `top` frame rendering) compiles and runs on every platform;
// Windows OS collectors, actions, and console I/O live under #ifdef _WIN32.
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winternl.h>
#include <iphlpapi.h>
#include <RestartManager.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <fstream>
#include <iterator>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
extern "C" NTSTATUS NTAPI NtSuspendProcess(HANDLE ProcessHandle);
extern "C" NTSTATUS NTAPI NtResumeProcess(HANDLE ProcessHandle);
#endif

namespace {

std::string psUsage()
{
    return "usage: forge ps [list options]\n"
           "       forge ps wait <pid...> [--timeout-ms <ms>] [--create-time <ticks>]\n"
           "       forge ps kill <pid...> | --name <substr> | --port <port>\n"
           "                     [--tree] [--graceful] [--force] [--timeout-ms <ms>]\n"
           "                     [--create-time <ticks>] [--dry-run] [--yes]\n"
           "       forge ps suspend <pid...> | --name <substr> | --port <port>\n"
           "                        [--tree] [--create-time <ticks>] [--dry-run] [--yes]\n"
           "       forge ps resume  <pid...> | --name <substr> | --port <port>\n"
           "                        [--tree] [--create-time <ticks>] [--dry-run] [--yes]\n"
           "       forge ps priority <pid...> | --name <substr> | --port <port> <class>\n"
           "                         [--tree] [--create-time <ticks>] [--dry-run] [--yes]\n"
           "       forge ps top [--interval-ms <ms>] [--sort <field>] [--asc|--desc]\n"
           "                    [--name <substr>] [--port <port>] [--tree] [--once]\n"
           "                    [--width <cols>] [--height <rows>]\n"
           "\n"
           "list options:\n"
           "  --pid <id[,id...]>       match exact PID(s)\n"
           "  --name <substr>          case-insensitive substring on process name or\n"
           "                           executable path\n"
           "  --cmd <substr>           case-insensitive substring on command line\n"
           "  --port <port>            match processes owning a TCP/UDP socket on\n"
           "                           local port (1..65535)\n"
           "  --listening              match only processes with a TCP LISTEN or\n"
           "                           UDP bound socket\n"
           "  --user <substr>          case-insensitive substring on owner (DOMAIN\\user)\n"
           "  --parent <pid>           direct valid children of PID\n"
           "  --descendants <pid>      PID and all its valid descendants\n"
           "  --ancestors <pid>        PID and its valid ancestor chain\n"
           "  --state <running|suspended>\n"
           "  --tree                   order as depth-first forest; include\n"
           "                           treeDepth and children[]\n"
           "  --sort <field>           cpu|mem|commit|io|threads|handles|pid|name|start\n"
           "  --asc | --desc           sort direction (default: asc for pid/name,\n"
           "                           desc for metrics)\n"
           "  --top <N>                limit output processes to first N after sorting\n"
           "  --sample-ms <ms>         measure cpuPercent and I/O rates over <ms>\n"
           "                           (10..60000)\n"
           "  --cwd                    also read current working directory via\n"
           "                           VM_READ (native x64 only)\n"
           "  --fast                   bulk kernel snapshot + ports only; skip\n"
           "                           per-process OpenProcess\n"
           "\n"
           "priority classes: idle, below_normal, normal, above_normal, high, realtime\n"
           "cpuPercent: ((deltaKernelNs + deltaUserNs) / (deltaWallNs * logicalProcessors))\n"
           "    * 100\n"
           "safety: PID 0, PID 4, forge itself, and forge's ancestors are always refused.\n"
           "        Bulk selectors (--name, --port) matching >1 process require --yes or\n"
           "        --dry-run.\n"
           "        --create-time <ticks> verifies process creation time before acting\n"
           "        (prevents PID reuse).\n"
           "stdout: one compact JSON document (except `top`, which renders a terminal\n"
           "    frame).\n"
           "Exit 0 on success, 1 on runtime/action error, 2 on invalid arguments or\n"
           "confirmation required.\n";
}

std::string toLowerAscii(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool containsIgnoreCase(std::string_view haystack, std::string_view needle)
{
    if (needle.empty())
        return true;
    if (needle.size() > haystack.size())
        return false;
    std::string h = toLowerAscii(haystack);
    std::string n = toLowerAscii(needle);
    return h.find(n) != std::string::npos;
}

std::optional<std::uint64_t> parseUint64(std::string_view text)
{
    return parseUnsignedInt64(text);
}

std::optional<std::uint32_t> parseUint32(std::string_view text)
{
    auto v = parseUint64(text);
    if (!v || *v > std::numeric_limits<std::uint32_t>::max())
        return std::nullopt;
    return static_cast<std::uint32_t>(*v);
}

std::optional<std::uint16_t> parsePort(std::string_view text)
{
    auto v = parseUint64(text);
    if (!v || *v < 1 || *v > 65535)
        return std::nullopt;
    return static_cast<std::uint16_t>(*v);
}

bool parsePidList(std::string_view text, std::vector<std::uint32_t>& out)
{
    if (text.empty())
        return false;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        std::size_t comma = text.find(',', pos);
        std::string_view part = comma == std::string_view::npos ? text.substr(pos) : text.substr(pos, comma - pos);
        auto pid = parseUint32(part);
        if (!pid)
            return false;
        out.push_back(*pid);
        if (comma == std::string_view::npos)
            break;
        pos = comma + 1;
    }
    return true;
}

bool isValidSortField(std::string_view f)
{
    return f == "cpu" || f == "mem" || f == "commit" || f == "io" || f == "threads" || f == "handles" || f == "pid" ||
           f == "name" || f == "start";
}

bool defaultSortAscending(std::string_view f)
{
    return f == "pid" || f == "name";
}

bool isValidPriorityClass(std::string_view p)
{
    return p == "idle" || p == "below_normal" || p == "normal" || p == "above_normal" || p == "high" || p == "realtime";
}

// Parent validity with PID-reuse guard: PID 0 is never a parent, a process is never its own parent,
// and when both createTimes are known the parent must have started at or before the child.
bool isValidParent(const PsProcess& parent, const PsProcess& child)
{
    if (parent.pid == 0 || parent.pid == child.pid || child.ppid != parent.pid)
        return false;
    if (parent.createTime != 0 && child.createTime != 0 && parent.createTime > child.createTime)
        return false;
    return true;
}

std::unordered_map<std::uint32_t, const PsProcess*> indexByPid(const std::vector<PsProcess>& processes)
{
    std::unordered_map<std::uint32_t, const PsProcess*> map;
    map.reserve(processes.size());
    for (const PsProcess& p : processes)
        map.emplace(p.pid, &p);
    return map;
}

const PsProcess* findValidParent(const PsProcess& child, const std::unordered_map<std::uint32_t, const PsProcess*>& byPid)
{
    if (child.ppid == 0 || child.ppid == child.pid)
        return nullptr;
    auto it = byPid.find(child.ppid);
    if (it == byPid.end())
        return nullptr;
    return isValidParent(*it->second, child) ? it->second : nullptr;
}

std::unordered_set<std::uint32_t> collectAncestors(std::uint32_t startPid,
                                                   const std::unordered_map<std::uint32_t, const PsProcess*>& byPid)
{
    std::unordered_set<std::uint32_t> result;
    auto it = byPid.find(startPid);
    if (it == byPid.end())
        return result;
    const PsProcess* cur = it->second;
    while (cur && result.insert(cur->pid).second)
        cur = findValidParent(*cur, byPid);
    return result;
}

struct DescendantTraversal {
    std::vector<const PsProcess*> preOrder;
    std::vector<const PsProcess*> postOrder;
};

DescendantTraversal collectDescendants(std::uint32_t rootPid, const std::vector<PsProcess>& all)
{
    DescendantTraversal out;
    auto byPid = indexByPid(all);
    auto rootIt = byPid.find(rootPid);
    if (rootIt == byPid.end())
        return out;

    std::unordered_map<std::uint32_t, std::vector<const PsProcess*>> kids;
    for (const PsProcess& p : all) {
        if (const PsProcess* par = findValidParent(p, byPid))
            kids[par->pid].push_back(&p);
    }
    for (auto& [_, vec] : kids) {
        std::sort(vec.begin(), vec.end(), [](const PsProcess* a, const PsProcess* b) { return a->pid < b->pid; });
    }

    std::unordered_set<std::uint32_t> visited;
    auto dfs = [&](auto&& self, const PsProcess* node) -> void {
        if (!visited.insert(node->pid).second)
            return;
        out.preOrder.push_back(node);
        auto kit = kids.find(node->pid);
        if (kit != kids.end()) {
            for (const PsProcess* child : kit->second)
                self(self, child);
        }
        out.postOrder.push_back(node);
    };
    dfs(dfs, rootIt->second);
    return out;
}

bool compareProcesses(const PsProcess& a, const PsProcess& b, std::string_view field, bool ascending)
{
    auto cmp = [&](auto va, auto vb) -> int {
        if (va < vb) return -1;
        if (va > vb) return 1;
        return 0;
    };
    int c = 0;
    if (field == "cpu") {
        if (a.cpuPercent.has_value() || b.cpuPercent.has_value())
            c = cmp(a.cpuPercent.value_or(-1.0), b.cpuPercent.value_or(-1.0));
        if (c == 0) {
            std::uint64_t ca = a.pid == 0 ? 0ULL : (a.cpuKernelNs + a.cpuUserNs);
            std::uint64_t cb = b.pid == 0 ? 0ULL : (b.cpuKernelNs + b.cpuUserNs);
            c = cmp(ca, cb);
        }
    } else if (field == "mem") {
        c = cmp(a.privateWorkingSetBytes, b.privateWorkingSetBytes);
        if (c == 0)
            c = cmp(a.workingSetBytes, b.workingSetBytes);
    } else if (field == "commit") {
        c = cmp(a.commitBytes, b.commitBytes);
    } else if (field == "io") {
        if (a.ioReadBytesPerSec.has_value() || b.ioReadBytesPerSec.has_value()) {
            double ra = a.ioReadBytesPerSec.value_or(0.0) + a.ioWriteBytesPerSec.value_or(0.0);
            double rb = b.ioReadBytesPerSec.value_or(0.0) + b.ioWriteBytesPerSec.value_or(0.0);
            c = cmp(ra, rb);
        }
        if (c == 0)
            c = cmp(a.ioReadBytes + a.ioWriteBytes, b.ioReadBytes + b.ioWriteBytes);
    } else if (field == "threads") {
        c = cmp(a.threads, b.threads);
    } else if (field == "handles") {
        c = cmp(a.handles, b.handles);
    } else if (field == "name") {
        c = cmp(toLowerAscii(a.name), toLowerAscii(b.name));
    } else if (field == "start") {
        c = cmp(a.createTime, b.createTime);
    } else {
        c = cmp(a.pid, b.pid);
    }
    if (c != 0)
        return ascending ? (c < 0) : (c > 0);
    return a.pid < b.pid;
}

std::vector<PsProcess> buildTreeOrder(std::vector<PsProcess> matched, std::string_view sortField, bool ascending)
{
    std::unordered_map<std::uint32_t, std::size_t> idxByPid;
    idxByPid.reserve(matched.size());
    for (std::size_t i = 0; i < matched.size(); ++i)
        idxByPid.emplace(matched[i].pid, i);

    std::vector<std::vector<std::size_t>> kids(matched.size());
    std::vector<bool> hasParent(matched.size(), false);
    for (std::size_t i = 0; i < matched.size(); ++i) {
        const PsProcess& p = matched[i];
        if (p.ppid != 0 && p.ppid != p.pid) {
            auto it = idxByPid.find(p.ppid);
            if (it != idxByPid.end() && isValidParent(matched[it->second], p)) {
                kids[it->second].push_back(i);
                hasParent[i] = true;
            }
        }
    }

    auto sortIndices = [&](std::vector<std::size_t>& vec) {
        std::sort(vec.begin(), vec.end(), [&](std::size_t a, std::size_t b) {
            return compareProcesses(matched[a], matched[b], sortField, ascending);
        });
    };

    std::vector<std::size_t> roots;
    for (std::size_t i = 0; i < matched.size(); ++i) {
        sortIndices(kids[i]);
        if (!hasParent[i])
            roots.push_back(i);
    }
    sortIndices(roots);

    std::vector<bool> visited(matched.size(), false);
    std::vector<PsProcess> ordered;
    ordered.reserve(matched.size());

    auto dfs = [&](auto&& self, std::size_t idx, std::uint32_t depth) -> void {
        if (visited[idx])
            return;
        visited[idx] = true;
        PsProcess copy = matched[idx];
        copy.treeDepth = depth;
        copy.children.clear();
        for (std::size_t k : kids[idx])
            if (!visited[k])
                copy.children.push_back(matched[k].pid);
        ordered.push_back(std::move(copy));
        for (std::size_t k : kids[idx])
            self(self, k, depth + 1);
    };

    for (std::size_t r : roots)
        dfs(dfs, r, 0);

    std::vector<std::size_t> remaining;
    for (std::size_t i = 0; i < matched.size(); ++i)
        if (!visited[i])
            remaining.push_back(i);
    sortIndices(remaining);
    for (std::size_t r : remaining)
        dfs(dfs, r, 0);

    return ordered;
}

void writeOptString(JsonWriter& json, const std::optional<std::string>& val)
{
    if (val)
        json.string(*val);
    else
        json.null();
}

void writeOptBool(JsonWriter& json, const std::optional<bool>& val)
{
    if (val)
        json.boolean(*val);
    else
        json.null();
}

void writeOptNumber(JsonWriter& json, const std::optional<double>& val, int decimals)
{
    if (val)
        json.number(*val, decimals);
    else
        json.null();
}

void writeSnapshotJson(JsonWriter& json, const PsSnapshot& snap, const std::vector<PsProcess>& processes,
                       std::size_t matchedCount, bool treeMode)
{
    std::size_t accessibleCount = 0;
    std::size_t accessDeniedCount = 0;
    for (const PsProcess& p : snap.processes) {
        if (p.accessDenied)
            ++accessDeniedCount;
        else
            ++accessibleCount;
    }

    json.beginObject();
    json.key("capturedAtUnixMs").integer(snap.capturedAtUnixMs);
    json.key("sampleMs").integer(snap.sampleMs);
    json.key("summary").beginObject();
    json.key("logicalProcessors").integer(snap.logicalProcessors);
    json.key("systemMemoryBytes").integer(snap.systemMemoryBytes);
    json.key("availableMemoryBytes").integer(snap.availableMemoryBytes);
    json.key("systemCpuPercent");
    writeOptNumber(json, snap.systemCpuPercent, 2);
    json.key("systemCpuUserPercent");
    writeOptNumber(json, snap.systemCpuUserPercent, 2);
    json.key("systemCpuKernelPercent");
    writeOptNumber(json, snap.systemCpuKernelPercent, 2);
    json.key("processCount").integer(snap.processes.size());
    json.key("accessibleCount").integer(accessibleCount);
    json.key("accessDeniedCount").integer(accessDeniedCount);
    json.key("matchedCount").integer(matchedCount);
    json.endObject();

    json.key("processes").beginArray();
    for (const PsProcess& p : processes) {
        json.beginObject();
        json.key("pid").integer(p.pid);
        json.key("ppid").integer(p.ppid);
        json.key("name").string(p.name);
        json.key("state").string(p.state);
        json.key("accessDenied").boolean(p.accessDenied);
        json.key("createTime").integer(p.createTime);
        json.key("startUnixMs").integer(p.startUnixMs);
        json.key("sessionId").integer(p.sessionId);
        json.key("basePriority").integer(p.basePriority);
        json.key("priorityClass");
        writeOptString(json, p.priorityClass);
        json.key("threads").integer(p.threads);
        json.key("handles").integer(p.handles);
        json.key("cpuKernelNs").integer(p.cpuKernelNs);
        json.key("cpuUserNs").integer(p.cpuUserNs);
        json.key("cpuPercent");
        writeOptNumber(json, p.cpuPercent, 2);
        json.key("cycleTime").integer(p.cycleTime);
        json.key("workingSetBytes").integer(p.workingSetBytes);
        json.key("privateWorkingSetBytes").integer(p.privateWorkingSetBytes);
        json.key("commitBytes").integer(p.commitBytes);
        json.key("virtualBytes").integer(p.virtualBytes);
        json.key("pageFaults").integer(p.pageFaults);
        json.key("ioReadOps").integer(p.ioReadOps);
        json.key("ioWriteOps").integer(p.ioWriteOps);
        json.key("ioReadBytes").integer(p.ioReadBytes);
        json.key("ioWriteBytes").integer(p.ioWriteBytes);
        json.key("ioReadBytesPerSec");
        writeOptNumber(json, p.ioReadBytesPerSec, 1);
        json.key("ioWriteBytesPerSec");
        writeOptNumber(json, p.ioWriteBytesPerSec, 1);
        json.key("exe");
        writeOptString(json, p.exe);
        json.key("commandLine");
        writeOptString(json, p.commandLine);
        json.key("cwd");
        writeOptString(json, p.cwd);
        json.key("user");
        writeOptString(json, p.user);
        json.key("elevated");
        writeOptBool(json, p.elevated);
        json.key("integrity");
        writeOptString(json, p.integrity);
        json.key("ports").beginArray();
        for (const PsPort& port : p.ports) {
            json.beginObject();
            json.key("proto").string(port.proto);
            json.key("state").string(port.state);
            json.key("localAddr").string(port.localAddr);
            json.key("localPort").integer(port.localPort);
            json.endObject();
        }
        json.endArray();
        json.key("establishedTcpCount").integer(p.establishedTcpCount);
        if (treeMode) {
            json.key("treeDepth").integer(p.treeDepth);
            json.key("children").beginArray();
            for (std::uint32_t childPid : p.children)
                json.integer(childPid);
            json.endArray();
        }
        json.endObject();
    }
    json.endArray();
    json.endObject();
}

bool processMatchesPort(const PsProcess& p, std::uint16_t port)
{
    for (const PsPort& sp : p.ports)
        if (sp.localPort == port)
            return true;
    return false;
}

bool processMatchesName(const PsProcess& p, std::string_view needle)
{
    if (containsIgnoreCase(p.name, needle))
        return true;
    if (p.exe && containsIgnoreCase(*p.exe, needle))
        return true;
    return false;
}

struct ListOptions {
    std::vector<std::uint32_t> pids;
    std::optional<std::string> name;
    std::optional<std::string> cmd;
    std::optional<std::uint16_t> port;
    bool listening = false;
    std::optional<std::string> user;
    std::optional<std::uint32_t> parent;
    std::optional<std::uint32_t> descendants;
    std::optional<std::uint32_t> ancestors;
    std::optional<std::string> state;
    bool tree = false;
    std::optional<std::string> sortField;
    std::optional<bool> ascending;
    std::optional<std::size_t> top;
    std::optional<std::uint64_t> sampleMs;
    bool includeCwd = false;
    bool fast = false;
};

int runList(std::span<const std::string_view> args, Sink out, Sink err, const PsBackend& backend)
{
    ListOptions opts;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        auto needVal = [&](std::string_view flag) -> std::optional<std::string_view> {
            if (i + 1 >= args.size()) {
                say(err, "forge ps: " + std::string(flag) + " requires a value\n");
                return std::nullopt;
            }
            return args[++i];
        };
        if (a == "--help" || a == "-h") {
            sayHelp(out, psUsage());
            return 0;
        } else if (a == "--pid") {
            auto v = needVal(a);
            if (!v) return 2;
            if (!parsePidList(*v, opts.pids)) {
                say(err, "forge ps: invalid --pid value: " + std::string(*v) + "\n");
                return 2;
            }
        } else if (a == "--name") {
            auto v = needVal(a);
            if (!v) return 2;
            opts.name = std::string(*v);
        } else if (a == "--cmd") {
            auto v = needVal(a);
            if (!v) return 2;
            opts.cmd = std::string(*v);
        } else if (a == "--port") {
            auto v = needVal(a);
            if (!v) return 2;
            auto p = parsePort(*v);
            if (!p) {
                say(err, "forge ps: invalid --port (expected 1..65535): " + std::string(*v) + "\n");
                return 2;
            }
            opts.port = *p;
        } else if (a == "--listening") {
            opts.listening = true;
        } else if (a == "--user") {
            auto v = needVal(a);
            if (!v) return 2;
            opts.user = std::string(*v);
        } else if (a == "--parent") {
            auto v = needVal(a);
            if (!v) return 2;
            auto p = parseUint32(*v);
            if (!p) {
                say(err, "forge ps: invalid --parent PID: " + std::string(*v) + "\n");
                return 2;
            }
            opts.parent = *p;
        } else if (a == "--descendants") {
            auto v = needVal(a);
            if (!v) return 2;
            auto p = parseUint32(*v);
            if (!p) {
                say(err, "forge ps: invalid --descendants PID: " + std::string(*v) + "\n");
                return 2;
            }
            opts.descendants = *p;
        } else if (a == "--ancestors") {
            auto v = needVal(a);
            if (!v) return 2;
            auto p = parseUint32(*v);
            if (!p) {
                say(err, "forge ps: invalid --ancestors PID: " + std::string(*v) + "\n");
                return 2;
            }
            opts.ancestors = *p;
        } else if (a == "--state") {
            auto v = needVal(a);
            if (!v) return 2;
            if (*v != "running" && *v != "suspended") {
                say(err, "forge ps: invalid --state (expected running or suspended): " + std::string(*v) + "\n");
                return 2;
            }
            opts.state = std::string(*v);
        } else if (a == "--tree") {
            opts.tree = true;
        } else if (a == "--sort") {
            auto v = needVal(a);
            if (!v) return 2;
            if (!isValidSortField(*v)) {
                say(err, "forge ps: invalid --sort field: " + std::string(*v) + "\n");
                return 2;
            }
            opts.sortField = std::string(*v);
        } else if (a == "--asc") {
            if (opts.ascending && !*opts.ascending) {
                say(err, "forge ps: cannot pass both --asc and --desc\n");
                return 2;
            }
            opts.ascending = true;
        } else if (a == "--desc") {
            if (opts.ascending && *opts.ascending) {
                say(err, "forge ps: cannot pass both --asc and --desc\n");
                return 2;
            }
            opts.ascending = false;
        } else if (a == "--top") {
            auto v = needVal(a);
            if (!v) return 2;
            auto n = parseUint64(*v);
            if (!n || *n == 0) {
                say(err, "forge ps: invalid --top (expected positive integer): " + std::string(*v) + "\n");
                return 2;
            }
            opts.top = static_cast<std::size_t>(*n);
        } else if (a == "--sample-ms") {
            auto v = needVal(a);
            if (!v) return 2;
            auto ms = parseUint64(*v);
            if (!ms || *ms < 10 || *ms > 60000) {
                say(err, "forge ps: invalid --sample-ms (expected 10..60000): " + std::string(*v) + "\n");
                return 2;
            }
            opts.sampleMs = *ms;
        } else if (a == "--cwd") {
            opts.includeCwd = true;
        } else if (a == "--fast") {
            opts.fast = true;
        } else if (auto retired = retiredOption("ps", a)) {
            say(err, "forge ps: " + *retired + "\n");
            return 2;
        } else {
            say(err, "forge ps: unknown option '" + std::string(a) + "'\n");
            return 2;
        }
    }

    PsSnapshotRequest req{ opts.fast, opts.includeCwd };
    PsSnapshot snap;
    if (opts.sampleMs) {
        PsSnapshotRequest baseReq{ true, false };
        auto t0 = std::chrono::steady_clock::now();
        auto first = backend.snapshot(baseReq);
        if (!first) {
            say(err, "forge ps: " + first.error() + "\n");
            return 1;
        }
        backend.sleepMs(*opts.sampleMs);
        auto second = backend.snapshot(req);
        auto t1 = std::chrono::steady_clock::now();
        if (!second) {
            say(err, "forge ps: " + second.error() + "\n");
            return 1;
        }
        auto wallNs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        if (wallNs == 0)
            wallNs = (*opts.sampleMs) * 1'000'000ULL;
        applyPsDelta(*second, *first, wallNs);
        second->sampleMs = *opts.sampleMs;
        snap = std::move(*second);
    } else {
        auto s = backend.snapshot(req);
        if (!s) {
            say(err, "forge ps: " + s.error() + "\n");
            return 1;
        }
        snap = std::move(*s);
    }

    auto byPid = indexByPid(snap.processes);

    std::unordered_set<std::uint32_t> pidSet(opts.pids.begin(), opts.pids.end());
    std::unordered_set<std::uint32_t> descSet;
    if (opts.descendants) {
        auto trav = collectDescendants(*opts.descendants, snap.processes);
        for (const PsProcess* p : trav.preOrder)
            descSet.insert(p->pid);
    }
    std::unordered_set<std::uint32_t> ancSet;
    if (opts.ancestors)
        ancSet = collectAncestors(*opts.ancestors, byPid);

    std::vector<PsProcess> matched;
    matched.reserve(snap.processes.size());
    for (const PsProcess& p : snap.processes) {
        if (!pidSet.empty() && !pidSet.contains(p.pid))
            continue;
        if (opts.name && !processMatchesName(p, *opts.name))
            continue;
        if (opts.cmd && (!p.commandLine || !containsIgnoreCase(*p.commandLine, *opts.cmd)))
            continue;
        if (opts.port && !processMatchesPort(p, *opts.port))
            continue;
        if (opts.listening && p.ports.empty())
            continue;
        if (opts.user && (!p.user || !containsIgnoreCase(*p.user, *opts.user)))
            continue;
        if (opts.state && p.state != *opts.state)
            continue;
        if (opts.parent) {
            const PsProcess* par = findValidParent(p, byPid);
            if (!par || par->pid != *opts.parent)
                continue;
        }
        if (opts.descendants && !descSet.contains(p.pid))
            continue;
        if (opts.ancestors && !ancSet.contains(p.pid))
            continue;
        matched.push_back(p);
    }

    std::string sortField = opts.sortField.value_or(opts.sampleMs ? "cpu" : "pid");
    bool ascending = opts.ascending.value_or(defaultSortAscending(sortField));
    std::size_t matchedCount = matched.size();

    if (opts.tree) {
        matched = buildTreeOrder(std::move(matched), sortField, ascending);
    } else {
        std::sort(matched.begin(), matched.end(), [&](const PsProcess& a, const PsProcess& b) {
            return compareProcesses(a, b, sortField, ascending);
        });
    }
    if (opts.top && matched.size() > *opts.top)
        matched.resize(*opts.top);

    JsonWriter json;
    writeSnapshotJson(json, snap, matched, matchedCount, opts.tree);
    say(out, json.text());
    say(out, "\n");
    return 0;
}

int runAction(std::string_view action, std::span<const std::string_view> args, Sink out, Sink err,
              const PsBackend& backend)
{
    std::vector<std::uint32_t> explicitPids;
    std::optional<std::string> nameFilter;
    std::optional<std::uint16_t> portFilter;
    std::optional<std::string> priorityClass;
    bool tree = false;
    bool gracefulFlag = false;
    bool forceFlag = false;
    std::uint64_t timeoutMs = 3000;
    std::optional<std::uint64_t> expectedCreateTime;
    bool dryRun = false;
    bool yes = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        auto needVal = [&](std::string_view flag) -> std::optional<std::string_view> {
            if (i + 1 >= args.size()) {
                say(err, "forge ps: " + std::string(flag) + " requires a value\n");
                return std::nullopt;
            }
            return args[++i];
        };
        if (a == "--help" || a == "-h") {
            sayHelp(out, psUsage());
            return 0;
        } else if (a == "--pid") {
            auto v = needVal(a);
            if (!v) return 2;
            if (!parsePidList(*v, explicitPids)) {
                say(err, "forge ps: invalid --pid value: " + std::string(*v) + "\n");
                return 2;
            }
        } else if (a == "--name") {
            auto v = needVal(a);
            if (!v) return 2;
            nameFilter = std::string(*v);
        } else if (a == "--port") {
            auto v = needVal(a);
            if (!v) return 2;
            auto p = parsePort(*v);
            if (!p) {
                say(err, "forge ps: invalid --port (expected 1..65535): " + std::string(*v) + "\n");
                return 2;
            }
            portFilter = *p;
        } else if (a == "--tree") {
            tree = true;
        } else if (a == "--graceful" && action == "kill") {
            gracefulFlag = true;
        } else if (a == "--force" && action == "kill") {
            forceFlag = true;
        } else if (a == "--timeout-ms" && action == "kill") {
            auto v = needVal(a);
            if (!v) return 2;
            auto ms = parseUint64(*v);
            if (!ms || *ms > 600000) {
                say(err, "forge ps: invalid --timeout-ms (expected 0..600000): " + std::string(*v) + "\n");
                return 2;
            }
            timeoutMs = *ms;
        } else if (a == "--create-time") {
            auto v = needVal(a);
            if (!v) return 2;
            auto ct = parseUint64(*v);
            if (!ct) {
                say(err, "forge ps: invalid --create-time: " + std::string(*v) + "\n");
                return 2;
            }
            expectedCreateTime = *ct;
        } else if (a == "--dry-run") {
            dryRun = true;
        } else if (a == "--yes") {
            yes = true;
        } else if (auto retired = retiredOption("ps " + std::string(action), a)) {
            say(err, "forge ps " + std::string(action) + ": " + *retired + "\n");
            return 2;
        } else if (a.starts_with("--")) {
            say(err, "forge ps: unknown option '" + std::string(a) + "' for " + std::string(action) + "\n");
            return 2;
        } else if (action == "priority" && isValidPriorityClass(a)) {
            if (priorityClass) {
                say(err, "forge ps: duplicate priority class '" + std::string(a) + "'\n");
                return 2;
            }
            priorityClass = std::string(a);
        } else if (parsePidList(a, explicitPids)) {
        } else {
            say(err, "forge ps: invalid argument '" + std::string(a) + "' for " + std::string(action) + "\n");
            return 2;
        }
    }

    if (action == "priority" && !priorityClass) {
        say(err, "forge ps: priority requires a class (idle|below_normal|normal|above_normal|high|realtime)\n");
        return 2;
    }

    bool hasBulkSelector = nameFilter.has_value() || portFilter.has_value();
    if (explicitPids.empty() && !hasBulkSelector) {
        say(err, "forge ps: " + std::string(action) + " requires a PID, --name, or --port\n");
        return 2;
    }
    if (!explicitPids.empty() && hasBulkSelector) {
        say(err, "forge ps: give PIDs or --name/--port, not both\n");
        return 2;
    }
    if (expectedCreateTime && (hasBulkSelector || explicitPids.size() != 1)) {
        say(err, "forge ps: --create-time requires a single explicit PID\n");
        return 2;
    }

    bool doGraceful = gracefulFlag || !forceFlag;
    bool doForce = forceFlag;

    auto snapExp = backend.snapshot(PsSnapshotRequest{ false, false });
    if (!snapExp) {
        say(err, "forge ps: " + snapExp.error() + "\n");
        return 1;
    }
    const PsSnapshot& snap = *snapExp;
    auto byPid = indexByPid(snap.processes);

    std::unordered_set<std::uint32_t> protectedPids = { 0u, 4u };
    std::uint32_t self = backend.selfPid ? backend.selfPid() : 0u;
    if (self != 0) {
        protectedPids.insert(self);
        auto selfAnc = collectAncestors(self, byPid);
        protectedPids.insert(selfAnc.begin(), selfAnc.end());
    }

    auto protectedReason = [&](std::uint32_t pid) -> std::string {
        if (pid == 0 || pid == 4)
            return "refused: critical system process (pid " + std::to_string(pid) + ")";
        if (pid == self)
            return "refused: current forge process";
        return "refused: ancestor of current forge process";
    };

    struct PlannedTarget {
        std::uint32_t pid = 0;
        const PsProcess* proc = nullptr;
        bool isRoot = false;
    };
    std::vector<PlannedTarget> rootTargets;
    std::unordered_set<std::uint32_t> seenRoots;
    if (!explicitPids.empty()) {
        for (std::uint32_t pid : explicitPids) {
            if (!seenRoots.insert(pid).second)
                continue;
            auto it = byPid.find(pid);
            rootTargets.push_back(PlannedTarget{ pid, it != byPid.end() ? it->second : nullptr, true });
        }
    } else {
        for (const PsProcess& p : snap.processes) {
            if (nameFilter && !processMatchesName(p, *nameFilter))
                continue;
            if (portFilter && !processMatchesPort(p, *portFilter))
                continue;
            if (seenRoots.insert(p.pid).second)
                rootTargets.push_back(PlannedTarget{ p.pid, &p, true });
        }
    }

    std::vector<PlannedTarget> preOrder;
    std::vector<PlannedTarget> postOrder;
    std::unordered_set<std::uint32_t> seenExpanded;
    for (const PlannedTarget& rt : rootTargets) {
        if (!tree || !rt.proc) {
            if (seenExpanded.insert(rt.pid).second) {
                preOrder.push_back(rt);
                postOrder.push_back(rt);
            }
            continue;
        }
        auto trav = collectDescendants(rt.pid, snap.processes);
        for (const PsProcess* p : trav.preOrder) {
            if (seenExpanded.insert(p->pid).second)
                preOrder.push_back(PlannedTarget{ p->pid, p, p->pid == rt.pid });
        }
        for (const PsProcess* p : trav.postOrder) {
            postOrder.push_back(PlannedTarget{ p->pid, p, p->pid == rt.pid });
        }
    }
    {
        std::unordered_set<std::uint32_t> seenPost;
        std::vector<PlannedTarget> dedupPost;
        for (const PlannedTarget& t : postOrder)
            if (seenPost.insert(t.pid).second)
                dedupPost.push_back(t);
        postOrder = std::move(dedupPost);
    }

    auto writeActionJson = [&](const std::vector<PsActionResult>& results) {
        JsonWriter json;
        json.beginObject();
        json.key("action").string(action);
        json.key("dryRun").boolean(dryRun);
        if (action == "kill") {
            json.key("graceful").boolean(doGraceful);
            json.key("force").boolean(doForce);
        }
        if (action == "priority" && priorityClass)
            json.key("priorityClass").string(*priorityClass);
        json.key("tree").boolean(tree);
        json.key("results").beginArray();
        for (const PsActionResult& r : results) {
            json.beginObject();
            json.key("pid").integer(r.pid);
            json.key("ppid").integer(r.ppid);
            json.key("name").string(r.name);
            json.key("createTime").integer(r.createTime);
            json.key("status").string(r.status);
            json.key("detail").string(r.detail);
            json.endObject();
        }
        json.endArray();
        json.endObject();
        say(out, json.text());
        say(out, "\n");
    };

    if (preOrder.empty()) {
        say(err, "forge ps: " + std::string(action) + ": no matching processes\n");
        writeActionJson({});
        return 1;
    }

    if (hasBulkSelector && preOrder.size() > 1 && !yes && !dryRun) {
        std::vector<PsActionResult> preview;
        for (const PlannedTarget& t : preOrder) {
            PsActionResult r;
            r.pid = t.pid;
            if (t.proc) {
                r.ppid = t.proc->ppid;
                r.name = t.proc->name;
                r.createTime = t.proc->createTime;
            }
            if (protectedPids.contains(t.pid)) {
                r.status = "refused";
                r.detail = protectedReason(t.pid);
            } else {
                r.status = "confirmation_required";
                r.detail = "bulk selector matched " + std::to_string(preOrder.size()) +
                           " processes; pass --yes to execute or --dry-run to preview";
            }
            preview.push_back(std::move(r));
        }
        say(err, "forge ps: " + std::string(action) + " matched " + std::to_string(preOrder.size()) +
                     " processes; pass --yes to execute or --dry-run to preview\n");
        writeActionJson(preview);
        return 2;
    }

    const std::vector<PlannedTarget>& execOrder = (action == "kill" || action == "resume") ? postOrder : preOrder;

    if (action == "kill" && tree && doForce && !dryRun && backend.suspend) {
        bool rootValid = true;
        if (expectedCreateTime) {
            for (const PlannedTarget& t : preOrder)
                if (t.isRoot && (!t.proc || t.proc->createTime != *expectedCreateTime))
                    rootValid = false;
        }
        if (rootValid) {
            for (const PlannedTarget& t : preOrder) {
                if (!t.proc || protectedPids.contains(t.pid))
                    continue;
                backend.suspend(*t.proc, t.proc->createTime);
            }
        }
    }

    std::vector<PsActionResult> results;
    results.reserve(execOrder.size());
    bool allOk = true;

    for (const PlannedTarget& t : execOrder) {
        if (protectedPids.contains(t.pid)) {
            PsActionResult r;
            r.pid = t.pid;
            if (t.proc) {
                r.ppid = t.proc->ppid;
                r.name = t.proc->name;
                r.createTime = t.proc->createTime;
            }
            r.status = "refused";
            r.detail = protectedReason(t.pid);
            results.push_back(std::move(r));
            allOk = false;
            continue;
        }
        if (!t.proc) {
            PsActionResult r;
            r.pid = t.pid;
            r.status = (action == "kill") ? "already_exited" : "not_found";
            r.detail = "process not found";
            results.push_back(std::move(r));
            allOk = false;
            continue;
        }
        if (expectedCreateTime && t.isRoot && t.proc->createTime != *expectedCreateTime) {
            PsActionResult r{ t.pid, t.proc->ppid, t.proc->name, t.proc->createTime, "pid_reused",
                              "expected createTime " + std::to_string(*expectedCreateTime) + ", found " +
                                  std::to_string(t.proc->createTime) };
            results.push_back(std::move(r));
            allOk = false;
            continue;
        }
        if (dryRun) {
            results.push_back(PsActionResult{ t.pid, t.proc->ppid, t.proc->name, t.proc->createTime, "would_act", "" });
            continue;
        }

        std::optional<std::uint64_t> ctGuard =
            (expectedCreateTime && t.isRoot) ? expectedCreateTime : std::optional<std::uint64_t>(t.proc->createTime);
        PsActionResult res;
        if (action == "kill")
            res = backend.kill(*t.proc, doGraceful, doForce, timeoutMs, ctGuard);
        else if (action == "suspend")
            res = backend.suspend(*t.proc, ctGuard);
        else if (action == "resume")
            res = backend.resume(*t.proc, ctGuard);
        else
            res = backend.setPriority(*t.proc, *priorityClass, ctGuard);

        if (res.status != "ok")
            allOk = false;
        results.push_back(std::move(res));
    }

    writeActionJson(results);
    return allOk ? 0 : 1;
}

int runWait(std::span<const std::string_view> args, Sink out, Sink err, const PsBackend& backend)
{
    std::vector<std::uint32_t> pids;
    std::optional<std::uint64_t> timeoutMs;
    std::optional<std::uint64_t> expectedCreateTime;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        auto needVal = [&](std::string_view flag) -> std::optional<std::string_view> {
            if (i + 1 >= args.size()) {
                say(err, "forge ps: " + std::string(flag) + " requires a value\n");
                return std::nullopt;
            }
            return args[++i];
        };
        if (a == "--help" || a == "-h") {
            sayHelp(out, psUsage());
            return 0;
        } else if (a == "--pid") {
            auto v = needVal(a);
            if (!v) return 2;
            if (!parsePidList(*v, pids)) {
                say(err, "forge ps: invalid --pid value: " + std::string(*v) + "\n");
                return 2;
            }
        } else if (a == "--timeout-ms") {
            auto v = needVal(a);
            if (!v) return 2;
            auto ms = parseUint64(*v);
            if (!ms) {
                say(err, "forge ps: invalid --timeout-ms: " + std::string(*v) + "\n");
                return 2;
            }
            timeoutMs = *ms;
        } else if (a == "--create-time") {
            auto v = needVal(a);
            if (!v) return 2;
            auto ct = parseUint64(*v);
            if (!ct) {
                say(err, "forge ps: invalid --create-time: " + std::string(*v) + "\n");
                return 2;
            }
            expectedCreateTime = *ct;
        } else if (auto retired = retiredOption("ps wait", a)) {
            say(err, "forge ps wait: " + *retired + "\n");
            return 2;
        } else if (a.starts_with("--")) {
            say(err, "forge ps: unknown option '" + std::string(a) + "' for wait\n");
            return 2;
        } else if (!parsePidList(a, pids)) {
            say(err, "forge ps: invalid PID for wait: " + std::string(a) + "\n");
            return 2;
        }
    }

    if (pids.empty()) {
        say(err, "forge ps: wait requires at least one PID\n");
        return 2;
    }
    if (expectedCreateTime && pids.size() != 1) {
        say(err, "forge ps: --create-time requires a single PID\n");
        return 2;
    }

    std::vector<PsWaitResult> results;
    bool allExited = true;
    for (std::uint32_t pid : pids) {
        PsWaitResult r = backend.wait(pid, timeoutMs, expectedCreateTime);
        if (r.status != "exited" && r.status != "already_exited")
            allExited = false;
        results.push_back(std::move(r));
    }

    JsonWriter json;
    json.beginObject();
    json.key("action").string("wait");
    json.key("results").beginArray();
    for (const PsWaitResult& r : results) {
        json.beginObject();
        json.key("pid").integer(r.pid);
        json.key("createTime").integer(r.createTime);
        json.key("status").string(r.status);
        json.key("exitCode");
        if (r.exitCode)
            json.integer(*r.exitCode);
        else
            json.null();
        json.key("elapsedMs").integer(r.elapsedMs);
        json.key("detail").string(r.detail);
        json.endObject();
    }
    json.endArray();
    json.endObject();
    say(out, json.text());
    say(out, "\n");
    return allExited ? 0 : 1;
}

std::string formatBytesShort(std::uint64_t bytes)
{
    char buf[32];
    if (bytes >= 1024ULL * 1024 * 1024)
        std::snprintf(buf, sizeof(buf), "%.1fG", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024)
        std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(bytes) / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)
        std::snprintf(buf, sizeof(buf), "%.0fK", static_cast<double>(bytes) / 1024.0);
    else
        std::snprintf(buf, sizeof(buf), "%lluB", static_cast<unsigned long long>(bytes));
    return buf;
}

std::string formatPortsShort(const PsProcess& p)
{
    if (p.ports.empty())
        return p.establishedTcpCount > 0 ? ("est:" + std::to_string(p.establishedTcpCount)) : "-";
    std::string out;
    for (std::size_t i = 0; i < p.ports.size() && i < 3; ++i) {
        if (!out.empty()) out += ',';
        out += std::to_string(p.ports[i].localPort);
    }
    if (p.ports.size() > 3)
        out += "+";
    return out;
}

std::string clipFit(std::string_view s, std::size_t width)
{
    if (width == 0)
        return {};
    std::string out;
    out.reserve(std::min(s.size(), width));
    for (char c : s) {
        if (out.size() >= width)
            break;
        unsigned char uc = static_cast<unsigned char>(c);
        out.push_back(uc < 32 || uc == 127 ? ' ' : c);
    }
    return out;
}

std::string padRight(std::string_view s, std::size_t width)
{
    std::string out = clipFit(s, width);
    if (out.size() < width)
        out.append(width - out.size(), ' ');
    return out;
}

std::string padLeft(std::string_view s, std::size_t width)
{
    std::string out = clipFit(s, width);
    if (out.size() < width)
        return std::string(width - out.size(), ' ') + out;
    return out;
}

std::vector<PsProcess> filterAndOrderForTop(const PsSnapshot& snapshot, const PsTopState& state)
{
    std::optional<std::uint16_t> filterAsPort = parsePort(state.filter);
    std::vector<PsProcess> matched;
    matched.reserve(snapshot.processes.size());
    for (const PsProcess& p : snapshot.processes) {
        if (state.portFilter && !processMatchesPort(p, *state.portFilter))
            continue;
        if (!state.filter.empty()) {
            bool ok = processMatchesName(p, state.filter) ||
                      (p.commandLine && containsIgnoreCase(*p.commandLine, state.filter)) ||
                      (filterAsPort && processMatchesPort(p, *filterAsPort));
            if (!ok)
                continue;
        }
        matched.push_back(p);
    }
    if (state.treeMode)
        return buildTreeOrder(std::move(matched), state.sortField, state.ascending);
    std::sort(matched.begin(), matched.end(), [&](const PsProcess& a, const PsProcess& b) {
        return compareProcesses(a, b, state.sortField, state.ascending);
    });
    return matched;
}

int runTopOnce(const PsTopState& initialState, int width, int height, std::uint64_t sampleMs, Sink out, Sink err,
               const PsBackend& backend)
{
    PsTopState state = initialState;
    PsSnapshot snap;
    if (sampleMs >= 10) {
        auto t0 = std::chrono::steady_clock::now();
        auto first = backend.snapshot(PsSnapshotRequest{ true, false });
        if (!first) {
            say(err, "forge ps: " + first.error() + "\n");
            return 1;
        }
        backend.sleepMs(sampleMs);
        auto second = backend.snapshot(PsSnapshotRequest{ false, false });
        auto t1 = std::chrono::steady_clock::now();
        if (!second) {
            say(err, "forge ps: " + second.error() + "\n");
            return 1;
        }
        auto wallNs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        if (wallNs == 0)
            wallNs = sampleMs * 1'000'000ULL;
        applyPsDelta(*second, *first, wallNs);
        second->sampleMs = sampleMs;
        snap = std::move(*second);
    } else {
        auto s = backend.snapshot(PsSnapshotRequest{ false, false });
        if (!s) {
            say(err, "forge ps: " + s.error() + "\n");
            return 1;
        }
        snap = std::move(*s);
    }

    std::string frame = renderPsTopFrame(snap, state, width, height, out.colorHelp);
    say(out, frame);
    return 0;
}

#ifdef _WIN32
int runTopInteractiveWin32(PsTopState& state, Sink err, const PsBackend& backend);
#endif

int runTop(std::span<const std::string_view> args, Sink out, Sink err, const PsBackend& backend)
{
    PsTopState state;
    bool once = false;
    int width = 120;
    int height = 30;
    std::optional<bool> ascending;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        auto needVal = [&](std::string_view flag) -> std::optional<std::string_view> {
            if (i + 1 >= args.size()) {
                say(err, "forge ps: " + std::string(flag) + " requires a value\n");
                return std::nullopt;
            }
            return args[++i];
        };
        if (a == "--help" || a == "-h") {
            sayHelp(out, psUsage());
            return 0;
        } else if (a == "--once") {
            once = true;
        } else if (a == "--interval-ms") {
            auto v = needVal(a);
            if (!v) return 2;
            auto ms = parseUint64(*v);
            if (!ms || (*ms != 0 && (*ms < 100 || *ms > 60000))) {
                say(err, "forge ps: invalid --interval-ms (expected 0 or 100..60000): " + std::string(*v) + "\n");
                return 2;
            }
            state.intervalMs = *ms;
        } else if (a == "--sort") {
            auto v = needVal(a);
            if (!v) return 2;
            if (!isValidSortField(*v)) {
                say(err, "forge ps: invalid --sort field: " + std::string(*v) + "\n");
                return 2;
            }
            state.sortField = std::string(*v);
        } else if (a == "--asc") {
            if (ascending && !*ascending) {
                say(err, "forge ps: cannot pass both --asc and --desc\n");
                return 2;
            }
            ascending = true;
        } else if (a == "--desc") {
            if (ascending && *ascending) {
                say(err, "forge ps: cannot pass both --asc and --desc\n");
                return 2;
            }
            ascending = false;
        } else if (a == "--name") {
            auto v = needVal(a);
            if (!v) return 2;
            state.filter = std::string(*v);
        } else if (a == "--port") {
            auto v = needVal(a);
            if (!v) return 2;
            auto p = parsePort(*v);
            if (!p) {
                say(err, "forge ps: invalid --port (expected 1..65535): " + std::string(*v) + "\n");
                return 2;
            }
            state.portFilter = *p;
        } else if (a == "--tree") {
            state.treeMode = true;
        } else if (a == "--width") {
            auto v = needVal(a);
            if (!v) return 2;
            auto w = parseUint32(*v);
            if (!w || *w < 40 || *w > 1000) {
                say(err, "forge ps: invalid --width (expected 40..1000): " + std::string(*v) + "\n");
                return 2;
            }
            width = static_cast<int>(*w);
        } else if (a == "--height") {
            auto v = needVal(a);
            if (!v) return 2;
            auto h = parseUint32(*v);
            if (!h || *h < 6 || *h > 500) {
                say(err, "forge ps: invalid --height (expected 6..500): " + std::string(*v) + "\n");
                return 2;
            }
            height = static_cast<int>(*h);
        } else if (auto retired = retiredOption("ps top", a)) {
            say(err, "forge ps top: " + *retired + "\n");
            return 2;
        } else {
            say(err, "forge ps: unknown option '" + std::string(a) + "' for top\n");
            return 2;
        }
    }

    state.ascending = ascending.value_or(defaultSortAscending(state.sortField));
    if (once) {
        std::uint64_t sampleMs = state.intervalMs == 0 ? 0 : std::min<std::uint64_t>(state.intervalMs, 250);
        return runTopOnce(state, width, height, sampleMs, out, err, backend);
    }

#ifdef _WIN32
    return runTopInteractiveWin32(state, err, backend);
#else
    say(err, "forge ps: interactive top mode is Windows only (use --once for headless rendering)\n");
    return 1;
#endif
}

} // namespace

void applyPsDelta(PsSnapshot& after, const PsSnapshot& before, std::uint64_t elapsedWallNs)
{
    if (elapsedWallNs == 0)
        return;

    auto beforeByPid = indexByPid(before.processes);
    double wallSec = static_cast<double>(elapsedWallNs) / 1e9;
    double capacityNs =
        static_cast<double>(elapsedWallNs) * static_cast<double>(std::max<std::uint32_t>(1, after.logicalProcessors));

    for (PsProcess& p : after.processes) {
        if (p.pid == 0) {
            // PID 0 ("System Idle Process") counts idle time, not CPU consumption; system-wide
            // busy CPU is already reported in summary.systemCpuPercent.
            p.cpuPercent.reset();
            p.ioReadBytesPerSec.reset();
            p.ioWriteBytesPerSec.reset();
            continue;
        }
        auto it = beforeByPid.find(p.pid);
        if (it == beforeByPid.end() || it->second->createTime != p.createTime) {
            p.cpuPercent.reset();
            p.ioReadBytesPerSec.reset();
            p.ioWriteBytesPerSec.reset();
            continue;
        }
        const PsProcess& prev = *it->second;
        std::uint64_t dKernel = p.cpuKernelNs >= prev.cpuKernelNs ? (p.cpuKernelNs - prev.cpuKernelNs) : 0;
        std::uint64_t dUser = p.cpuUserNs >= prev.cpuUserNs ? (p.cpuUserNs - prev.cpuUserNs) : 0;
        p.cpuPercent = std::clamp((static_cast<double>(dKernel + dUser) / capacityNs) * 100.0, 0.0, 100.0);

        std::uint64_t dRead = p.ioReadBytes >= prev.ioReadBytes ? (p.ioReadBytes - prev.ioReadBytes) : 0;
        std::uint64_t dWrite = p.ioWriteBytes >= prev.ioWriteBytes ? (p.ioWriteBytes - prev.ioWriteBytes) : 0;
        p.ioReadBytesPerSec = static_cast<double>(dRead) / wallSec;
        p.ioWriteBytesPerSec = static_cast<double>(dWrite) / wallSec;
    }

    if (after.systemKernelNs >= before.systemKernelNs && after.systemUserNs >= before.systemUserNs &&
        after.systemIdleNs >= before.systemIdleNs) {
        std::uint64_t dIdle = after.systemIdleNs - before.systemIdleNs;
        std::uint64_t dKernelTotal = after.systemKernelNs - before.systemKernelNs;
        std::uint64_t dKernelBusy = dKernelTotal >= dIdle ? (dKernelTotal - dIdle) : 0;
        std::uint64_t dUser = after.systemUserNs - before.systemUserNs;
        std::uint64_t total = dKernelTotal + dUser;
        if (total > 0) {
            after.systemCpuPercent =
                std::clamp(static_cast<double>(dKernelBusy + dUser) / static_cast<double>(total) * 100.0, 0.0, 100.0);
            after.systemCpuKernelPercent =
                std::clamp(static_cast<double>(dKernelBusy) / static_cast<double>(total) * 100.0, 0.0, 100.0);
            after.systemCpuUserPercent =
                std::clamp(static_cast<double>(dUser) / static_cast<double>(total) * 100.0, 0.0, 100.0);
        }
    }
}

std::string renderPsTopFrame(const PsSnapshot& snapshot, PsTopState& state, int width, int height, bool ansi)
{
    if (width < 40) width = 40;
    if (height < 6) height = 6;
    const std::size_t w = static_cast<std::size_t>(width);

    std::vector<PsProcess> rows = filterAndOrderForTop(snapshot, state);

    std::size_t selIdx = 0;
    bool foundSel = false;
    if (state.selectedPid != 0) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].pid == state.selectedPid) {
                selIdx = i;
                foundSel = true;
                break;
            }
        }
    }
    if (!foundSel) {
        selIdx = 0;
        state.selectedPid = rows.empty() ? 0 : rows[0].pid;
    }

    int detailLines = (state.showDetail && !rows.empty() && height >= 11) ? 5 : 0;
    int headerLines = 3;
    int bodyRows = std::max(1, height - headerLines - detailLines);

    if (selIdx < state.scrollOffset)
        state.scrollOffset = selIdx;
    else if (selIdx >= state.scrollOffset + static_cast<std::size_t>(bodyRows))
        state.scrollOffset = selIdx - static_cast<std::size_t>(bodyRows) + 1;
    if (rows.size() <= static_cast<std::size_t>(bodyRows))
        state.scrollOffset = 0;

    std::uint64_t totalThreads = 0, totalHandles = 0;
    for (const PsProcess& p : snapshot.processes) {
        totalThreads += p.threads;
        totalHandles += p.handles;
    }

    std::string out;
    out.reserve(static_cast<std::size_t>(width * height + 512));
    if (ansi)
        out += "\x1b[H";

    auto emitLine = [&](std::string_view line, const char* prefix = nullptr) {
        if (ansi && prefix)
            out += prefix;
        out += padRight(line, w);
        if (ansi && prefix)
            out += "\x1b[0m";
        if (ansi)
            out += "\x1b[K";
        out += '\n';
    };

    char cpuText[64];
    if (snapshot.systemCpuPercent) {
        std::snprintf(cpuText, sizeof(cpuText), "CPU %5.1f%% (u%.1f%% k%.1f%%)", *snapshot.systemCpuPercent,
                      snapshot.systemCpuUserPercent.value_or(0.0), snapshot.systemCpuKernelPercent.value_or(0.0));
    } else {
        std::snprintf(cpuText, sizeof(cpuText), "CPU   --");
    }
    std::uint64_t usedMem = snapshot.systemMemoryBytes >= snapshot.availableMemoryBytes
                                ? (snapshot.systemMemoryBytes - snapshot.availableMemoryBytes)
                                : 0;
    char hdr[256];
    std::snprintf(hdr, sizeof(hdr), "forge ps top | %s | MEM %s/%s | Procs %zu Thr %llu Hdl %llu | Sort:%s(%s)%s%s",
                  cpuText, formatBytesShort(usedMem).c_str(), formatBytesShort(snapshot.systemMemoryBytes).c_str(),
                  snapshot.processes.size(), static_cast<unsigned long long>(totalThreads),
                  static_cast<unsigned long long>(totalHandles), state.sortField.c_str(),
                  state.ascending ? "asc" : "desc", state.treeMode ? " [TREE]" : "",
                  state.paused ? " [PAUSED]" : "");
    emitLine(hdr, "\x1b[1;36m");

    std::string bar;
    if (!state.promptMode.empty() && !rows.empty()) {
        const PsProcess& sel = rows[selIdx];
        if (state.promptMode == "kill")
            bar = "Kill PID " + std::to_string(sel.pid) + " (" + sel.name +
                  ")? [y]graceful [f]force [t]force-tree [n]cancel";
        else if (state.promptMode == "suspend")
            bar = std::string(sel.state == "suspended" ? "Resume" : "Suspend") + " PID " + std::to_string(sel.pid) +
                  " (" + sel.name + ")? [y]confirm [n]cancel";
        else if (state.promptMode == "priority")
            bar = "Priority PID " + std::to_string(sel.pid) +
                  ": [1]idle [2]below [3]normal [4]above [5]high [n]cancel";
    } else if (state.filterEditing) {
        bar = "Filter: /" + state.filter + "_ (Enter to apply, Esc to clear)";
    } else if (!state.statusMessage.empty()) {
        bar = state.statusMessage;
    } else {
        bar = "q:quit j/k:move c/m/i/p/n:sort r:rev t:tree /:filter Enter:detail K:kill S:susp P:prio Space:pause";
        if (!state.filter.empty())
            bar = "Filter:/" + state.filter + " | " + bar;
    }
    emitLine(bar, state.promptMode.empty() ? "\x1b[2m" : "\x1b[1;33m");

    const std::size_t colPid = 7;
    const std::size_t colName = 22;
    const std::size_t colCpu = 6;
    const std::size_t colMem = 8;
    const std::size_t colCommit = 8;
    const std::size_t colIo = 8;
    const std::size_t colThr = 5;
    const std::size_t colHdl = 6;
    const std::size_t colPorts = 11;
    const std::size_t fixedCols = colPid + 1 + colName + 1 + colCpu + 1 + colMem + 1 + colCommit + 1 + colIo + 1 +
                                  colThr + 1 + colHdl + 1 + colPorts + 1;
    const std::size_t colCmd = w > fixedCols ? (w - fixedCols) : 0;

    std::string colHdr = padLeft("PID", colPid) + " " + padRight("NAME", colName) + " " + padLeft("CPU%", colCpu) + " " +
                         padLeft("MEM", colMem) + " " + padLeft("COMMIT", colCommit) + " " + padLeft("IO/s", colIo) +
                         " " + padLeft("THR", colThr) + " " + padLeft("HDL", colHdl) + " " +
                         padRight("PORTS", colPorts);
    if (colCmd > 0)
        colHdr += " " + padRight("COMMAND", colCmd);
    emitLine(colHdr, "\x1b[1;37;44m");

    for (int r = 0; r < bodyRows; ++r) {
        std::size_t idx = state.scrollOffset + static_cast<std::size_t>(r);
        if (idx >= rows.size()) {
            emitLine("");
            continue;
        }
        const PsProcess& p = rows[idx];
        std::string nameCol;
        if (state.treeMode && p.treeDepth > 0) {
            std::size_t indent = std::min<std::size_t>(p.treeDepth - 1, 5) * 2;
            nameCol.append(indent, ' ');
            nameCol += "|-";
        }
        nameCol += p.name;
        if (p.state == "suspended")
            nameCol += " [S]";

        char cpuCell[16];
        if (p.cpuPercent)
            std::snprintf(cpuCell, sizeof(cpuCell), "%5.1f", *p.cpuPercent);
        else
            std::snprintf(cpuCell, sizeof(cpuCell), "    -");

        std::string ioCell = "-";
        if (p.ioReadBytesPerSec || p.ioWriteBytesPerSec) {
            auto rate = static_cast<std::uint64_t>(p.ioReadBytesPerSec.value_or(0.0) + p.ioWriteBytesPerSec.value_or(0.0));
            ioCell = formatBytesShort(rate);
        }

        std::string line = padLeft(std::to_string(p.pid), colPid) + " " + padRight(nameCol, colName) + " " +
                           padLeft(cpuCell, colCpu) + " " + padLeft(formatBytesShort(p.privateWorkingSetBytes), colMem) +
                           " " + padLeft(formatBytesShort(p.commitBytes), colCommit) + " " + padLeft(ioCell, colIo) +
                           " " + padLeft(std::to_string(p.threads), colThr) + " " +
                           padLeft(std::to_string(p.handles), colHdl) + " " + padRight(formatPortsShort(p), colPorts);
        if (colCmd > 0) {
            std::string_view cmdText = p.commandLine ? std::string_view(*p.commandLine)
                                                     : (p.exe ? std::string_view(*p.exe) : std::string_view(p.accessDenied ? "<access denied>" : ""));
            line += " " + padRight(cmdText, colCmd);
        }
        const char* style = nullptr;
        if (idx == selIdx)
            style = "\x1b[7m";
        else if (p.state == "suspended")
            style = "\x1b[33m";
        else if (p.cpuPercent && *p.cpuPercent >= 25.0)
            style = "\x1b[31m";
        emitLine(line, style);
    }

    if (detailLines > 0) {
        const PsProcess& sel = rows[selIdx];
        emitLine(std::string(w, '-'), "\x1b[2m");
        std::string d1 = "PID " + std::to_string(sel.pid) + " (PPID " + std::to_string(sel.ppid) + ") " + sel.name +
                         " | state=" + sel.state + " | prio=" + sel.priorityClass.value_or("?") +
                         " | user=" + sel.user.value_or(sel.accessDenied ? "<denied>" : "?") +
                         (sel.elevated ? (*sel.elevated ? " [elevated]" : "") : "") +
                         " | integrity=" + sel.integrity.value_or("?");
        emitLine(d1, "\x1b[1m");
        emitLine("exe: " + sel.exe.value_or("<unavailable>"));
        emitLine("cmd: " + sel.commandLine.value_or("<unavailable>"));
        std::string portDetail;
        for (const PsPort& sp : sel.ports) {
            if (!portDetail.empty()) portDetail += ", ";
            portDetail += sp.proto + ":" + sp.localAddr + ":" + std::to_string(sp.localPort) + "(" + sp.state + ")";
        }
        if (sel.establishedTcpCount > 0) {
            if (!portDetail.empty()) portDetail += "; ";
            portDetail += "estTcp=" + std::to_string(sel.establishedTcpCount);
        }
        emitLine("cwd: " + sel.cwd.value_or("<not queried>") + " | ports: " + (portDetail.empty() ? "none" : portDetail));
    }

    if (ansi)
        out += "\x1b[J";
    return out;
}

bool handlePsTopKey(PsTopState& state, const PsSnapshot& snapshot, std::string_view key, const PsBackend& backend,
                    int pageRows, bool* triggerRefresh)
{
    if (triggerRefresh)
        *triggerRefresh = false;

    std::vector<PsProcess> rows = filterAndOrderForTop(snapshot, state);
    std::size_t selIdx = 0;
    bool hasSel = false;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].pid == state.selectedPid) {
            selIdx = i;
            hasSel = true;
            break;
        }
    }
    if (!hasSel && !rows.empty()) {
        selIdx = 0;
        state.selectedPid = rows[0].pid;
        hasSel = true;
    }

    auto invokeGuardedAction = [&](std::vector<std::string> ownedArgs, std::string_view label) {
        std::vector<std::string_view> views(ownedArgs.begin(), ownedArgs.end());
        std::string capOut, capErr;
        auto append = [](void* ctx, std::string_view s) { static_cast<std::string*>(ctx)->append(s); };
        int rc = runPsWithBackend(views, Sink{ &capOut, append }, Sink{ &capErr, append }, backend);
        if (auto doc = parseJson(capOut); doc && doc->get("results") && !doc->get("results")->arrVal.empty()) {
            const JsonValue& r0 = doc->get("results")->arrVal[0];
            std::string st(r0.get("status")->strOr("?"));
            std::string det(r0.get("detail")->strOr(""));
            state.statusMessage = std::string(label) + ": " + st + (det.empty() ? "" : (" (" + det + ")"));
        } else {
            state.statusMessage = std::string(label) + (rc == 0 ? ": ok" : ": failed");
        }
        if (triggerRefresh)
            *triggerRefresh = true;
    };

    // Active confirmation prompt
    if (!state.promptMode.empty()) {
        if (key == "n" || key == "N" || key == "Esc") {
            state.promptMode.clear();
            state.statusMessage = "cancelled";
            return true;
        }
        if (!hasSel) {
            state.promptMode.clear();
            return true;
        }
        const PsProcess& sel = rows[selIdx];
        std::string pidStr = std::to_string(sel.pid);
        std::string ctStr = std::to_string(sel.createTime);

        if (state.promptMode == "kill") {
            if (key == "y" || key == "Y") {
                state.promptMode.clear();
                invokeGuardedAction({ "kill", pidStr, "--create-time", ctStr }, "kill");
            } else if (key == "f" || key == "F") {
                state.promptMode.clear();
                invokeGuardedAction({ "kill", pidStr, "--force", "--create-time", ctStr }, "kill --force");
            } else if (key == "t" || key == "T") {
                state.promptMode.clear();
                invokeGuardedAction({ "kill", pidStr, "--tree", "--force", "--create-time", ctStr }, "kill --tree");
            }
            return true;
        }
        if (state.promptMode == "suspend") {
            if (key == "y" || key == "Y") {
                std::string verb = sel.state == "suspended" ? "resume" : "suspend";
                state.promptMode.clear();
                invokeGuardedAction({ verb, pidStr, "--create-time", ctStr }, verb);
            }
            return true;
        }
        if (state.promptMode == "priority") {
            std::string cls;
            if (key == "1") cls = "idle";
            else if (key == "2") cls = "below_normal";
            else if (key == "3") cls = "normal";
            else if (key == "4") cls = "above_normal";
            else if (key == "5") cls = "high";
            if (!cls.empty()) {
                state.promptMode.clear();
                invokeGuardedAction({ "priority", pidStr, cls, "--create-time", ctStr }, "priority " + cls);
            }
            return true;
        }
        return true;
    }

    // Active filter editing
    if (state.filterEditing) {
        if (key == "Enter") {
            state.filterEditing = false;
        } else if (key == "Esc") {
            state.filterEditing = false;
            state.filter.clear();
        } else if (key == "Backspace") {
            if (!state.filter.empty())
                state.filter.pop_back();
        } else if (key.size() == 1 && static_cast<unsigned char>(key[0]) >= 32 &&
                   static_cast<unsigned char>(key[0]) < 127) {
            state.filter.push_back(key[0]);
        }
        return true;
    }

    state.statusMessage.clear();
    if (key == "q" || key == "Q" || key == "Esc")
        return false;

    auto moveSel = [&](std::int64_t delta) {
        if (rows.empty()) return;
        std::int64_t next = static_cast<std::int64_t>(selIdx) + delta;
        if (next < 0) next = 0;
        if (next >= static_cast<std::int64_t>(rows.size())) next = static_cast<std::int64_t>(rows.size()) - 1;
        state.selectedPid = rows[static_cast<std::size_t>(next)].pid;
    };

    if (key == "j" || key == "Down") moveSel(1);
    else if (key == "k" || key == "Up") moveSel(-1);
    else if (key == "PgDn") moveSel(std::max(1, pageRows));
    else if (key == "PgUp") moveSel(-std::max(1, pageRows));
    else if (key == "Home" && !rows.empty()) state.selectedPid = rows.front().pid;
    else if (key == "End" && !rows.empty()) state.selectedPid = rows.back().pid;
    else if (key == "c") { state.sortField = "cpu"; state.ascending = false; }
    else if (key == "m") { state.sortField = "mem"; state.ascending = false; }
    else if (key == "i") { state.sortField = "io"; state.ascending = false; }
    else if (key == "p") { state.sortField = "pid"; state.ascending = true; }
    else if (key == "n") { state.sortField = "name"; state.ascending = true; }
    else if (key == "r") state.ascending = !state.ascending;
    else if (key == "t") state.treeMode = !state.treeMode;
    else if (key == "/") state.filterEditing = true;
    else if (key == "Enter") state.showDetail = !state.showDetail;
    else if (key == "Space" || key == " ") state.paused = !state.paused;
    else if (key == "+" || key == "=") {
        state.intervalMs = state.intervalMs < 500 ? 500 : std::min<std::uint64_t>(10000, state.intervalMs + 500);
        state.statusMessage = "interval: " + std::to_string(state.intervalMs) + " ms";
    } else if (key == "-") {
        state.intervalMs = state.intervalMs > 500 ? (state.intervalMs - 500) : 250;
        state.statusMessage = "interval: " + std::to_string(state.intervalMs) + " ms";
    } else if (key == "K" && hasSel) {
        state.promptMode = "kill";
    } else if (key == "S" && hasSel) {
        state.promptMode = "suspend";
    } else if (key == "P" && hasSel) {
        state.promptMode = "priority";
    }
    return true;
}

int runPsWithBackend(std::span<const std::string_view> args, Sink out, Sink err, const PsBackend& backend)
{
    if (!args.empty()) {
        std::string_view cmd = args[0];
        if (cmd == "--help" || cmd == "-h") {
            sayHelp(out, psUsage());
            return 0;
        }
        if (cmd == "kill" || cmd == "suspend" || cmd == "resume" || cmd == "priority")
            return runAction(cmd, args.subspan(1), out, err, backend);
        if (cmd == "wait")
            return runWait(args.subspan(1), out, err, backend);
        if (cmd == "top")
            return runTop(args.subspan(1), out, err, backend);
        if (!cmd.starts_with("-")) {
            say(err, "forge ps: unknown subcommand '" + std::string(cmd) + "'\n");
            return 2;
        }
    }
    return runList(args, out, err, backend);
}

#ifdef _WIN32
namespace {

// Full 64-bit SYSTEM_PROCESS_INFORMATION layout verified on Windows 11 26200 (design §2).
struct FullSystemProcessInfo {
    ULONG NextEntryOffset;
    ULONG NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount;
    ULONG NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER KernelTime;
    UNICODE_STRING ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId;
    HANDLE InheritedFromUniqueProcessId;
    ULONG HandleCount;
    ULONG SessionId;
    ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize;
    SIZE_T VirtualSize;
    ULONG PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivatePageCount;
    LARGE_INTEGER ReadOperationCount;
    LARGE_INTEGER WriteOperationCount;
    LARGE_INTEGER OtherOperationCount;
    LARGE_INTEGER ReadTransferCount;
    LARGE_INTEGER WriteTransferCount;
    LARGE_INTEGER OtherTransferCount;
};

struct FullSystemThreadInfo {
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER CreateTime;
    ULONG WaitTime;
    PVOID StartAddress;
    CLIENT_ID ClientId;
    LONG Priority;
    LONG BasePriority;
    ULONG ContextSwitches;
    ULONG ThreadState;
    ULONG WaitReason;
};

constexpr std::uint64_t filetimeUnixEpochTicks = 116444736000000000ULL;

std::uint64_t filetimeToU64(FILETIME ft)
{
    return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | static_cast<std::uint64_t>(ft.dwLowDateTime);
}

std::int64_t filetimeTicksToUnixMs(std::uint64_t ticks)
{
    if (ticks < filetimeUnixEpochTicks)
        return 0;
    return static_cast<std::int64_t>((ticks - filetimeUnixEpochTicks) / 10000ULL);
}

std::optional<std::string> priorityClassToString(DWORD cls)
{
    switch (cls) {
    case IDLE_PRIORITY_CLASS: return "idle";
    case BELOW_NORMAL_PRIORITY_CLASS: return "below_normal";
    case NORMAL_PRIORITY_CLASS: return "normal";
    case ABOVE_NORMAL_PRIORITY_CLASS: return "above_normal";
    case HIGH_PRIORITY_CLASS: return "high";
    case REALTIME_PRIORITY_CLASS: return "realtime";
    default: return std::nullopt;
    }
}

std::optional<DWORD> stringToPriorityClass(std::string_view name)
{
    if (name == "idle") return IDLE_PRIORITY_CLASS;
    if (name == "below_normal") return BELOW_NORMAL_PRIORITY_CLASS;
    if (name == "normal") return NORMAL_PRIORITY_CLASS;
    if (name == "above_normal") return ABOVE_NORMAL_PRIORITY_CLASS;
    if (name == "high") return HIGH_PRIORITY_CLASS;
    if (name == "realtime") return REALTIME_PRIORITY_CLASS;
    return std::nullopt;
}

std::string integrityLevelToString(DWORD rid)
{
    if (rid < SECURITY_MANDATORY_LOW_RID) return "untrusted";
    if (rid < SECURITY_MANDATORY_MEDIUM_RID) return "low";
    if (rid < SECURITY_MANDATORY_MEDIUM_PLUS_RID) return "medium";
    if (rid < SECURITY_MANDATORY_HIGH_RID) return "medium_high";
    if (rid < SECURITY_MANDATORY_SYSTEM_RID) return "high";
    return "system";
}

// Reads current working directory from a native 64-bit process's PEB. WOW64 (32-bit) targets are
// skipped cleanly so 64-bit offsets (PEB+0x20, ProcessParameters+0x38) are never applied to a
// 32-bit PEB.
std::optional<std::string> readSingleProcessCwd(std::uint32_t pid)
{
    if (pid == 0 || pid == 4)
        return std::nullopt;
    Handle h(OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid));
    if (!h)
        return std::nullopt;
    BOOL wow64 = FALSE;
    if (!IsWow64Process(h.value, &wow64) || wow64)
        return std::nullopt;
    PROCESS_BASIC_INFORMATION pbi{};
    ULONG retLen = 0;
    if (NtQueryInformationProcess(h.value, ProcessBasicInformation, &pbi, sizeof(pbi), &retLen) != 0 ||
        !pbi.PebBaseAddress)
        return std::nullopt;
    std::uintptr_t paramsAddr = 0;
    SIZE_T rd = 0;
    if (!ReadProcessMemory(h.value, reinterpret_cast<const char*>(pbi.PebBaseAddress) + 0x20, &paramsAddr,
                           sizeof(paramsAddr), &rd) ||
        rd != sizeof(paramsAddr) || paramsAddr == 0)
        return std::nullopt;
    UNICODE_STRING dosPath{};
    if (!ReadProcessMemory(h.value, reinterpret_cast<const char*>(paramsAddr) + 0x38, &dosPath, sizeof(dosPath), &rd) ||
        rd != sizeof(dosPath))
        return std::nullopt;
    if (!dosPath.Buffer || dosPath.Length == 0 || dosPath.Length > 32768 || (dosPath.Length % sizeof(wchar_t)) != 0)
        return std::nullopt;
    std::wstring wide(dosPath.Length / sizeof(wchar_t), L'\0');
    if (!ReadProcessMemory(h.value, dosPath.Buffer, wide.data(), dosPath.Length, &rd) || rd != dosPath.Length)
        return std::nullopt;
    return utf16ToUtf8(wide);
}

struct NetTables {
    std::unordered_map<std::uint32_t, std::vector<PsPort>> portsByPid;
    std::unordered_map<std::uint32_t, std::uint32_t> establishedTcpByPid;
};

NetTables collectNetworkTables()
{
    NetTables tables;
    char ipBuf[INET6_ADDRSTRLEN]{};

    auto queryTable = [&](auto fn, ULONG family, auto tableClass, std::vector<unsigned char>& buf) -> bool {
        ULONG sz = 0;
        DWORD rc = fn(nullptr, &sz, FALSE, family, tableClass, 0);
        if (rc != ERROR_INSUFFICIENT_BUFFER && rc != NO_ERROR)
            return false;
        for (int attempt = 0; attempt < 4; ++attempt) {
            buf.resize(sz + 4096);
            sz = static_cast<ULONG>(buf.size());
            rc = fn(buf.data(), &sz, FALSE, family, tableClass, 0);
            if (rc == NO_ERROR)
                return true;
            if (rc != ERROR_INSUFFICIENT_BUFFER)
                return false;
        }
        return false;
    };

    std::vector<unsigned char> buf;
    // TCP IPv4
    if (queryTable(GetExtendedTcpTable, AF_INET, TCP_TABLE_OWNER_PID_ALL, buf) &&
        buf.size() >= sizeof(DWORD)) {
        auto* tbl = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
            const auto& row = tbl->table[i];
            if (row.dwState == MIB_TCP_STATE_LISTEN) {
                IN_ADDR addr{};
                addr.S_un.S_addr = row.dwLocalAddr;
                const char* s = InetNtopA(AF_INET, &addr, ipBuf, sizeof(ipBuf));
                tables.portsByPid[row.dwOwningPid].push_back(
                    PsPort{ "tcp4", "listen", s ? s : "0.0.0.0", ntohs(static_cast<u_short>(row.dwLocalPort)) });
            } else if (row.dwState == MIB_TCP_STATE_ESTAB) {
                ++tables.establishedTcpByPid[row.dwOwningPid];
            }
        }
    }
    // TCP IPv6
    if (queryTable(GetExtendedTcpTable, AF_INET6, TCP_TABLE_OWNER_PID_ALL, buf) &&
        buf.size() >= sizeof(DWORD)) {
        auto* tbl = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
            const auto& row = tbl->table[i];
            if (row.dwState == MIB_TCP_STATE_LISTEN) {
                const char* s = InetNtopA(AF_INET6, row.ucLocalAddr, ipBuf, sizeof(ipBuf));
                tables.portsByPid[row.dwOwningPid].push_back(
                    PsPort{ "tcp6", "listen", s ? s : "::", ntohs(static_cast<u_short>(row.dwLocalPort)) });
            } else if (row.dwState == MIB_TCP_STATE_ESTAB) {
                ++tables.establishedTcpByPid[row.dwOwningPid];
            }
        }
    }
    // UDP IPv4
    if (queryTable(GetExtendedUdpTable, AF_INET, UDP_TABLE_OWNER_PID, buf) &&
        buf.size() >= sizeof(DWORD)) {
        auto* tbl = reinterpret_cast<const MIB_UDPTABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
            const auto& row = tbl->table[i];
            IN_ADDR addr{};
            addr.S_un.S_addr = row.dwLocalAddr;
            const char* s = InetNtopA(AF_INET, &addr, ipBuf, sizeof(ipBuf));
            tables.portsByPid[row.dwOwningPid].push_back(
                PsPort{ "udp4", "bound", s ? s : "0.0.0.0", ntohs(static_cast<u_short>(row.dwLocalPort)) });
        }
    }
    // UDP IPv6
    if (queryTable(GetExtendedUdpTable, AF_INET6, UDP_TABLE_OWNER_PID, buf) &&
        buf.size() >= sizeof(DWORD)) {
        auto* tbl = reinterpret_cast<const MIB_UDP6TABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
            const auto& row = tbl->table[i];
            const char* s = InetNtopA(AF_INET6, row.ucLocalAddr, ipBuf, sizeof(ipBuf));
            tables.portsByPid[row.dwOwningPid].push_back(
                PsPort{ "udp6", "bound", s ? s : "::", ntohs(static_cast<u_short>(row.dwLocalPort)) });
        }
    }

    for (auto& [_, vec] : tables.portsByPid) {
        std::sort(vec.begin(), vec.end(), [](const PsPort& a, const PsPort& b) {
            return std::tie(a.localPort, a.proto, a.localAddr, a.state) <
                   std::tie(b.localPort, b.proto, b.localAddr, b.state);
        });
        vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
    }
    return tables;
}

std::expected<PsSnapshot, std::string> nativeSnapshot(const PsSnapshotRequest& req)
{
    std::vector<unsigned char> buf;
    ULONG size = 512 * 1024;
    NTSTATUS status = 0;
    for (int attempt = 0; attempt < 10; ++attempt) {
        buf.resize(size);
        ULONG retLen = 0;
        status = NtQuerySystemInformation(SystemProcessInformation, buf.data(), size, &retLen);
        if (status == 0)
            break;
        if (status == static_cast<NTSTATUS>(0xC0000004)) { // STATUS_INFO_LENGTH_MISMATCH
            size = (retLen > size ? retLen : size * 2) + 65536;
            continue;
        }
        char hex[32];
        std::snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(status));
        return std::unexpected(std::string("NtQuerySystemInformation(SystemProcessInformation) failed: ") + hex);
    }
    if (status != 0)
        return std::unexpected("NtQuerySystemInformation(SystemProcessInformation) buffer retry limit exceeded");

    PsSnapshot snap;
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    snap.capturedAtUnixMs = filetimeTicksToUnixMs(filetimeToU64(nowFt));

    DWORD procs = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    snap.logicalProcessors = procs > 0 ? procs : 1u;

    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        snap.systemMemoryBytes = mem.ullTotalPhys;
        snap.availableMemoryBytes = mem.ullAvailPhys;
    }

    FILETIME idleFt{}, kernelFt{}, userFt{};
    if (GetSystemTimes(&idleFt, &kernelFt, &userFt)) {
        snap.systemIdleNs = filetimeToU64(idleFt) * 100ULL;
        snap.systemKernelNs = filetimeToU64(kernelFt) * 100ULL;
        snap.systemUserNs = filetimeToU64(userFt) * 100ULL;
    }

    NetTables net = collectNetworkTables();
    std::unordered_map<std::string, std::string> sidCache;
    std::vector<unsigned char> cmdBuf(4096);
    std::wstring pathBuf(1024, L'\0');
    unsigned char tokenBuf[512];

    std::size_t off = 0;
    while (off + sizeof(FullSystemProcessInfo) <= buf.size()) {
        auto* info = reinterpret_cast<const FullSystemProcessInfo*>(buf.data() + off);
        std::size_t entryEnd = (info->NextEntryOffset != 0 && off + info->NextEntryOffset <= buf.size())
                                   ? (off + info->NextEntryOffset)
                                   : buf.size();

        PsProcess p;
        p.pid = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(info->UniqueProcessId));
        p.ppid = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(info->InheritedFromUniqueProcessId));
        if (info->ImageName.Buffer && info->ImageName.Length > 0)
            p.name = utf16ToUtf8(std::wstring_view(info->ImageName.Buffer, info->ImageName.Length / sizeof(wchar_t)));
        else if (p.pid == 0)
            p.name = "System Idle Process";
        else
            p.name = "System";

        p.createTime = info->CreateTime.QuadPart > 0 ? static_cast<std::uint64_t>(info->CreateTime.QuadPart) : 0ULL;
        p.startUnixMs = filetimeTicksToUnixMs(p.createTime);
        p.sessionId = info->SessionId;
        p.basePriority = info->BasePriority;
        p.threads = info->NumberOfThreads;
        p.handles = info->HandleCount;
        p.cpuKernelNs = info->KernelTime.QuadPart > 0 ? static_cast<std::uint64_t>(info->KernelTime.QuadPart) * 100ULL : 0ULL;
        p.cpuUserNs = info->UserTime.QuadPart > 0 ? static_cast<std::uint64_t>(info->UserTime.QuadPart) * 100ULL : 0ULL;
        p.cycleTime = info->CycleTime;
        p.workingSetBytes = static_cast<std::uint64_t>(info->WorkingSetSize);
        p.privateWorkingSetBytes =
            info->WorkingSetPrivateSize.QuadPart > 0 ? static_cast<std::uint64_t>(info->WorkingSetPrivateSize.QuadPart) : 0ULL;
        p.commitBytes = static_cast<std::uint64_t>(info->PrivatePageCount);
        p.virtualBytes = static_cast<std::uint64_t>(info->VirtualSize);
        p.pageFaults = info->PageFaultCount;
        p.ioReadOps = info->ReadOperationCount.QuadPart > 0 ? static_cast<std::uint64_t>(info->ReadOperationCount.QuadPart) : 0ULL;
        p.ioWriteOps = info->WriteOperationCount.QuadPart > 0 ? static_cast<std::uint64_t>(info->WriteOperationCount.QuadPart) : 0ULL;
        p.ioReadBytes = info->ReadTransferCount.QuadPart > 0 ? static_cast<std::uint64_t>(info->ReadTransferCount.QuadPart) : 0ULL;
        p.ioWriteBytes = info->WriteTransferCount.QuadPart > 0 ? static_cast<std::uint64_t>(info->WriteTransferCount.QuadPart) : 0ULL;

        // Detect suspended state from thread entries embedded immediately after FullSystemProcessInfo.
        std::size_t threadsOff = off + sizeof(FullSystemProcessInfo);
        if (p.pid != 0 && p.pid != 4 && info->NumberOfThreads > 0 &&
            info->NumberOfThreads <= (entryEnd - threadsOff) / sizeof(FullSystemThreadInfo)) {
            auto* threads = reinterpret_cast<const FullSystemThreadInfo*>(buf.data() + threadsOff);
            bool allSuspended = true;
            for (ULONG ti = 0; ti < info->NumberOfThreads; ++ti) {
                if (!(threads[ti].ThreadState == 5 && threads[ti].WaitReason == 5)) {
                    allSuspended = false;
                    break;
                }
            }
            if (allSuspended)
                p.state = "suspended";
        }

        if (auto pit = net.portsByPid.find(p.pid); pit != net.portsByPid.end())
            p.ports = std::move(pit->second);
        if (auto eit = net.establishedTcpByPid.find(p.pid); eit != net.establishedTcpByPid.end())
            p.establishedTcpCount = eit->second;

        if (p.pid == 0 || p.pid == 4) {
            p.accessDenied = true;
        } else if (!req.fast) {
            Handle h(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid));
            if (!h) {
                p.accessDenied = (GetLastError() == ERROR_ACCESS_DENIED);
            } else {
                // Full image path
                DWORD plen = static_cast<DWORD>(pathBuf.size());
                while (!QueryFullProcessImageNameW(h.value, 0, pathBuf.data(), &plen)) {
                    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && pathBuf.size() < 32768) {
                        pathBuf.resize(pathBuf.size() * 2);
                        plen = static_cast<DWORD>(pathBuf.size());
                        continue;
                    }
                    plen = 0;
                    break;
                }
                if (plen > 0)
                    p.exe = utf16ToUtf8(std::wstring_view(pathBuf.data(), plen));

                // Command line via ProcessCommandLineInformation (60): works with QUERY_LIMITED_INFORMATION.
                ULONG cmdRet = 0;
                NTSTATUS cmdSt = NtQueryInformationProcess(h.value, static_cast<PROCESSINFOCLASS>(60), cmdBuf.data(),
                                                           static_cast<ULONG>(cmdBuf.size()), &cmdRet);
                if ((cmdSt == static_cast<NTSTATUS>(0xC0000004) || cmdSt == static_cast<NTSTATUS>(0xC0000023)) &&
                    cmdRet < 4 * 1024 * 1024) {
                    cmdBuf.resize(cmdRet + 64);
                    cmdSt = NtQueryInformationProcess(h.value, static_cast<PROCESSINFOCLASS>(60), cmdBuf.data(),
                                                      static_cast<ULONG>(cmdBuf.size()), &cmdRet);
                }
                if (cmdSt == 0 && cmdBuf.size() >= sizeof(UNICODE_STRING)) {
                    auto* us = reinterpret_cast<const UNICODE_STRING*>(cmdBuf.data());
                    if (us->Buffer && us->Length > 0)
                        p.commandLine = utf16ToUtf8(std::wstring_view(us->Buffer, us->Length / sizeof(wchar_t)));
                    else
                        p.commandLine = std::string();
                }

                if (DWORD pcls = GetPriorityClass(h.value); pcls != 0)
                    p.priorityClass = priorityClassToString(pcls);

                HANDLE rawTok = nullptr;
                if (OpenProcessToken(h.value, TOKEN_QUERY, &rawTok)) {
                    Handle tok(rawTok);
                    DWORD tlen = 0;
                    if (GetTokenInformation(tok.value, TokenUser, tokenBuf, sizeof(tokenBuf), &tlen)) {
                        auto* tu = reinterpret_cast<const TOKEN_USER*>(tokenBuf);
                        DWORD sidLen = GetLengthSid(tu->User.Sid);
                        std::string sidKey(reinterpret_cast<const char*>(tu->User.Sid), sidLen);
                        auto sit = sidCache.find(sidKey);
                        if (sit == sidCache.end()) {
                            wchar_t uname[256], dname[256];
                            DWORD ulen = 256, dlen = 256;
                            SID_NAME_USE use{};
                            if (LookupAccountSidW(nullptr, tu->User.Sid, uname, &ulen, dname, &dlen, &use)) {
                                std::string dom = utf16ToUtf8(std::wstring_view(dname, dlen));
                                std::string usr = utf16ToUtf8(std::wstring_view(uname, ulen));
                                sit = sidCache.emplace(std::move(sidKey), dom.empty() ? usr : (dom + "\\" + usr)).first;
                            } else {
                                sit = sidCache.emplace(std::move(sidKey), "").first;
                            }
                        }
                        if (!sit->second.empty())
                            p.user = sit->second;
                    }
                    TOKEN_ELEVATION elev{};
                    if (GetTokenInformation(tok.value, TokenElevation, &elev, sizeof(elev), &tlen))
                        p.elevated = (elev.TokenIsElevated != 0);
                    if (GetTokenInformation(tok.value, TokenIntegrityLevel, tokenBuf, sizeof(tokenBuf), &tlen)) {
                        auto* til = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(tokenBuf);
                        if (til->Label.Sid) {
                            UCHAR count = *GetSidSubAuthorityCount(til->Label.Sid);
                            if (count > 0)
                                p.integrity = integrityLevelToString(*GetSidSubAuthority(til->Label.Sid, count - 1));
                        }
                    }
                }

                if (req.includeCwd)
                    p.cwd = readSingleProcessCwd(p.pid);
            }
        }

        snap.processes.push_back(std::move(p));
        if (info->NextEntryOffset == 0)
            break;
        off += info->NextEntryOffset;
    }

    return snap;
}

std::optional<std::uint64_t> readHandleCreateTime(HANDLE h)
{
    FILETIME ct{}, et{}, kt{}, ut{};
    if (!GetProcessTimes(h, &ct, &et, &kt, &ut))
        return std::nullopt;
    return filetimeToU64(ct);
}

struct CloseWindowsCtx {
    DWORD pid = 0;
    int posted = 0;
};

BOOL CALLBACK postCloseToPidWindows(HWND hwnd, LPARAM lparam)
{
    auto* ctx = reinterpret_cast<CloseWindowsCtx*>(lparam);
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid == ctx->pid && GetWindow(hwnd, GW_OWNER) == nullptr) {
        if (PostMessageW(hwnd, WM_CLOSE, 0, 0))
            ++ctx->posted;
    }
    return TRUE;
}

PsActionResult openAndVerifyHandle(const PsProcess& target, DWORD desiredAccess,
                                   std::optional<std::uint64_t> expectedCreateTime, Handle& outHandle,
                                   const char* missingStatus)
{
    outHandle.reset(OpenProcess(desiredAccess, FALSE, target.pid));
    if (!outHandle) {
        DWORD e = GetLastError();
        if (e == ERROR_INVALID_PARAMETER)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, missingStatus,
                                   "process no longer exists" };
        if (e == ERROR_ACCESS_DENIED)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "access_denied",
                                   "Windows error 5 (access denied)" };
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "error",
                               "OpenProcess failed: Windows error " + std::to_string(e) };
    }
    auto actualCt = readHandleCreateTime(outHandle.value);
    if (expectedCreateTime && (!actualCt || *actualCt != *expectedCreateTime)) {
        outHandle.reset();
        return PsActionResult{ target.pid, target.ppid, target.name, actualCt.value_or(0), "pid_reused",
                               "process creation time changed before action" };
    }
    return PsActionResult{ target.pid, target.ppid, target.name, actualCt.value_or(target.createTime), "ok", "" };
}

PsActionResult nativeKill(const PsProcess& target, bool graceful, bool force, std::uint64_t timeoutMs,
                          std::optional<std::uint64_t> expectedCreateTime)
{
    DWORD access = PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE | (force ? PROCESS_TERMINATE : 0);
    Handle h;
    PsActionResult check = openAndVerifyHandle(target, access, expectedCreateTime, h, "already_exited");
    if (check.status != "ok")
        return check;

    if (WaitForSingleObject(h.value, 0) == WAIT_OBJECT_0)
        return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "already_exited",
                               "process already exited" };

    if (graceful) {
        CloseWindowsCtx ctx{ target.pid, 0 };
        EnumWindows(postCloseToPidWindows, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.posted == 0) {
            if (!force) {
                return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "no_window",
                                       "process has no top-level window for WM_CLOSE; pass --force to terminate" };
            }
        } else {
            DWORD wr = WaitForSingleObject(h.value, static_cast<DWORD>(std::min<std::uint64_t>(timeoutMs, 600000)));
            if (wr == WAIT_OBJECT_0)
                return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "ok",
                                       "closed gracefully" };
            if (!force)
                return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "timed_out",
                                       "did not exit within timeout after WM_CLOSE" };
        }
    }

    if (force) {
        if (!TerminateProcess(h.value, 1)) {
            DWORD e = GetLastError();
            if (WaitForSingleObject(h.value, 0) == WAIT_OBJECT_0)
                return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "ok", "exited" };
            return PsActionResult{ target.pid, target.ppid, target.name, check.createTime,
                                   e == ERROR_ACCESS_DENIED ? "access_denied" : "error",
                                   "TerminateProcess failed: Windows error " + std::to_string(e) };
        }
        DWORD waitMs = static_cast<DWORD>(std::min<std::uint64_t>(std::max<std::uint64_t>(timeoutMs, 1000), 5000));
        WaitForSingleObject(h.value, waitMs);
        return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "ok",
                               graceful ? "escalated to TerminateProcess" : "terminated" };
    }

    return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "error", "no kill mode selected" };
}

// Calls visit with a handle (`access` rights) to each thread of process pid that can be opened,
// from one system thread snapshot. visit returns false to stop.
template <class Visit>
void forEachThreadOf(DWORD pid, DWORD access, Visit visit)
{
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
    if (snapshot.value == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot.value, &entry); more; more = Thread32Next(snapshot.value, &entry)) {
        if (entry.th32OwnerProcessID != pid)
            continue;
        Handle thread(OpenThread(access, FALSE, entry.th32ThreadID));
        if (thread.value && !visit(thread.value))
            return;
    }
}

// NtSuspendProcess suspends the threads that exist when it runs. A thread-pool worker the kernel's
// worker factory creates during the call is missed and keeps running: measured on this laptop, a
// process whose pool keeps growing was left with a running worker after 12 of 40 suspends, and a
// starting ping.exe after 1 of 30 suspends 35-45 ms into its start (the escaped thread was created
// 0.2 ms after the call, waiting on a work queue). This suspends each thread whose suspend count is
// still 0, so every thread that exists on return holds exactly one suspend and NtResumeProcess
// undoes all of them. The count comes from SuspendThread's return value (the previous count); the
// state cannot be used, since a suspend that has not taken effect yet still shows the old state.
// Passes repeat until one finds no such thread. Returns false when threads were still escaping
// after `maximumPasses`.
// Limit: with work queued and every worker suspended, the worker factory adds a worker later (the
// churning process gained one within 200 ms in 31 of 40 runs). Thread suspension cannot prevent
// that; `forge ps` then reports the process as running, which it is.
bool suspendEscapedThreads(DWORD pid)
{
    constexpr int maximumPasses = 20;
    for (int pass = 0; pass < maximumPasses; ++pass) {
        bool escaped = false;
        forEachThreadOf(pid, THREAD_SUSPEND_RESUME, [&](HANDLE thread) {
            const DWORD previous = SuspendThread(thread);
            if (previous == 0)
                escaped = true;
            else if (previous != static_cast<DWORD>(-1))
                ResumeThread(thread);
            return true;
        });
        if (!escaped)
            return true;
    }
    return false;
}

PsActionResult nativeSuspendOrResume(const PsProcess& target, bool doSuspend,
                                     std::optional<std::uint64_t> expectedCreateTime)
{
    Handle h;
    PsActionResult check = openAndVerifyHandle(target, PROCESS_SUSPEND_RESUME | PROCESS_QUERY_LIMITED_INFORMATION,
                                               expectedCreateTime, h, "not_found");
    if (check.status != "ok")
        return check;
    NTSTATUS st = doSuspend ? NtSuspendProcess(h.value) : NtResumeProcess(h.value);
    if (st != 0) {
        char hex[32];
        std::snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(st));
        return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "error",
                               std::string(doSuspend ? "NtSuspendProcess" : "NtResumeProcess") + " failed: " + hex };
    }
    if (doSuspend && !suspendEscapedThreads(static_cast<DWORD>(target.pid)))
        return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "error",
                               "threads kept starting unsuspended; the process may still run" };
    return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "ok", "" };
}

PsActionResult nativeSetPriority(const PsProcess& target, std::string_view priorityClass,
                                 std::optional<std::uint64_t> expectedCreateTime)
{
    auto cls = stringToPriorityClass(priorityClass);
    if (!cls)
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "error",
                               "invalid priority class" };
    Handle h;
    PsActionResult check = openAndVerifyHandle(target, PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION,
                                               expectedCreateTime, h, "not_found");
    if (check.status != "ok")
        return check;
    if (!SetPriorityClass(h.value, *cls)) {
        DWORD e = GetLastError();
        return PsActionResult{ target.pid, target.ppid, target.name, check.createTime,
                               e == ERROR_ACCESS_DENIED ? "access_denied" : "error",
                               "SetPriorityClass failed: Windows error " + std::to_string(e) };
    }
    return PsActionResult{ target.pid, target.ppid, target.name, check.createTime, "ok", "" };
}

PsWaitResult nativeWait(std::uint32_t pid, std::optional<std::uint64_t> timeoutMs,
                        std::optional<std::uint64_t> expectedCreateTime)
{
    auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&]() -> std::uint64_t {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    };

    Handle h(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!h) {
        DWORD e = GetLastError();
        if (e == ERROR_INVALID_PARAMETER)
            return PsWaitResult{ pid, 0, "already_exited", std::nullopt, elapsed(), "process does not exist" };
        if (e == ERROR_ACCESS_DENIED)
            return PsWaitResult{ pid, 0, "access_denied", std::nullopt, elapsed(), "Windows error 5 (access denied)" };
        return PsWaitResult{ pid, 0, "error", std::nullopt, elapsed(),
                             "OpenProcess failed: Windows error " + std::to_string(e) };
    }
    auto actualCt = readHandleCreateTime(h.value);
    if (expectedCreateTime && (!actualCt || *actualCt != *expectedCreateTime)) {
        return PsWaitResult{ pid, actualCt.value_or(0), "pid_reused", std::nullopt, elapsed(),
                             "process creation time mismatch" };
    }

    DWORD waitLimit = timeoutMs ? static_cast<DWORD>(std::min<std::uint64_t>(*timeoutMs, 0xFFFFFFFEULL)) : INFINITE;
    DWORD wr = WaitForSingleObject(h.value, waitLimit);
    if (wr == WAIT_OBJECT_0) {
        DWORD code = 0;
        std::optional<std::uint32_t> exitCode;
        if (GetExitCodeProcess(h.value, &code))
            exitCode = code;
        return PsWaitResult{ pid, actualCt.value_or(0), "exited", exitCode, elapsed(), "" };
    }
    if (wr == WAIT_TIMEOUT)
        return PsWaitResult{ pid, actualCt.value_or(0), "timed_out", std::nullopt, elapsed(),
                             "wait timed out before process exited" };
    return PsWaitResult{ pid, actualCt.value_or(0), "error", std::nullopt, elapsed(),
                         "WaitForSingleObject failed: Windows error " + std::to_string(GetLastError()) };
}

PsBackend makeNativeBackend()
{
    PsBackend b;
    b.selfPid = []() -> std::uint32_t { return GetCurrentProcessId(); };
    b.snapshot = nativeSnapshot;
    b.sleepMs = [](std::uint64_t ms) { Sleep(static_cast<DWORD>(std::min<std::uint64_t>(ms, 0xFFFFFFFEULL))); };
    b.kill = nativeKill;
    b.suspend = [](const PsProcess& t, std::optional<std::uint64_t> ct) { return nativeSuspendOrResume(t, true, ct); };
    b.resume = [](const PsProcess& t, std::optional<std::uint64_t> ct) { return nativeSuspendOrResume(t, false, ct); };
    b.setPriority = nativeSetPriority;
    b.wait = nativeWait;
    return b;
}

// --- Interactive Win32 VT console driver for `forge ps top` ---

std::atomic<bool> gTopStop{ false };

BOOL WINAPI topConsoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        gTopStop.store(true);
        return TRUE;
    }
    return FALSE;
}

void writeConsoleRaw(HANDLE hOut, std::string_view text)
{
    const char* p = text.data();
    std::size_t rem = text.size();
    while (rem > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(rem, 65536));
        DWORD written = 0;
        if (!WriteFile(hOut, p, chunk, &written, nullptr) || written == 0)
            break;
        p += written;
        rem -= written;
    }
}

struct TopConsoleGuard {
    HANDLE hIn = INVALID_HANDLE_VALUE;
    HANDLE hOut = INVALID_HANDLE_VALUE;
    DWORD origInMode = 0;
    DWORD origOutMode = 0;
    bool active = false;

    TopConsoleGuard() = default;
    TopConsoleGuard(const TopConsoleGuard&) = delete;
    TopConsoleGuard& operator=(const TopConsoleGuard&) = delete;

    ~TopConsoleGuard()
    {
        if (active) {
            writeConsoleRaw(hOut, "\x1b[?25h\x1b[?1049l");
            SetConsoleMode(hOut, origOutMode);
            SetConsoleMode(hIn, origInMode);
            SetConsoleCtrlHandler(topConsoleCtrlHandler, FALSE);
        }
    }
};

std::string translateKeyEvent(const KEY_EVENT_RECORD& ke)
{
    if (!ke.bKeyDown)
        return {};
    switch (ke.wVirtualKeyCode) {
    case VK_UP: return "Up";
    case VK_DOWN: return "Down";
    case VK_PRIOR: return "PgUp";
    case VK_NEXT: return "PgDn";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_RETURN: return "Enter";
    case VK_ESCAPE: return "Esc";
    case VK_BACK: return "Backspace";
    default: break;
    }
    wchar_t wc = ke.uChar.UnicodeChar;
    if (wc == L' ')
        return "Space";
    if (wc >= 33 && wc < 127)
        return std::string(1, static_cast<char>(wc));
    return {};
}

int runTopInteractiveWin32(PsTopState& state, Sink err, const PsBackend& backend)
{
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD origInMode = 0, origOutMode = 0;
    if (!GetConsoleMode(hIn, &origInMode) || !GetConsoleMode(hOut, &origOutMode)) {
        say(err, "forge ps: top requires an interactive Windows console (pass --once for non-interactive output)\n");
        return 2;
    }

    TopConsoleGuard guard;
    guard.hIn = hIn;
    guard.hOut = hOut;
    guard.origInMode = origInMode;
    guard.origOutMode = origOutMode;

    if (!SetConsoleMode(hOut, origOutMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        say(err, "forge ps: failed to enable virtual terminal output\n");
        return 1;
    }
    DWORD newInMode = (origInMode | ENABLE_WINDOW_INPUT) & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
    SetConsoleMode(hIn, newInMode);
    gTopStop.store(false);
    SetConsoleCtrlHandler(topConsoleCtrlHandler, TRUE);
    guard.active = true;

    writeConsoleRaw(hOut, "\x1b[?1049h\x1b[?25l");

    auto getSize = [&]() -> std::pair<int, int> {
        CONSOLE_SCREEN_BUFFER_INFO csbi{};
        if (GetConsoleScreenBufferInfo(hOut, &csbi)) {
            int w = csbi.srWindow.Right - csbi.srWindow.Left + 1;
            int h = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
            return { std::max(40, w), std::max(6, h) };
        }
        return { 120, 30 };
    };

    auto prevSnap = backend.snapshot(PsSnapshotRequest{ true, false });
    if (!prevSnap) {
        say(err, "forge ps: " + prevSnap.error() + "\n");
        return 1;
    }
    auto prevTime = std::chrono::steady_clock::now();
    Sleep(100);
    auto curSnapExp = backend.snapshot(PsSnapshotRequest{ false, false });
    if (!curSnapExp) {
        say(err, "forge ps: " + curSnapExp.error() + "\n");
        return 1;
    }
    auto curTime = std::chrono::steady_clock::now();
    PsSnapshot curSnap = std::move(*curSnapExp);
    applyPsDelta(curSnap, *prevSnap,
                 static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(curTime - prevTime).count()));
    PsSnapshot baseline = curSnap;
    auto lastSampleTime = curTime;
    std::uint32_t cachedCwdPid = 0;
    std::optional<std::string> cachedCwd;

    auto attachDetailCwd = [&]() {
        if (!state.showDetail || state.selectedPid == 0)
            return;
        if (cachedCwdPid != state.selectedPid) {
            cachedCwdPid = state.selectedPid;
            cachedCwd = readSingleProcessCwd(state.selectedPid);
        }
        for (PsProcess& p : curSnap.processes) {
            if (p.pid == state.selectedPid) {
                p.cwd = cachedCwd;
                break;
            }
        }
    };

    bool dirty = true;
    while (!gTopStop.load()) {
        if (dirty) {
            auto [w, h] = getSize();
            attachDetailCwd();
            std::string frame = renderPsTopFrame(curSnap, state, w, h, true);
            writeConsoleRaw(hOut, frame);
            dirty = false;
        }

        auto now = std::chrono::steady_clock::now();
        auto sinceMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSampleTime).count());
        DWORD waitMs = 100;
        if (!state.paused) {
            std::uint64_t interval = std::max<std::uint64_t>(100, state.intervalMs);
            waitMs = sinceMs >= interval ? 0 : static_cast<DWORD>(std::min<std::uint64_t>(interval - sinceMs, 200));
        }

        bool forceRefresh = false;
        if (WaitForSingleObject(hIn, waitMs) == WAIT_OBJECT_0) {
            INPUT_RECORD recs[32];
            DWORD count = 0;
            if (ReadConsoleInputW(hIn, recs, 32, &count)) {
                auto [w, h] = getSize();
                (void)w;
                int pageRows = std::max(1, h - (state.showDetail ? 8 : 3));
                for (DWORD i = 0; i < count; ++i) {
                    if (recs[i].EventType == WINDOW_BUFFER_SIZE_EVENT) {
                        dirty = true;
                    } else if (recs[i].EventType == KEY_EVENT) {
                        std::string k = translateKeyEvent(recs[i].Event.KeyEvent);
                        if (!k.empty()) {
                            bool trig = false;
                            if (!handlePsTopKey(state, curSnap, k, backend, pageRows, &trig))
                                return 0;
                            dirty = true;
                            if (trig)
                                forceRefresh = true;
                        }
                    }
                }
            }
        }

        now = std::chrono::steady_clock::now();
        sinceMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSampleTime).count());
        if (forceRefresh || (!state.paused && sinceMs >= std::max<std::uint64_t>(100, state.intervalMs))) {
            auto nextExp = backend.snapshot(PsSnapshotRequest{ false, false });
            if (nextExp) {
                auto wallNs = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(now - lastSampleTime).count());
                applyPsDelta(*nextExp, baseline, wallNs);
                baseline = *nextExp;
                curSnap = std::move(*nextExp);
                lastSampleTime = now;
                dirty = true;
            }
        }
    }
    return 0;
}

std::string normalizeComparePath(std::string_view p, bool caseInsensitive)
{
    std::string out = slashes(std::string(p));
    while (out.size() > 1 && out.back() == '/') {
        if (out.size() == 3 && out[1] == ':')
            break;
        out.pop_back();
    }
    if (caseInsensitive)
        out = toLowerAscii(out);
    return out;
}

bool pathEqualOrUnder(std::string_view candidateRaw, std::string_view targetNorm, bool isDir, bool caseInsensitive)
{
    if (candidateRaw.empty())
        return false;
    std::string cand = normalizeComparePath(candidateRaw, caseInsensitive);
    if (cand == targetNorm)
        return true;
    if (!isDir)
        return false;
    std::string prefix(targetNorm);
    if (!prefix.ends_with('/'))
        prefix.push_back('/');
    return cand.starts_with(prefix);
}

struct FileProcIdsList {
    ULONG numberOfProcessIds = 0;
    ULONG_PTR processIdList[1]{};
};

// Queries PIDs holding kernel file handles via
// NtQueryInformationFile(FileProcessIdsUsingFileInformation). Sets *outSharingViolation = true when
// CreateFileW is refused with ERROR_SHARING_VIOLATION so the caller knows to query Restart Manager
// by path string.
void queryNtFilePids(const std::wstring& wpath, bool isDir, std::vector<std::uint32_t>& outPids,
                     bool* outSharingViolation = nullptr)
{
    if (outSharingViolation)
        *outSharingViolation = false;
    using NtQueryInfoFileFn = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
    static NtQueryInfoFileFn fn = reinterpret_cast<NtQueryInfoFileFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile"));
    if (!fn)
        return;

    DWORD flags = isDir ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL;
    Handle h(CreateFileW(wpath.c_str(), FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags,
                         nullptr));
    if (!h) {
        DWORD err1 = GetLastError();
        h.reset(CreateFileW(wpath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, flags, nullptr));
        if (!h) {
            DWORD err2 = GetLastError();
            if (outSharingViolation && (err1 == ERROR_SHARING_VIOLATION || err2 == ERROR_SHARING_VIOLATION ||
                                        err1 == ERROR_LOCK_VIOLATION || err2 == ERROR_LOCK_VIOLATION)) {
                *outSharingViolation = true;
            }
            return;
        }
    }

    constexpr ULONG kFileProcessIdsUsingFileInformation = 47;
    ULONG cap = 4096;
    while (cap <= (1u << 20)) {
        std::vector<std::byte> buf(cap);
        IO_STATUS_BLOCK iosb{};
        NTSTATUS st = fn(h.value, &iosb, buf.data(), cap, kFileProcessIdsUsingFileInformation);
        if (st == 0) {
            const auto* info = reinterpret_cast<const FileProcIdsList*>(buf.data());
            for (ULONG i = 0; i < info->numberOfProcessIds; ++i)
                outPids.push_back(static_cast<std::uint32_t>(info->processIdList[i]));
            return;
        }
        if (st == static_cast<NTSTATUS>(0xC0000004L) || st == static_cast<NTSTATUS>(0x80000005L)) {
            cap *= 2;
            continue;
        }
        return;
    }
}

void queryRestartManagerFiles(std::span<const std::pair<std::wstring, std::string>> files,
                              std::string_view fallbackDisplayPath, std::vector<RawLockHit>& outHits)
{
    constexpr std::size_t kBatchSize = 128;
    for (std::size_t start = 0; start < files.size(); start += kBatchSize) {
        std::size_t end = std::min(files.size(), start + kBatchSize);
        DWORD session = 0;
        WCHAR sessionKey[CCH_RM_SESSION_KEY + 1]{};
        if (RmStartSession(&session, 0, sessionKey) != ERROR_SUCCESS)
            continue;
        struct RmGuard {
            DWORD h;
            ~RmGuard() { RmEndSession(h); }
        } guard{ session };

        std::vector<LPCWSTR> ptrs;
        ptrs.reserve(end - start);
        for (std::size_t i = start; i < end; ++i)
            ptrs.push_back(files[i].first.c_str());

        if (RmRegisterResources(session, static_cast<UINT>(ptrs.size()), ptrs.data(), 0, nullptr, 0, nullptr) !=
            ERROR_SUCCESS) {
            continue;
        }

        UINT needed = 0;
        UINT count = 0;
        DWORD rebootReasons = RmRebootReasonNone;
        DWORD rc = RmGetList(session, &needed, &count, nullptr, &rebootReasons);
        std::vector<RM_PROCESS_INFO> infos;
        while (rc == ERROR_MORE_DATA && needed > 0 && needed <= 16384) {
            infos.resize(needed);
            count = needed;
            rc = RmGetList(session, &needed, &count, infos.data(), &rebootReasons);
        }
        if (rc == ERROR_SUCCESS) {
            std::string reportedPath = (end - start == 1) ? files[start].second : std::string(fallbackDisplayPath);
            for (UINT i = 0; i < count; ++i) {
                RawLockHit hit;
                hit.pid = static_cast<std::uint32_t>(infos[i].Process.dwProcessId);
                hit.createTime = filetimeToU64(infos[i].Process.ProcessStartTime);
                hit.name = utf16ToUtf8(infos[i].strAppName);
                hit.reason = "handle";
                hit.lockedPath = reportedPath;
                outHits.push_back(std::move(hit));
            }
        }
    }
}

std::expected<LocksProbeResult, std::string> probeNativeLocks(std::string_view rawPath, const PsSnapshot& snap)
{
    std::wstring wInput = utf8ToUtf16(rawPath);
    if (wInput.empty())
        return std::unexpected("empty path");
    DWORD needChars = GetFullPathNameW(wInput.c_str(), 0, nullptr, nullptr);
    if (needChars == 0)
        return std::unexpected("cannot resolve '" + std::string(rawPath) + "': Windows error " +
                               std::to_string(GetLastError()));
    std::wstring wFull(needChars + 1, L'\0');
    DWORD written = GetFullPathNameW(wInput.c_str(), needChars + 1, wFull.data(), nullptr);
    if (written == 0)
        return std::unexpected("cannot resolve '" + std::string(rawPath) + "': Windows error " +
                               std::to_string(GetLastError()));
    wFull.resize(written);

    DWORD attrs = GetFileAttributesW(wFull.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return std::unexpected("cannot inspect '" + std::string(rawPath) + "': path does not exist or is inaccessible");

    LocksProbeResult res;
    res.isDirectory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    res.targetPath = slashes(utf16ToUtf8(wFull));
    std::string targetNorm = normalizeComparePath(res.targetPath, true);

    const std::uint32_t selfPid = GetCurrentProcessId();

    // 1. Snapshot image and CWD matches (catches running binaries and terminals cd'd into directories).
    for (const PsProcess& p : snap.processes) {
        if (p.pid == 0 || p.pid == selfPid)
            continue;
        if (p.exe && pathEqualOrUnder(*p.exe, targetNorm, res.isDirectory, true))
            res.hits.push_back({ p.pid, p.createTime, p.name, "image", slashes(*p.exe) });
        if (p.cwd && pathEqualOrUnder(*p.cwd, targetNorm, res.isDirectory, true))
            res.hits.push_back({ p.pid, p.createTime, p.name, "cwd", slashes(*p.cwd) });
    }

    // 2. Direct NT handle query + Restart Manager on target file or files under target directory.
    auto addPidHits = [&](const std::vector<std::uint32_t>& pids, std::string_view lockedPath) {
        for (std::uint32_t pid : pids) {
            if (pid == 0 || pid == selfPid)
                continue;
            res.hits.push_back({ pid, 0, {}, "handle", std::string(lockedPath) });
        }
    };

    if (!res.isDirectory) {
        std::vector<std::uint32_t> pids;
        queryNtFilePids(wFull, false, pids);
        addPidHits(pids, res.targetPath);

        std::vector<std::pair<std::wstring, std::string>> rmFiles{ { wFull, res.targetPath } };
        queryRestartManagerFiles(rmFiles, res.targetPath, res.hits);
    } else {
        std::vector<std::uint32_t> dirPids;
        queryNtFilePids(wFull, true, dirPids);
        addPidHits(dirPids, res.targetPath);

        // Each NtQueryInformationFile(FileProcessIdsUsingFileInformation) call walks the kernel
        // handle table (~24 ms on Windows 11), so directory scans batch regular files into Restart
        // Manager sessions rather than issuing one kernel scan per file.
        std::vector<std::pair<std::wstring, std::string>> rmFiles;
        std::error_code ec;
        std::filesystem::path fsRoot(wFull);
        constexpr std::size_t kMaxScannedEntries = 512;
        std::size_t scanned = 0;
        for (std::filesystem::recursive_directory_iterator
                 it(fsRoot, std::filesystem::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end && scanned < kMaxScannedEntries; it.increment(ec), ++scanned) {
            auto st = it->symlink_status(ec);
            if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st))
                continue;
            std::wstring entryW = it->path().wstring();
            std::string entryDisp = slashes(utf16ToUtf8(entryW));
            rmFiles.emplace_back(std::move(entryW), std::move(entryDisp));
        }
        if (!rmFiles.empty())
            queryRestartManagerFiles(rmFiles, res.targetPath, res.hits);
    }

    return res;
}

LocksBackend makeNativeLocksBackend()
{
    LocksBackend b;
    b.ps = makeNativeBackend();
    b.probePath = probeNativeLocks;
    return b;
}

} // namespace
#endif // _WIN32

namespace {

std::string locksUsage()
{
    return "usage: forge locks <path>... [--kill [--force] [--graceful] [--timeout-ms <ms>]\n"
           "                             [--dry-run] [--yes]] [--text]\n"
           "\n"
           "Find processes holding open handles, memory-mapped images, or working\n"
           "directories on <path> (files or directories). Unelevated on Windows (Restart\n"
           "Manager + NtQueryInformationFile + CWD/exe) and Linux\n"
           "(/proc/<pid>/{fd,maps,cwd,exe}).\n"
           "\n"
           "options:\n"
           "  --kill            terminate processes holding locks (refuses PID\n"
           "                    0/4/self/ancestors)\n"
           "  --force           terminate forcefully (TerminateProcess / SIGKILL)\n"
           "  --graceful        try graceful close first (WM_CLOSE / SIGTERM;\n"
           "                    default without --force)\n"
           "  --timeout-ms <ms> graceful wait timeout (0..600000, default 3000)\n"
           "  --dry-run         report which holders --kill would target without acting\n"
           "  --yes             confirm killing >1 lock-holding process\n"
           "  --text            human-readable summary instead of compact JSON\n"
           "\n"
           "Exit 0 on success (even when unlocked), 1 on missing path or kill failure,\n"
           "2 on invalid arguments or multi-process --kill without --yes/--dry-run.\n";
}

#ifndef _WIN32
std::optional<std::uint64_t> readLinuxProcStartTicks(std::uint32_t pid, std::uint32_t* outPpid = nullptr,
                                                     std::string* outComm = nullptr)
{
    std::ifstream ifs("/proc/" + std::to_string(pid) + "/stat");
    if (!ifs)
        return std::nullopt;
    std::string line;
    std::getline(ifs, line);
    std::size_t lparen = line.find('(');
    std::size_t rparen = line.rfind(')');
    if (lparen == std::string::npos || rparen == std::string::npos || rparen <= lparen)
        return std::nullopt;
    if (outComm)
        *outComm = line.substr(lparen + 1, rparen - lparen - 1);
    std::string_view rest = std::string_view(line).substr(rparen + 1);
    rest = trim(rest);
    // Fields after ')': 0=state, 1=ppid, ..., 19=starttime (22nd overall stat field).
    std::vector<std::string_view> fields;
    fields.reserve(24);
    std::size_t pos = 0;
    while (pos < rest.size() && fields.size() < 22) {
        while (pos < rest.size() && rest[pos] == ' ')
            ++pos;
        std::size_t end = rest.find(' ', pos);
        if (end == std::string_view::npos) {
            fields.push_back(rest.substr(pos));
            break;
        }
        fields.push_back(rest.substr(pos, end - pos));
        pos = end + 1;
    }
    if (fields.size() <= 19)
        return std::nullopt;
    if (outPpid) {
        if (auto p = parseUint32(fields[1]))
            *outPpid = *p;
    }
    return parseUint64(fields[19]);
}

std::optional<std::string> readProcSymlink(const std::string& linkPath)
{
    char buf[4096];
    ssize_t n = readlink(linkPath.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0)
        return std::nullopt;
    buf[n] = '\0';
    std::string s(buf, static_cast<std::size_t>(n));
    constexpr std::string_view kDeleted = " (deleted)";
    if (s.ends_with(kDeleted))
        s.resize(s.size() - kDeleted.size());
    return s;
}

LocksBackend makeLinuxLocksBackend()
{
    LocksBackend b;
    b.ps.selfPid = []() -> std::uint32_t { return static_cast<std::uint32_t>(getpid()); };
    b.ps.sleepMs = [](std::uint64_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    b.ps.snapshot = [](const PsSnapshotRequest& req) -> std::expected<PsSnapshot, std::string> {
        PsSnapshot snap;
        DIR* procDir = opendir("/proc");
        if (!procDir)
            return std::unexpected("cannot open /proc: " + std::string(std::strerror(errno)));
        while (dirent* ent = readdir(procDir)) {
            auto pidOpt = parseUint32(ent->d_name);
            if (!pidOpt || *pidOpt == 0)
                continue;
            std::uint32_t pid = *pidOpt;
            std::uint32_t ppid = 0;
            std::string comm;
            auto startTicks = readLinuxProcStartTicks(pid, &ppid, &comm);
            if (!startTicks)
                continue;
            PsProcess p;
            p.pid = pid;
            p.ppid = ppid;
            p.name = std::move(comm);
            p.createTime = *startTicks;
            std::string base = "/proc/" + std::to_string(pid);
            p.exe = readProcSymlink(base + "/exe");
            if (req.includeCwd)
                p.cwd = readProcSymlink(base + "/cwd");
            std::ifstream cmdFile(base + "/cmdline", std::ios::binary);
            if (cmdFile) {
                std::string raw((std::istreambuf_iterator<char>(cmdFile)), std::istreambuf_iterator<char>());
                if (!raw.empty()) {
                    for (char& c : raw)
                        if (c == '\0')
                            c = ' ';
                    while (!raw.empty() && raw.back() == ' ')
                        raw.pop_back();
                    p.commandLine = std::move(raw);
                }
            }
            snap.processes.push_back(std::move(p));
        }
        closedir(procDir);
        return snap;
    };
    b.ps.kill = [](const PsProcess& target, bool graceful, bool force, std::uint64_t timeoutMs,
                   std::optional<std::uint64_t> expectedCreateTime) -> PsActionResult {
        auto curTicks = readLinuxProcStartTicks(target.pid);
        if (!curTicks)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "already_exited",
                                   "process no longer exists" };
        if (expectedCreateTime && *curTicks != *expectedCreateTime)
            return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "pid_reused",
                                   "process creation time changed before action" };

        auto waitExit = [&](std::uint64_t maxMs) -> bool {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxMs);
            while (std::chrono::steady_clock::now() < deadline) {
                auto t = readLinuxProcStartTicks(target.pid);
                if (!t || (expectedCreateTime && *t != *expectedCreateTime))
                    return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
            auto t = readLinuxProcStartTicks(target.pid);
            return !t || (expectedCreateTime && *t != *expectedCreateTime);
        };

        if (graceful) {
            if (::kill(static_cast<pid_t>(target.pid), SIGTERM) != 0) {
                if (errno == ESRCH)
                    return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "already_exited", "" };
                if (errno == EPERM)
                    return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "access_denied",
                                           std::strerror(errno) };
                return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "error",
                                       std::strerror(errno) };
            }
            if (waitExit(std::min<std::uint64_t>(timeoutMs, 600000)))
                return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "ok", "terminated via SIGTERM" };
            if (!force)
                return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "timed_out",
                                       "did not exit within timeout after SIGTERM" };
        }
        if (force) {
            auto recheck = readLinuxProcStartTicks(target.pid);
            if (!recheck)
                return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "ok", "exited" };
            if (expectedCreateTime && *recheck != *expectedCreateTime)
                return PsActionResult{ target.pid, target.ppid, target.name, *recheck, "pid_reused",
                                       "process creation time changed before SIGKILL" };
            if (::kill(static_cast<pid_t>(target.pid), SIGKILL) != 0) {
                if (errno == ESRCH)
                    return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "ok", "exited" };
                return PsActionResult{ target.pid, target.ppid, target.name, *curTicks,
                                       errno == EPERM ? "access_denied" : "error", std::strerror(errno) };
            }
            waitExit(1000);
            return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "ok", "killed via SIGKILL" };
        }
        return PsActionResult{ target.pid, target.ppid, target.name, *curTicks, "error", "no kill mode selected" };
    };
    b.probePath = [](std::string_view rawPath, const PsSnapshot& snap) -> std::expected<LocksProbeResult, std::string> {
        std::error_code ec;
        std::filesystem::path canon = std::filesystem::weakly_canonical(pathFromUtf8(rawPath), ec);
        if (ec)
            return std::unexpected("cannot resolve '" + std::string(rawPath) + "': " + ec.message());
        std::string targetUtf8 = pathToUtf8(canon);
        struct stat targetSt{};
        if (stat(targetUtf8.c_str(), &targetSt) != 0)
            return std::unexpected("cannot inspect '" + std::string(rawPath) + "': " + std::strerror(errno));

        LocksProbeResult res;
        res.targetPath = targetUtf8;
        res.isDirectory = S_ISDIR(targetSt.st_mode);
        std::string prefix = targetUtf8.ends_with('/') ? targetUtf8 : (targetUtf8 + "/");
        const std::uint32_t selfPid = static_cast<std::uint32_t>(getpid());

        auto matchesPathOrIno = [&](const std::string& pStr, const struct stat* stOpt) -> bool {
            if (!res.isDirectory && stOpt && stOpt->st_dev == targetSt.st_dev && stOpt->st_ino == targetSt.st_ino)
                return true;
            if (pStr == targetUtf8)
                return true;
            return res.isDirectory && pStr.starts_with(prefix);
        };

        for (const PsProcess& p : snap.processes) {
            if (p.pid == 0 || p.pid == selfPid)
                continue;
            if (p.exe && (p.exe == targetUtf8 || (res.isDirectory && p.exe->starts_with(prefix))))
                res.hits.push_back({ p.pid, p.createTime, p.name, "image", *p.exe });
            if (p.cwd && (p.cwd == targetUtf8 || (res.isDirectory && p.cwd->starts_with(prefix))))
                res.hits.push_back({ p.pid, p.createTime, p.name, "cwd", *p.cwd });

            std::string fdDirPath = "/proc/" + std::to_string(p.pid) + "/fd";
            if (DIR* fdDir = opendir(fdDirPath.c_str())) {
                while (dirent* fent = readdir(fdDir)) {
                    if (fent->d_name[0] == '.')
                        continue;
                    std::string fdLink = fdDirPath + "/" + fent->d_name;
                    struct stat fdSt{};
                    bool hasStat = (stat(fdLink.c_str(), &fdSt) == 0);
                    auto target = readProcSymlink(fdLink);
                    std::string tStr = target.value_or(res.targetPath);
                    if (matchesPathOrIno(tStr, hasStat ? &fdSt : nullptr))
                        res.hits.push_back({ p.pid, p.createTime, p.name, "handle", tStr });
                }
                closedir(fdDir);
            }

            std::ifstream maps("/proc/" + std::to_string(p.pid) + "/maps");
            std::string line;
            while (std::getline(maps, line)) {
                std::size_t slashPos = line.find('/');
                if (slashPos == std::string::npos)
                    continue;
                std::string mappedPath = line.substr(slashPos);
                constexpr std::string_view kDel = " (deleted)";
                if (mappedPath.ends_with(kDel))
                    mappedPath.resize(mappedPath.size() - kDel.size());
                if (mappedPath == targetUtf8 || (res.isDirectory && mappedPath.starts_with(prefix)))
                    res.hits.push_back({ p.pid, p.createTime, p.name, "mapped", std::move(mappedPath) });
            }
        }
        return res;
    };
    return b;
}
#endif

} // namespace

int runLocksWithBackend(std::span<const std::string_view> args, Sink out, Sink err, const LocksBackend& backend)
{
    bool wantKill = false;
    bool gracefulFlag = false;
    bool forceFlag = false;
    std::uint64_t timeoutMs = 3000;
    bool dryRun = false;
    bool yes = false;
    bool textMode = false;
    bool endOfFlags = false;
    std::vector<std::string_view> paths;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out, locksUsage());
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a.size() > 1 && a.front() == '-') {
            if (a == "--kill") {
                wantKill = true;
            } else if (a == "--force") {
                forceFlag = true;
            } else if (a == "--graceful") {
                gracefulFlag = true;
            } else if (a == "--dry-run") {
                dryRun = true;
            } else if (a == "--yes") {
                yes = true;
            } else if (a == "--text") {
                textMode = true;
            } else if (a == "--timeout-ms") {
                if (i + 1 >= args.size()) {
                    say(err, "forge locks: --timeout-ms requires a value\n");
                    return 2;
                }
                auto ms = parseUint64(args[++i]);
                if (!ms || *ms > 600000) {
                    say(err, "forge locks: invalid --timeout-ms (expected 0..600000)\n");
                    return 2;
                }
                timeoutMs = *ms;
            } else if (auto retired = retiredOption("locks", a)) {
                say(err, "forge locks: " + *retired + "\n");
                return 2;
            } else {
                say(err, "forge locks: unknown option '" + std::string(a) + "'\n");
                return 2;
            }
            continue;
        }
        paths.push_back(a);
    }

    if (!wantKill && (forceFlag || gracefulFlag || dryRun || yes)) {
        say(err, "forge locks: --force, --graceful, --dry-run, and --yes require --kill\n");
        return 2;
    }
    if (paths.empty()) {
        say(err, "forge locks: give at least one file or directory path\n");
        return 2;
    }

    auto snapExp = backend.ps.snapshot(PsSnapshotRequest{ false, true });
    if (!snapExp) {
        say(err, "forge locks: " + snapExp.error() + "\n");
        return 1;
    }
    const PsSnapshot& snap = *snapExp;
    auto byPid = indexByPid(snap.processes);
    const std::uint32_t selfPid = backend.ps.selfPid ? backend.ps.selfPid() : 0u;

    struct HolderEntry {
        std::uint32_t pid = 0;
        std::uint32_t ppid = 0;
        std::uint64_t createTime = 0;
        std::string name;
        std::optional<std::string> user;
        std::optional<std::string> exe;
        std::optional<std::string> commandLine;
        std::optional<std::string> cwd;
        std::set<std::string> reasons;
        std::set<std::string> lockedPaths;
        const PsProcess* snapProc = nullptr;
    };

    std::vector<LocksProbeResult> targets;
    targets.reserve(paths.size());
    std::map<std::pair<std::uint32_t, std::uint64_t>, HolderEntry> holderMap;

    for (std::string_view p : paths) {
        auto probed = backend.probePath(p, snap);
        if (!probed) {
            say(err, "forge locks: " + probed.error() + "\n");
            return 1;
        }
        for (const RawLockHit& hit : probed->hits) {
            if (hit.pid == 0 || hit.pid == selfPid)
                continue;
            const PsProcess* sp = nullptr;
            if (auto it = byPid.find(hit.pid); it != byPid.end()) {
                if (hit.createTime == 0 || it->second->createTime == 0 || it->second->createTime == hit.createTime)
                    sp = it->second;
            }
            std::uint64_t ct = hit.createTime != 0 ? hit.createTime : (sp ? sp->createTime : 0);
            auto& entry = holderMap[{ hit.pid, ct }];
            entry.pid = hit.pid;
            entry.createTime = ct;
            if (sp) {
                entry.snapProc = sp;
                entry.ppid = sp->ppid;
                if (!sp->name.empty())
                    entry.name = sp->name;
                entry.user = sp->user;
                entry.exe = sp->exe;
                entry.commandLine = sp->commandLine;
                entry.cwd = sp->cwd;
            }
            if (entry.name.empty() && !hit.name.empty())
                entry.name = hit.name;
            if (!hit.reason.empty())
                entry.reasons.insert(hit.reason);
            if (!hit.lockedPath.empty())
                entry.lockedPaths.insert(slashes(hit.lockedPath));
        }
        targets.push_back(std::move(*probed));
    }

    std::vector<HolderEntry> holders;
    holders.reserve(holderMap.size());
    for (auto& [key, h] : holderMap) {
        (void)key;
        holders.push_back(std::move(h));
    }

    std::vector<PsActionResult> killResults;
    int exitCode = 0;

    if (wantKill && !holders.empty()) {
        bool doGraceful = gracefulFlag || !forceFlag;
        bool doForce = forceFlag;

        std::unordered_set<std::uint32_t> protectedPids = { 0u, 4u };
        if (selfPid != 0) {
            protectedPids.insert(selfPid);
            auto anc = collectAncestors(selfPid, byPid);
            protectedPids.insert(anc.begin(), anc.end());
        }
        auto protectedReason = [&](std::uint32_t pid) -> std::string {
            if (pid == 0 || pid == 4)
                return "refused: critical system process (pid " + std::to_string(pid) + ")";
            if (pid == selfPid)
                return "refused: current forge process";
            return "refused: ancestor of current forge process";
        };

        bool needsConfirm = holders.size() > 1 && !yes && !dryRun;
        if (needsConfirm) {
            say(err, "forge locks: --kill matched " + std::to_string(holders.size()) +
                         " processes; pass --yes to confirm or --dry-run to preview\n");
            exitCode = 2;
        }

        for (const HolderEntry& h : holders) {
            if (protectedPids.contains(h.pid)) {
                killResults.push_back(
                    PsActionResult{ h.pid, h.ppid, h.name, h.createTime, "refused", protectedReason(h.pid) });
                if (exitCode == 0)
                    exitCode = 1;
                continue;
            }
            if (needsConfirm) {
                killResults.push_back(PsActionResult{ h.pid, h.ppid, h.name, h.createTime, "confirmation_required",
                                                      "pass --yes to act on multiple lock holders" });
                continue;
            }
            if (dryRun) {
                killResults.push_back(PsActionResult{ h.pid, h.ppid, h.name, h.createTime, "would_act",
                                                      doForce ? "would force-kill" : "would graceful-kill" });
                continue;
            }
            PsProcess synth;
            synth.pid = h.pid;
            synth.ppid = h.ppid;
            synth.name = h.name;
            synth.createTime = h.createTime;
            const PsProcess& targetProc = h.snapProc ? *h.snapProc : synth;
            std::optional<std::uint64_t> expectedCt = h.createTime != 0 ? std::optional<std::uint64_t>(h.createTime)
                                                                        : std::nullopt;
            PsActionResult kr = backend.ps.kill(targetProc, doGraceful, doForce, timeoutMs, expectedCt);
            if (kr.status != "ok" && kr.status != "already_exited" && exitCode == 0)
                exitCode = 1;
            killResults.push_back(std::move(kr));
        }
    }

    if (textMode) {
        std::string t;
        for (const LocksProbeResult& tr : targets)
            t += "target: " + tr.targetPath + (tr.isDirectory ? " (directory)\n" : " (file)\n");
        if (holders.empty()) {
            t += "unlocked (0 holding processes)\n";
        } else {
            t += "holders: " + std::to_string(holders.size()) + "\n";
            for (const HolderEntry& h : holders) {
                t += "  PID " + std::to_string(h.pid) + "  " + (h.name.empty() ? "<unknown>" : h.name) + "  [";
                bool first = true;
                for (const std::string& r : h.reasons) {
                    if (!first)
                        t += ',';
                    first = false;
                    t += r;
                }
                t += ']';
                if (h.commandLine && !h.commandLine->empty())
                    t += "  " + *h.commandLine;
                t += '\n';
            }
        }
        for (const PsActionResult& kr : killResults)
            t += "  kill PID " + std::to_string(kr.pid) + ": " + kr.status +
                 (kr.detail.empty() ? "\n" : " (" + kr.detail + ")\n");
        say(out, t);
        return exitCode;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("locked").boolean(!holders.empty());
    jw.key("holderCount").integer(holders.size());
    jw.key("targets").beginArray();
    for (const LocksProbeResult& tr : targets) {
        jw.beginObject()
            .key("path")
            .string(slashes(tr.targetPath))
            .key("kind")
            .string(tr.isDirectory ? "directory" : "file")
            .endObject();
    }
    jw.endArray();
    jw.key("holders").beginArray();
    for (const HolderEntry& h : holders) {
        jw.beginObject();
        jw.key("pid").integer(h.pid);
        jw.key("ppid").integer(h.ppid);
        jw.key("name").string(h.name);
        jw.key("createTime").integer(h.createTime);
        jw.key("reasons").beginArray();
        for (const std::string& r : h.reasons)
            jw.string(r);
        jw.endArray();
        jw.key("lockedPaths").beginArray();
        for (const std::string& lp : h.lockedPaths)
            jw.string(lp);
        jw.endArray();
        jw.key("exe");
        if (h.exe)
            jw.string(slashes(*h.exe));
        else
            jw.null();
        jw.key("cwd");
        if (h.cwd)
            jw.string(slashes(*h.cwd));
        else
            jw.null();
        jw.key("commandLine");
        if (h.commandLine)
            jw.string(*h.commandLine);
        else
            jw.null();
        jw.key("user");
        if (h.user)
            jw.string(*h.user);
        else
            jw.null();
        jw.endObject();
    }
    jw.endArray();
    if (wantKill) {
        jw.key("killResults").beginArray();
        for (const PsActionResult& kr : killResults) {
            jw.beginObject()
                .key("pid")
                .integer(kr.pid)
                .key("ppid")
                .integer(kr.ppid)
                .key("name")
                .string(kr.name)
                .key("createTime")
                .integer(kr.createTime)
                .key("status")
                .string(kr.status)
                .key("detail")
                .string(kr.detail)
                .endObject();
        }
        jw.endArray();
    }
    jw.endObject();
    say(out, jw.text() + "\n");
    return exitCode;
}

int locksCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (!args.empty() && (args[0] == "--help" || args[0] == "-h")) {
        sayHelp(out, locksUsage());
        return 0;
    }
#ifdef _WIN32
    return runLocksWithBackend(args, out, err, makeNativeLocksBackend());
#else
    return runLocksWithBackend(args, out, err, makeLinuxLocksBackend());
#endif
}

int psCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (!args.empty() && (args[0] == "--help" || args[0] == "-h")) {
        sayHelp(out, psUsage());
        return 0;
    }
#ifdef _WIN32
    return runPsWithBackend(args, out, err, makeNativeBackend());
#else
    say(err, "forge ps: Windows only; Linux support requires /proc/<pid> and /proc/net readers\n");
    return 1;
#endif
}

#if defined(FORGE_TESTS) && defined(_WIN32)
int psNativeTests(Sink err)
{
    int failed = 0;
    auto check = [&](bool ok, const char* msg) {
        if (!ok) {
            ++failed;
            say(err, std::string("psNativeTests FAIL: ") + msg + "\n");
        }
    };
    auto appendStr = [](void* ctx, std::string_view s) { static_cast<std::string*>(ctx)->append(s); };
    auto runNative = [&](std::initializer_list<std::string_view> args) -> std::tuple<int, std::string, std::string> {
        std::string o, e;
        std::vector<std::string_view> v(args.begin(), args.end());
        int rc = psCommand(v, Sink{ &o, appendStr }, Sink{ &e, appendStr });
        return { rc, std::move(o), std::move(e) };
    };

    DWORD selfPid = GetCurrentProcessId();
    std::string selfPidStr = std::to_string(selfPid);

    // 1. Live snapshot + --cwd matches GetCurrentDirectoryW
    {
        auto [rc, out, e] = runNative({ "--pid", selfPidStr, "--cwd" });
        auto doc = parseJson(out);
        check(rc == 0 && e.empty() && doc.has_value(), "live snapshot for self PID succeeds");
        if (doc) {
            const auto* sum = doc->get("summary");
            const auto* procs = doc->get("processes");
            check(sum && sum->get("processCount")->intOr() > 10, "live processCount > 10");
            check(sum && sum->get("logicalProcessors")->intOr() >= 1, "logicalProcessors >= 1");
            check(sum && sum->get("systemMemoryBytes")->intOr() > 0, "systemMemoryBytes > 0");
            check(sum && sum->get("accessibleCount")->intOr() + sum->get("accessDeniedCount")->intOr() ==
                             sum->get("processCount")->intOr(),
                  "accessible + denied == total");
            check(procs && procs->arrVal.size() == 1, "matched exactly self PID");
            if (procs && procs->arrVal.size() == 1) {
                const auto& p = procs->arrVal[0];
                check(p.get("pid")->intOr() == selfPid, "self PID matches");
                check(!p.get("accessDenied")->boolOr(true), "self not accessDenied");
                check(p.get("createTime")->intOr() > 0, "self createTime > 0");
                check(p.get("exe")->isString() && !p.get("exe")->strOr().empty(), "self exe present");
                check(p.get("commandLine")->isString(), "self commandLine present");
                check(p.get("user")->isString() && !p.get("user")->strOr().empty(), "self user present");
                check(p.get("cwd")->isString() && !p.get("cwd")->strOr().empty(), "self cwd present");
                wchar_t curDir[MAX_PATH]{};
                DWORD len = GetCurrentDirectoryW(MAX_PATH, curDir);
                if (len > 0) {
                    std::string expectedDir = utf16ToUtf8(std::wstring_view(curDir, len));
                    std::string gotCwd(p.get("cwd")->strOr());
                    if (!gotCwd.empty() && gotCwd.back() == '\\' && !expectedDir.empty() && expectedDir.back() != '\\')
                        gotCwd.pop_back();
                    check(containsIgnoreCase(gotCwd, expectedDir), "self cwd matches GetCurrentDirectoryW");
                }
            }
        }
    }

    // 2. Live --sample-ms 40 computes systemCpuPercent and self cpuPercent
    {
        auto [rc, out, e] = runNative({ "--pid", selfPidStr, "--sample-ms", "40" });
        auto doc = parseJson(out);
        check(rc == 0 && e.empty() && doc.has_value(), "live --sample-ms 40 succeeds");
        if (doc) {
            const auto* sum = doc->get("summary");
            const auto* procs = doc->get("processes");
            check(sum && sum->get("systemCpuPercent")->isNumber(), "systemCpuPercent populated");
            check(procs && procs->arrVal.size() == 1 && procs->arrVal[0].get("cpuPercent")->isNumber(),
                  "self cpuPercent populated");
        }
    }

    // 3. Real ephemeral loopback TCP listener found via --port
    {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s != INVALID_SOCKET) {
                sockaddr_in sin{};
                sin.sin_family = AF_INET;
                sin.sin_addr.S_un.S_addr = htonl(INADDR_LOOPBACK);
                sin.sin_port = 0;
                if (bind(s, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) == 0 && listen(s, 1) == 0) {
                    int slen = sizeof(sin);
                    if (getsockname(s, reinterpret_cast<sockaddr*>(&sin), &slen) == 0) {
                        std::string portStr = std::to_string(ntohs(sin.sin_port));
                        auto [rc, out, e] = runNative({ "--port", portStr });
                        auto doc = parseJson(out);
                        check(rc == 0 && doc && doc->get("processes")->arrVal.size() == 1 &&
                                  doc->get("processes")->arrVal[0].get("pid")->intOr() == selfPid,
                              "live --port finds ephemeral loopback listener on self PID");
                    }
                }
                closesocket(s);
            }
            WSACleanup();
        }
    }

    // 4. Self-kill is refused natively
    {
        auto [rc, out, e] = runNative({ "kill", selfPidStr, "--force" });
        auto doc = parseJson(out);
        check(rc == 1 && doc && doc->get("results")->arrVal.size() == 1 &&
                  doc->get("results")->arrVal[0].get("status")->strOr() == "refused",
              "native self-kill refused");
    }

    // 5. Real spawned child: priority, suspend, resume, create-time mismatch, headless graceful no_window, force kill
    {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        wchar_t cmd[] = L"ping.exe -n 30 127.0.0.1";
        if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            std::string cpid = std::to_string(pi.dwProcessId);
            auto ct = readHandleCreateTime(pi.hProcess);
            check(ct.has_value() && *ct > 0, "child createTime read");

            // priority
            {
                auto [rc, out, e] = runNative({ "priority", cpid, "below_normal" });
                check(rc == 0 && GetPriorityClass(pi.hProcess) == BELOW_NORMAL_PRIORITY_CLASS,
                      "native priority set to below_normal");
            }
            // suspend & verify state (NtSuspendProcess queues a suspend APC; poll briefly under load)
            {
                auto [rc, out, e] = runNative({ "suspend", cpid });
                std::string seenState;
                for (int tries = 0; tries < 50; ++tries) {
                    auto [rc2, out2, e2] = runNative({ "--pid", cpid });
                    if (rc2 == 0) {
                        if (auto doc2 = parseJson(out2); doc2 && doc2->get("processes")->arrVal.size() == 1)
                            seenState = std::string(doc2->get("processes")->arrVal[0].get("state")->strOr());
                    }
                    if (seenState == "suspended")
                        break;
                    Sleep(10);
                }
                check(rc == 0 && seenState == "suspended",
                      ("native suspend sets process state to suspended (rc=" + std::to_string(rc) +
                       " state=" + seenState + ")")
                          .c_str());
            }
            // resume & verify state
            {
                auto [rc, out, e] = runNative({ "resume", cpid });
                std::string seenState;
                for (int tries = 0; tries < 50; ++tries) {
                    auto [rc2, out2, e2] = runNative({ "--pid", cpid });
                    if (rc2 == 0) {
                        if (auto doc2 = parseJson(out2); doc2 && doc2->get("processes")->arrVal.size() == 1)
                            seenState = std::string(doc2->get("processes")->arrVal[0].get("state")->strOr());
                    }
                    if (seenState == "running")
                        break;
                    Sleep(10);
                }
                check(rc == 0 && seenState == "running",
                      ("native resume returns process state to running (rc=" + std::to_string(rc) +
                       " state=" + seenState + ")")
                          .c_str());
            }
            // create-time mismatch refuses and leaves child alive
            {
                auto [rc, out, e] = runNative({ "kill", cpid, "--force", "--create-time", "1" });
                auto doc = parseJson(out);
                check(rc == 1 && doc && doc->get("results")->arrVal[0].get("status")->strOr() == "pid_reused" &&
                          WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT,
                      "native create-time mismatch refuses kill and leaves child alive");
            }
            // graceful kill on headless ping.exe reports no_window and leaves child alive
            {
                auto [rc, out, e] = runNative({ "kill", cpid });
                auto doc = parseJson(out);
                check(rc == 1 && doc && doc->get("results")->arrVal[0].get("status")->strOr() == "no_window" &&
                          WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT,
                      "native graceful kill on headless process returns no_window");
            }
            // force kill with exact create-time terminates child
            {
                std::string ctStr = std::to_string(ct.value_or(0));
                auto [rc, out, e] = runNative({ "kill", cpid, "--force", "--create-time", ctStr });
                check(rc == 0 && WaitForSingleObject(pi.hProcess, 2000) == WAIT_OBJECT_0,
                      "native force kill with create-time terminates child");
            }
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            check(false, "CreateProcessW ping.exe failed");
        }
    }

    // 5b. Every thread that exists when suspend returns is suspended, on a process whose thread
    // pool is still growing: a fresh `pool-churn` child of the tests executable, 50 ms after its
    // start (once the pool has grown, no workers are created and there is nothing to race). It
    // calls nativeSuspendOrResume directly, because through `forge ps suspend` the process snapshot
    // taken first delays the suspend to where the race is rarer (scratch probe on this child: 8 of
    // 40 at 50 ms, 2 to 3 of 40 at 100 to 150 ms). A worker the kernel creates after suspend
    // returns is not counted; suspend cannot stop that (see suspendEscapedThreads). Without the
    // mop-up, 3 of 30 and 10 of 60 rounds here left an existing thread running; with it, none in
    // three runs or in 200 probe runs. 60 rounds pass the old code with probability about 0.9^60,
    // 0.2%.
    {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring command = L"\"" + std::wstring(self) + L"\" --child pool-churn";
        int rounds = 0, escapedRounds = 0;
        for (; rounds < 60; ++rounds) {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                                &si, &pi))
                break;
            Sleep(50);
            PsProcess target;
            target.pid = pi.dwProcessId;
            const bool suspended = nativeSuspendOrResume(target, true, std::nullopt).status == "ok";
            FILETIME returnedTime;
            GetSystemTimePreciseAsFileTime(&returnedTime);
            const std::uint64_t returned =
                (static_cast<std::uint64_t>(returnedTime.dwHighDateTime) << 32) | returnedTime.dwLowDateTime;
            int running = 0;
            forEachThreadOf(pi.dwProcessId, THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION, [&](HANDLE thread) {
                FILETIME created, exited, kernel, user;
                const bool timed = GetThreadTimes(thread, &created, &exited, &kernel, &user) != 0;
                const std::uint64_t createdAt =
                    (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
                const DWORD previous = SuspendThread(thread);
                if (previous == 0 && timed && createdAt < returned)
                    ++running;
                if (previous != static_cast<DWORD>(-1))
                    ResumeThread(thread);
                return true;
            });
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            if (!suspended)
                break;
            if (running)
                ++escapedRounds;
        }
        check(rounds == 60 && escapedRounds == 0,
              ("native suspend holds every thread of a starting pool-churn process (" + std::to_string(escapedRounds) +
               " of " + std::to_string(rounds) + " suspends left a thread running)")
                  .c_str());
    }

    // 6. Real 2-level tree kill (cmd.exe -> ping.exe)
    {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        wchar_t cmd[] = L"cmd.exe /c \"ping.exe -n 30 127.0.0.1 >nul\"";
        if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            std::string rootPid = std::to_string(pi.dwProcessId);
            // Wait up to 1.5s for cmd.exe to spawn ping.exe child
            std::uint32_t childPid = 0;
            for (int tries = 0; tries < 30 && childPid == 0; ++tries) {
                Sleep(50);
                auto [rc, out, e] = runNative({ "--parent", rootPid });
                if (auto doc = parseJson(out); doc && !doc->get("processes")->arrVal.empty())
                    childPid = static_cast<std::uint32_t>(doc->get("processes")->arrVal[0].get("pid")->intOr());
            }
            check(childPid != 0, "2-level tree child discovered via --parent");
            Handle childHandle;
            if (childPid != 0)
                childHandle.reset(OpenProcess(SYNCHRONIZE, FALSE, childPid));

            auto [rc, out, e] = runNative({ "kill", rootPid, "--tree", "--force" });
            auto doc = parseJson(out);
            check(rc == 0 && doc && doc->get("results")->arrVal.size() >= 2, "tree kill terminated >=2 processes");
            check(WaitForSingleObject(pi.hProcess, 2000) == WAIT_OBJECT_0, "tree root exited");
            if (childHandle)
                check(WaitForSingleObject(childHandle.value, 2000) == WAIT_OBJECT_0, "tree child exited");
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            check(false, "CreateProcessW cmd.exe tree failed");
        }
    }

    // 7. Native wait: captures exact exit code (7) and reports timeout
    {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        wchar_t cmd[] = L"cmd.exe /c exit 7";
        if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            auto [rc, out, e] = runNative({ "wait", std::to_string(pi.dwProcessId), "--timeout-ms", "5000" });
            auto doc = parseJson(out);
            bool ok = rc == 0 && doc && doc->get("results")->arrVal.size() == 1 &&
                      (doc->get("results")->arrVal[0].get("status")->strOr() == "exited" ||
                       doc->get("results")->arrVal[0].get("status")->strOr() == "already_exited");
            check(ok, "native wait completes on short-lived process");
            if (doc && doc->get("results")->arrVal[0].get("status")->strOr() == "exited")
                check(doc->get("results")->arrVal[0].get("exitCode")->intOr(-1) == 7, "native wait captures exitCode 7");
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }

        STARTUPINFOW si2{};
        si2.cb = sizeof(si2);
        PROCESS_INFORMATION pi2{};
        wchar_t cmd2[] = L"ping.exe -n 30 127.0.0.1";
        if (CreateProcessW(nullptr, cmd2, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si2, &pi2)) {
            auto [rc, out, e] = runNative({ "wait", std::to_string(pi2.dwProcessId), "--timeout-ms", "40" });
            auto doc = parseJson(out);
            check(rc == 1 && doc && doc->get("results")->arrVal[0].get("status")->strOr() == "timed_out",
                  "native wait times out cleanly");
            TerminateProcess(pi2.hProcess, 1);
            WaitForSingleObject(pi2.hProcess, 2000);
            CloseHandle(pi2.hThread);
            CloseHandle(pi2.hProcess);
        }
    }

    // 8. Live `top --once` renders cleanly on live snapshot
    {
        auto [rc, out, e] = runNative({ "top", "--once", "--interval-ms", "0", "--width", "100", "--height", "12" });
        check(rc == 0 && e.empty() && out.find("forge ps top") != std::string::npos &&
                  out.find("System") != std::string::npos,
              "live top --once renders system header and processes");
    }

    // 9. Live `forge locks` detects exclusive file handle + directory CWD on a child process, then unlocks with --kill
    {
        wchar_t tmpBuf[MAX_PATH]{};
        DWORD tmpLen = GetTempPathW(MAX_PATH, tmpBuf);
        std::wstring lockDir = std::wstring(tmpBuf, tmpLen) + L"forge-locks-native-" + std::to_wstring(selfPid);
        CreateDirectoryW(lockDir.c_str(), nullptr);
        std::wstring lockFile = lockDir + L"\\held.bin";

        SECURITY_ATTRIBUTES inheritable{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
        HANDLE held = CreateFileW(lockFile.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &inheritable, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "created exclusively locked temp file");
        if (held != INVALID_HANDLE_VALUE) {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            wchar_t cmd[] = L"ping.exe -n 30 127.0.0.1";
            if (CreateProcessW(nullptr, cmd, nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, lockDir.c_str(), &si,
                               &pi)) {
                // Close parent copy so ONLY child holds the exclusive (dwShareMode=0) handle!
                CloseHandle(held);
                held = INVALID_HANDLE_VALUE;

                std::string lockFileUtf8 = utf16ToUtf8(lockFile);
                std::string lockDirUtf8 = utf16ToUtf8(lockDir);

                std::string o1, e1;
                std::vector<std::string_view> a1{ lockFileUtf8 };
                int rc1 = locksCommand(a1, Sink{ &o1, appendStr }, Sink{ &e1, appendStr });
                auto doc1 = parseJson(o1);
                check(rc1 == 0 && doc1 && doc1->get("locked")->boolOr() &&
                          doc1->get("holders")->arrVal.size() == 1 &&
                          doc1->get("holders")->arrVal[0].get("pid")->intOr() ==
                              static_cast<std::int64_t>(pi.dwProcessId),
                      "live forge locks detects child holding exclusive dwShareMode=0 file handle");

                std::string o2, e2;
                std::vector<std::string_view> a2{ lockDirUtf8, "--kill", "--force" };
                int rc2 = locksCommand(a2, Sink{ &o2, appendStr }, Sink{ &e2, appendStr });
                auto doc2 = parseJson(o2);
                check(rc2 == 0 && doc2 && doc2->get("locked")->boolOr() &&
                          WaitForSingleObject(pi.hProcess, 3000) == WAIT_OBJECT_0,
                      "live forge locks on directory detects child CWD/file lock and --kill --force unlocks it");

                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            } else {
                CloseHandle(held);
                check(false, "CreateProcessW for locks test failed");
            }
        }
        DeleteFileW(lockFile.c_str());
        RemoveDirectoryW(lockDir.c_str());
    }

    return failed;
}
#endif
