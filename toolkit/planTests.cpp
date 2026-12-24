// Tests of plan.cpp, run by tests.cpp.
#include "tests.h"

namespace {
struct PlanRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

PlanRunCapture runPlan(std::span<const std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    PlanRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    cap.code = runPlanWithIo(args, out, err, io);
    return cap;
}

PlanRunCapture runPlan(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    return runPlan(std::span<const std::string_view>(args.begin(), args.size()), std::move(stdinText), stdinTty);
}

struct PlanRng {
    std::uint64_t s;
    explicit PlanRng(std::uint64_t seed) : s(seed) {}
    std::uint64_t next()
    {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    int range(int lo, int hi) { return lo + static_cast<int>(next() % static_cast<std::uint64_t>(hi - lo + 1)); }
};

void planStrictSchemaAndArithmetic()
{
    // Help, missing/unknown subcommand, TTY stdin guard, malformed JSON, missing file
    CHECK(runPlan({ "--help" }).code == 0 && runPlan({ "-h" }).code == 0);
    CHECK(runPlan({ "check", "--help" }).code == 0 && runPlan({ "waves", "--help" }).code == 0);
    CHECK(runPlan({ "critical", "--help" }).code == 0 && runPlan({ "cut", "--help" }).code == 0);
    CHECK(runPlan({ "schedule", "--help" }).code == 0 && runPlan({ "optimize", "--help" }).code == 0);
    CHECK(runPlan({}).code == 2);
    CHECK(runPlan({ "bogus" }).code == 2);
    auto ttyRes = runPlan({ "check" }, "", true);
    CHECK(ttyRes.code == 2 && ttyRes.out.empty() && ttyRes.err.find("terminal") != std::string::npos);
    CHECK(runPlan({ "check" }, "{not json").code == 2);
    CHECK(runPlan({ "check", "nonexistent_plan_file_12345.json" }).code == 1);

    // Empty tasks: [] is valid across all 6 subcommands
    const std::string emptyPlan = R"({"tasks":[]})";
    {
        auto r = runPlan({ "check" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("valid")->boolOr() && j->get("taskCount")->intOr(-1) == 0);
    }
    {
        auto r = runPlan({ "waves" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("waves")->arrVal.empty() && j->get("ready")->arrVal.empty());
    }
    {
        auto r = runPlan({ "critical" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("makespan")->intOr(-1) == 0 &&
              j->get("structuralChokePoints")->arrVal.empty() && j->get("criticalChokePoints")->arrVal.empty());
    }
    {
        auto r = runPlan({ "cut" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "disconnected" && j->get("cutWeight")->intOr(-1) == 0);
    }
    {
        auto r = runPlan({ "schedule" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("makespan")->intOr(-1) == 0 &&
              j->get("entries")->arrVal.empty());
    }
    {
        auto r = runPlan({ "optimize", "--deadline", "0" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("makespan")->intOr(-1) == 0);
    }

    // Strict integer & duplicate/unknown key & resource schema rejections (all exit 2)
    const char* badSchemas[] = {
        R"({"tasks":[{"id":"a","duration":1.5}]})",
        R"({"tasks":[{"id":"a","duration":1.0}]})",
        R"({"tasks":[{"id":"a","duration":1e2}]})",
        R"({"tasks":[{"id":"a","duration":-1}]})",
        R"({"tasks":[{"id":"a","cost":-5}]})",
        R"({"workers":0,"tasks":[]})",
        R"({"workers":1.5,"tasks":[]})",
        R"({"capacities":{"gpu":0},"tasks":[]})",
        R"({"tasks":[],"tasks":[]})",
        R"({"tasks":[{"id":"a","duration":1,"duration":2}]})",
        R"({"capacities":{"gpu":1,"gpu":2},"tasks":[]})",
        R"({"unknownTop":1,"tasks":[]})",
        R"({"tasks":[{"id":"a","unknownField":1}]})",
        R"({"meta":123,"tasks":[]})",
        R"({"tasks":[{"id":"a","meta":"notobj"}]})",
        R"({"tasks":[{"id":""}]})",
        R"({"tasks":[{"id":"a","modes":[]}]})",
        R"({"tasks":[{"id":"a","duration":1,"modes":[{"name":"m","duration":1,"cost":0}]}]})",
        R"({"tasks":[{"id":"a","cost":1,"modes":[{"name":"m","duration":1,"cost":0}]}]})",
        R"({"tasks":[{"id":"a","locks":["x"],"modes":[{"name":"m","duration":1,"cost":0}]}]})",
        R"({"tasks":[{"id":"a","modes":[{"name":"m","duration":1,"cost":0},{"name":"m","duration":2,"cost":0}]}]})",
        R"({"capacities":{"gpu":2},"tasks":[{"id":"a","locks":["gpu"]}]})",
        R"({"capacities":{"gpu":1},"tasks":[{"id":"a","locks":["gpu"],"uses":{"gpu":1}}]})",
        R"({"capacities":{"gpu":1},"tasks":[{"id":"a","uses":{"cpu":1}}]})",
        R"({"capacities":{"gpu":1},"tasks":[{"id":"a","uses":{"gpu":2}}]})",
        R"({"tasks":[{"id":"m","duration":0,"locks":["x"]}]})",
        R"({"capacities":{"gpu":1},"tasks":[{"id":"m","duration":0,"uses":{"gpu":1}}]})",
    };
    for (const char* bad : badSchemas) {
        auto r = runPlan({ "check" }, bad);
        CHECK(r.code == 2 && r.out.empty() && !r.err.empty());
    }

    // Valid meta preserved verbatim on --reduce and --emit-plan; lock with capacity 1 allowed
    {
        const std::string withMeta =
            R"({"meta":{"ver":1.5,"owner":"team"},"capacities":{"db":1},"tasks":[{"id":"a","duration":2,"locks":["db"],"meta":{"tag":"x"}},{"id":"b","after":["a"],"modes":[{"name":"n","duration":3,"cost":10},{"name":"f","duration":1,"cost":20}]},{"id":"c","after":["a","b"],"duration":1}]})";
        auto red = runPlan({ "check", "--reduce" }, withMeta);
        CHECK(red.code == 0 && red.err.empty());
        auto rj = parseJson(red.out);
        CHECK(rj && rj->get("meta") && rj->get("meta")->get("ver")->numRaw == "1.5");
        CHECK(rj && rj->get("tasks")->arrVal[2].get("after")->arrVal.size() == 1);

        auto opt = runPlan({ "optimize", "--deadline", "5", "--emit-plan" }, withMeta);
        CHECK(opt.code == 0 && opt.err.empty());
        auto oj = parseJson(opt.out);
        CHECK(oj && oj->get("meta") && oj->get("meta")->get("ver")->numRaw == "1.5");
        CHECK(oj && oj->get("tasks")->arrVal[1].get("modes") == nullptr &&
              oj->get("tasks")->arrVal[1].get("duration")->intOr() == 1);
    }

    // INT64_MAX overflow guards (exit 1, distinct from schema exit 2 and infeasibility)
    {
        const std::string ovfPlan =
            R"({"tasks":[{"id":"a","duration":9223372036854775807},{"id":"b","after":["a"],"duration":1}]})";
        auto rCrit = runPlan({ "critical" }, ovfPlan);
        CHECK(rCrit.code == 1 && rCrit.err.find("overflow") != std::string::npos);
        auto rSched = runPlan({ "schedule" }, ovfPlan);
        CHECK(rSched.code == 1 && rSched.err.find("overflow") != std::string::npos);
    }
    {
        const std::string ovfSlip = R"({"tasks":[{"id":"a","duration":9223372036854775807}]})";
        auto r = runPlan({ "critical", "--slip", "a:+1" }, ovfSlip);
        CHECK(r.code == 1 && r.err.find("overflow") != std::string::npos);
    }
    {
        const std::string ovfOpt =
            R"({"tasks":[{"id":"a","duration":1,"cost":9223372036854775807},{"id":"b","duration":1,"cost":1}]})";
        auto r = runPlan({ "optimize", "--deadline", "5" }, ovfOpt);
        CHECK(r.code == 1 && r.err.find("overflow") != std::string::npos);
    }
}

void planCheckWavesAndCriticalOracles()
{
    // 1. Self-loop, duplicate IDs, unknown dependency, duplicate after
    {
        auto r = runPlan({ "check" }, R"({"tasks":[{"id":"a","after":["a"]}]})");
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("valid")->boolOr() && j->get("sccs")->arrVal.size() == 1);
        if (j && j->get("sccs")->arrVal.size() == 1) {
            const auto& cyc = j->get("sccs")->arrVal[0].get("cycle")->arrVal;
            CHECK(cyc.size() == 2 && cyc[0].strOr() == "a" && cyc[1].strOr() == "a");
        }
        CHECK(runPlan({ "check", "--reduce" }, R"({"tasks":[{"id":"a","after":["a"]}]})").code == 1);
    }
    {
        auto r = runPlan({ "check" }, R"({"tasks":[{"id":"a"},{"id":"a"}]})");
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("valid")->boolOr() && j->get("duplicateIds")->arrVal.size() == 1);
    }
    {
        auto r = runPlan({ "check" }, R"({"tasks":[{"id":"a","after":["missing"]}]})");
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("valid")->boolOr() && j->get("unknownDependencies")->arrVal.size() == 1);
    }
    {
        // Multi-SCC with shortest cycle witness (2-cycle inside a 4-node SCC + separate 3-cycle)
        const std::string multiCycle = R"({"tasks":[
            {"id":"a","after":["d","b"]},
            {"id":"b","after":["a"]},
            {"id":"c","after":["b"]},
            {"id":"d","after":["c"]},
            {"id":"x","after":["z"]},
            {"id":"y","after":["x"]},
            {"id":"z","after":["y"]}
        ]})";
        auto r = runPlan({ "check" }, multiCycle);
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && j->get("sccs")->arrVal.size() == 2);
        if (j && j->get("sccs")->arrVal.size() == 2) {
            const auto& s0 = j->get("sccs")->arrVal[0];
            const auto& c0 = s0.get("cycle")->arrVal;
            // Shortest cycle in {a,b,c,d} is a->b->a (length 2, 3 vertices including close)
            CHECK(s0.get("shortestInScc")->boolOr() && c0.size() == 3 && c0[0].strOr() == "a" &&
                  c0[1].strOr() == "b" && c0[2].strOr() == "a");
            const auto& c1 = j->get("sccs")->arrVal[1].get("cycle")->arrVal;
            CHECK(c1.size() == 4 && c1[0].strOr() == "x" && c1[3].strOr() == "x");
        }
    }

    // 2. Transitive reduction vs brute-force reachability oracle on 40 random DAGs
    PlanRng rng(0x501A2026ULL);
    int trMismatches = 0;
    for (int trial = 0; trial < 40; ++trial) {
        int n = rng.range(4, 12);
        std::vector<std::vector<bool>> adj(n, std::vector<bool>(n, false));
        for (int u = 0; u < n; ++u)
            for (int v = u + 1; v < n; ++v)
                if (rng.range(0, 99) < 40)
                    adj[u][v] = true;

        // Brute-force transitive closure
        auto reach = adj;
        for (int k = 0; k < n; ++k)
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j)
                    if (reach[i][k] && reach[k][j])
                        reach[i][j] = true;

        int expectedRedundant = 0;
        for (int u = 0; u < n; ++u) {
            for (int v = u + 1; v < n; ++v) {
                if (!adj[u][v])
                    continue;
                bool viaMid = false;
                for (int k = u + 1; k < v; ++k)
                    if (reach[u][k] && reach[k][v])
                        viaMid = true;
                if (viaMid)
                    ++expectedRedundant;
            }
        }

        std::string json = "{\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"after\":[";
            bool first = true;
            for (int u = 0; u < v; ++u) {
                if (adj[u][v]) {
                    if (!first)
                        json += ",";
                    first = false;
                    json += "\"t" + std::to_string(u) + "\"";
                }
            }
            json += "]}";
        }
        json += "]}";

        auto r = runPlan({ "check" }, json);
        auto j = parseJson(r.out);
        if (r.code != 0 || !j || static_cast<int>(j->get("redundantEdges")->arrVal.size()) != expectedRedundant) {
            ++trMismatches;
            continue;
        }
        auto red = runPlan({ "check", "--reduce" }, json);
        auto recheck = runPlan({ "check" }, red.out);
        auto rj = parseJson(recheck.out);
        if (red.code != 0 || recheck.code != 0 || !rj || !rj->get("redundantEdges")->arrVal.empty())
            ++trMismatches;
    }
    CHECK(trMismatches == 0);

    // 3. waves: --done closure rejection, --reach, --group report-only, --text, --mermaid
    {
        const std::string p = R"({"tasks":[
            {"id":"a","group":"g1"},
            {"id":"b","after":["a"],"group":"g1"},
            {"id":"c","after":["b"],"group":"g2"},
            {"id":"d","after":["a"],"group":"g2"}
        ]})";
        // Non-closed --done B without A must exit 2 citing A
        auto badDone = runPlan({ "waves", "--done", "b" }, p);
        CHECK(badDone.code == 2 && badDone.err.find("'a'") != std::string::npos);

        // Closed --done a --done b leaves c (wave 0) and d (wave 0)
        auto goodDone = runPlan({ "waves", "--done", "a", "--done", "b" }, p);
        auto gj = parseJson(goodDone.out);
        CHECK(goodDone.code == 0 && gj && gj->get("ready")->arrVal.size() == 2 &&
              gj->get("ready")->arrVal[0].strOr() == "c" && gj->get("ready")->arrVal[1].strOr() == "d");

        // --reach d drops b and c, keeping only {a, d}
        auto reach = runPlan({ "waves", "--reach", "d" }, p);
        auto rj = parseJson(reach.out);
        CHECK(reach.code == 0 && rj && rj->get("taskCount")->intOr() == 2);

        // --group g2 preserves full-graph wave numbers (d=1, c=2) and reports externalIncoming
        auto grp = runPlan({ "waves", "--group", "g2" }, p);
        auto grpJ = parseJson(grp.out);
        CHECK(grp.code == 0 && grpJ && grpJ->get("taskWaves")->get("d")->intOr(-1) == 1 &&
              grpJ->get("taskWaves")->get("c")->intOr(-1) == 2 &&
              grpJ->get("externalIncoming")->arrVal.size() == 2);

        CHECK(runPlan({ "waves", "--text" }, p).code == 0);
        CHECK(runPlan({ "waves", "--mermaid" }, p).out.find("graph LR") != std::string::npos);
    }

    // 4. CPM & Dominator Choke Points vs brute-force oracle on 35 random DAGs (including zero-duration milestones)
    int cpmDomMismatches = 0;
    for (int trial = 0; trial < 35; ++trial) {
        int n = rng.range(3, 10);
        std::vector<int> dur(n);
        for (int i = 0; i < n; ++i)
            dur[i] = (rng.range(0, 9) == 0) ? 0 : rng.range(1, 7);
        std::vector<std::vector<int>> succ(n), pred(n);
        for (int u = 0; u < n; ++u)
            for (int v = u + 1; v < n; ++v)
                if (rng.range(0, 99) < 35) {
                    succ[u].push_back(v);
                    pred[v].push_back(u);
                }

        // Brute-force longest path & source-to-sink reachability
        std::vector<int> sources, sinks;
        for (int v = 0; v < n; ++v) {
            if (pred[v].empty())
                sources.push_back(v);
            if (succ[v].empty())
                sinks.push_back(v);
        }

        // Brute-force all source-to-sink paths
        std::vector<std::pair<int, std::vector<int>>> allPaths;
        std::vector<int> curPath;
        std::function<void(int, int)> enumPaths = [&](int u, int len) {
            curPath.push_back(u);
            if (succ[u].empty()) {
                allPaths.push_back({ len + dur[u], curPath });
            } else {
                for (int w : succ[u])
                    enumPaths(w, len + dur[u]);
            }
            curPath.pop_back();
        };
        for (int s : sources)
            enumPaths(s, 0);

        int bfMakespan = 0;
        for (const auto& [len, p] : allPaths)
            bfMakespan = std::max(bfMakespan, len);

        int bfCritCount = 0;
        std::vector<int> bfStructHit(n, 0), bfCritHit(n, 0);
        for (const auto& [len, p] : allPaths) {
            for (int v : p)
                ++bfStructHit[v];
            if (len == bfMakespan) {
                ++bfCritCount;
                for (int v : p)
                    ++bfCritHit[v];
            }
        }
        std::set<std::string> expStructChokes, expCritChokes;
        for (int v = 0; v < n; ++v) {
            if (bfStructHit[v] == static_cast<int>(allPaths.size()))
                expStructChokes.insert("t" + std::to_string(v));
            if (bfCritHit[v] == bfCritCount)
                expCritChokes.insert("t" + std::to_string(v));
        }

        std::string json = "{\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"duration\":" + std::to_string(dur[v]) + ",\"after\":[";
            for (std::size_t k = 0; k < pred[v].size(); ++k) {
                if (k)
                    json += ",";
                json += "\"t" + std::to_string(pred[v][k]) + "\"";
            }
            json += "]}";
        }
        json += "]}";

        auto r = runPlan({ "critical" }, json);
        auto j = parseJson(r.out);
        if (r.code != 0 || !j) {
            ++cpmDomMismatches;
            continue;
        }
        if (j->get("makespan")->intOr(-1) != bfMakespan || j->get("criticalPathCount")->intOr(-1) != bfCritCount) {
            ++cpmDomMismatches;
            continue;
        }
        std::set<std::string> gotStruct, gotCrit;
        for (const auto& x : j->get("structuralChokePoints")->arrVal)
            gotStruct.insert(x.strVal);
        for (const auto& x : j->get("criticalChokePoints")->arrVal)
            gotCrit.insert(x.strVal);
        if (gotStruct != expStructChokes || gotCrit != expCritChokes)
            ++cpmDomMismatches;
    }
    CHECK(cpmDomMismatches == 0);

    // 5. Disconnected components have no structural choke points; diamond chain saturates criticalPathCount
    {
        const std::string disc = R"({"tasks":[{"id":"a","duration":3},{"id":"b","duration":2}]})";
        auto r = runPlan({ "critical" }, disc);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("structuralChokePoints")->arrVal.empty() &&
              j->get("criticalChokePoints")->arrVal.size() == 1 &&
              j->get("criticalChokePoints")->arrVal[0].strOr() == "a");
    }
    {
        // 65 consecutive diamonds => 2^65 critical paths -> saturates int64_t
        std::string json = "{\"tasks\":[{\"id\":\"d0\",\"duration\":0}";
        for (int k = 0; k < 65; ++k) {
            std::string prev = "d" + std::to_string(k);
            std::string a = "a" + std::to_string(k);
            std::string b = "b" + std::to_string(k);
            std::string nxt = "d" + std::to_string(k + 1);
            json += ",{\"id\":\"" + a + "\",\"after\":[\"" + prev + "\"],\"duration\":1}";
            json += ",{\"id\":\"" + b + "\",\"after\":[\"" + prev + "\"],\"duration\":1}";
            json += ",{\"id\":\"" + nxt + "\",\"after\":[\"" + a + "\",\"" + b + "\"],\"duration\":0}";
        }
        json += "]}";
        auto r = runPlan({ "critical", "--top", "5" }, json);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("criticalPathsSaturated")->boolOr() && j->get("truncated")->boolOr() &&
              j->get("criticalPaths")->arrVal.size() == 5 && j->get("makespan")->intOr() == 65);
    }

    // 6. --slip sensitivity, blast radius, and --group report-only preservation
    {
        const std::string p = R"({"tasks":[
            {"id":"a:1","duration":2,"cost":10,"group":"be"},
            {"id":"b","after":["a:1"],"duration":5,"cost":20,"group":"be"},
            {"id":"c","after":["a:1"],"duration":3,"cost":15,"group":"fe"},
            {"id":"d","after":["b","c"],"duration":1,"cost":5,"group":"qa"}
        ]})";
        auto r = runPlan({ "critical", "--slip", "c:+4", "--group", "fe" }, p);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("makespan")->intOr() == 8); // full-graph makespan preserved under --group!
        CHECK(j && j->get("tasks")->arrVal.size() == 1 && j->get("tasks")->arrVal[0].get("id")->strOr() == "c" &&
              j->get("tasks")->arrVal[0].get("blastRadius")->intOr(-1) == 1);
        CHECK(j && j->get("slip") && j->get("slip")->get("oldMakespan")->intOr() == 8 &&
              j->get("slip")->get("newMakespan")->intOr() == 10 &&
              j->get("slip")->get("makespanDelta")->intOr() == 2 &&
              j->get("slip")->get("newlyCritical")->arrVal.size() == 1 &&
              j->get("slip")->get("newlyCritical")->arrVal[0].strOr() == "c");
        CHECK(runPlan({ "critical", "--text" }, p).code == 0);
        CHECK(runPlan({ "critical", "--mermaid" }, p).out.find("classDef critical") != std::string::npos);
    }
}

void planCutOracleAndEdgeCases()
{
    // 1. Edge cases: disconnected, zero-weight cut vs disconnected, overlapping from/to, direct edge, INT64_MAX
    {
        const std::string disc = R"({"tasks":[{"id":"a"},{"id":"b"}]})";
        auto r = runPlan({ "cut", "--from", "a", "--to", "b" }, disc);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "disconnected" && j->get("cutWeight")->intOr(-1) == 0);
    }
    {
        // Zero-duration intermediate task => status "cut" with cutWeight 0 (distinct from
        // "disconnected")
        const std::string zeroMid =
            R"({"tasks":[{"id":"a","duration":5},{"id":"m","after":["a"],"duration":0},{"id":"b","after":["m"],"duration":5}]})";
        auto r = runPlan({ "cut", "--vertex", "--weight", "duration", "--from", "a", "--to", "b" }, zeroMid);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "cut" && j->get("cutWeight")->intOr(-1) == 0 &&
              j->get("cutVertices")->arrVal.size() == 1 && j->get("cutVertices")->arrVal[0].strOr() == "m");
    }
    {
        // Overlapping from & to
        const std::string overlap = R"({"tasks":[{"id":"a","duration":3},{"id":"b","after":["a"],"duration":4}]})";
        auto protV = runPlan({ "cut", "--vertex", "--from", "a", "--to", "a" }, overlap);
        auto pj = parseJson(protV.out);
        CHECK(protV.code == 1 && pj && pj->get("status")->strOr() == "unseparable");

        auto edgeOverlap = runPlan({ "cut", "--edge", "--from", "a", "--to", "a" }, overlap);
        auto ej = parseJson(edgeOverlap.out);
        CHECK(edgeOverlap.code == 1 && ej && ej->get("status")->strOr() == "unseparable");

        auto incV = runPlan({ "cut", "--vertex", "--weight", "duration", "--include-endpoints", "--from", "a", "--to", "a" },
                            overlap);
        auto ij = parseJson(incV.out);
        CHECK(incV.code == 0 && ij && ij->get("status")->strOr() == "cut" && ij->get("cutWeight")->intOr() == 3 &&
              ij->get("cutVertices")->arrVal.size() == 1 && ij->get("cutVertices")->arrVal[0].strOr() == "a");

        // Direct from->to edge: unseparable under protected vertex cut, cuttable under --edge
        auto directProt = runPlan({ "cut", "--vertex", "--from", "a", "--to", "b" }, overlap);
        CHECK(directProt.code == 1 && parseJson(directProt.out)->get("status")->strOr() == "unseparable");
        auto directEdge = runPlan({ "cut", "--edge", "--from", "a", "--to", "b" }, overlap);
        auto dej = parseJson(directEdge.out);
        CHECK(directEdge.code == 0 && dej && dej->get("status")->strOr() == "cut" && dej->get("cutWeight")->intOr() == 1);

        // --edge with --weight duration rejected (exit 2)
        CHECK(runPlan({ "cut", "--edge", "--weight", "duration" }, overlap).code == 2);
    }
    {
        // Exact INT64_MAX single-vertex cut succeeds without sentinel confusion; 2 * INT64_MAX
        // overflows cleanly
        const std::string hugeSingle =
            R"({"tasks":[{"id":"s","duration":1},{"id":"m","after":["s"],"duration":9223372036854775807},{"id":"t","after":["m"],"duration":1}]})";
        auto r1 = runPlan({ "cut", "--vertex", "--weight", "duration", "--from", "s", "--to", "t" }, hugeSingle);
        auto j1 = parseJson(r1.out);
        CHECK(r1.code == 0 && j1 && j1->get("status")->strOr() == "cut" &&
              j1->get("cutWeight")->intOr() == std::numeric_limits<std::int64_t>::max());

        const std::string hugeDouble = R"({"tasks":[
            {"id":"s","duration":1},
            {"id":"m1","after":["s"],"duration":9223372036854775807},
            {"id":"m2","after":["s"],"duration":9223372036854775807},
            {"id":"t","after":["m1","m2"],"duration":1}
        ]})";
        auto r2 = runPlan({ "cut", "--vertex", "--weight", "duration", "--from", "s", "--to", "t" }, hugeDouble);
        CHECK(r2.code == 1 && r2.err.find("overflow") != std::string::npos);
    }

    // 2. Dinic vertex & edge cuts vs brute-force subset oracle on 40 random DAGs
    PlanRng rng(0xC0704A5EULL);
    int cutMismatches = 0;
    for (int trial = 0; trial < 40; ++trial) {
        int n = rng.range(4, 9);
        std::vector<int> cost(n);
        for (int i = 0; i < n; ++i)
            cost[i] = rng.range(0, 8);
        std::vector<std::vector<int>> adj(n);
        std::vector<std::pair<int, int>> edges;
        for (int u = 0; u < n; ++u) {
            for (int v = u + 1; v < n; ++v) {
                if (rng.range(0, 99) < 35) {
                    adj[u].push_back(v);
                    edges.emplace_back(u, v);
                }
            }
        }
        int src = 0, dst = n - 1;

        auto connectedWithRemovedVerts = [&](int mask) {
            if ((mask & (1 << src)) || (mask & (1 << dst)))
                return false;
            std::vector<bool> vis(n, false);
            std::queue<int> q;
            vis[src] = true;
            q.push(src);
            while (!q.empty()) {
                int u = q.front();
                q.pop();
                if (u == dst)
                    return true;
                for (int v : adj[u]) {
                    if (!(mask & (1 << v)) && !vis[v]) {
                        vis[v] = true;
                        q.push(v);
                    }
                }
            }
            return false;
        };

        std::string json = "{\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"cost\":" + std::to_string(cost[v]) + ",\"after\":[";
            bool first = true;
            for (auto [u, w] : edges) {
                if (w == v) {
                    if (!first)
                        json += ",";
                    first = false;
                    json += "\"t" + std::to_string(u) + "\"";
                }
            }
            json += "]}";
        }
        json += "]}";

        // Vertex cut (cost-weighted, protected endpoints)
        bool initiallyConn = connectedWithRemovedVerts(0);
        int bfMinV = std::numeric_limits<int>::max();
        if (initiallyConn) {
            int midCount = n - 2;
            for (int m = 0; m < (1 << midCount); ++m) {
                int mask = m << 1;
                if (!connectedWithRemovedVerts(mask)) {
                    int w = 0;
                    for (int i = 1; i < n - 1; ++i)
                        if (mask & (1 << i))
                            w += cost[i];
                    bfMinV = std::min(bfMinV, w);
                }
            }
        }
        auto rv = runPlan({ "cut", "--vertex", "--weight", "cost", "--from", "t0", "--to", "t" + std::to_string(n - 1) },
                          json);
        auto jv = parseJson(rv.out);
        if (!jv) {
            ++cutMismatches;
            continue;
        }
        if (!initiallyConn) {
            if (rv.code != 0 || jv->get("status")->strOr() != "disconnected")
                ++cutMismatches;
        } else if (bfMinV == std::numeric_limits<int>::max()) {
            if (rv.code != 1 || jv->get("status")->strOr() != "unseparable")
                ++cutMismatches;
        } else {
            if (rv.code != 0 || jv->get("status")->strOr() != "cut" || jv->get("cutWeight")->intOr(-1) != bfMinV)
                ++cutMismatches;
            // Verify reported cutVertices actually disconnect src->dst and sum to bfMinV
            int cutMask = 0, sumW = 0;
            for (const auto& cid : jv->get("cutVertices")->arrVal) {
                int idx = std::stoi(cid.strVal.substr(1));
                cutMask |= (1 << idx);
                sumW += cost[idx];
            }
            if (sumW != bfMinV || connectedWithRemovedVerts(cutMask))
                ++cutMismatches;
        }

        // Edge cut (unit-weighted) when edges.size() <= 14
        if (edges.size() <= 14) {
            int bfMinE = std::numeric_limits<int>::max();
            if (initiallyConn) {
                int E = static_cast<int>(edges.size());
                for (int em = 0; em < (1 << E); ++em) {
                    int pc = std::popcount(static_cast<unsigned>(em));
                    if (pc >= bfMinE)
                        continue;
                    std::vector<bool> vis(n, false);
                    std::queue<int> q;
                    vis[src] = true;
                    q.push(src);
                    while (!q.empty()) {
                        int u = q.front();
                        q.pop();
                        for (int ei = 0; ei < E; ++ei) {
                            if (edges[ei].first == u && !(em & (1 << ei)) && !vis[edges[ei].second]) {
                                vis[edges[ei].second] = true;
                                q.push(edges[ei].second);
                            }
                        }
                    }
                    if (!vis[dst])
                        bfMinE = pc;
                }
            }
            auto re = runPlan({ "cut", "--edge", "--from", "t0", "--to", "t" + std::to_string(n - 1) }, json);
            auto je = parseJson(re.out);
            if (!je) {
                ++cutMismatches;
            } else if (!initiallyConn) {
                if (re.code != 0 || je->get("status")->strOr() != "disconnected")
                    ++cutMismatches;
            } else if (re.code != 0 || je->get("status")->strOr() != "cut" || je->get("cutWeight")->intOr(-1) != bfMinE) {
                ++cutMismatches;
            } else {
                // Verify reported cutEdges themselves have size bfMinE and disconnect src -> dst
                const auto& ceArr = je->get("cutEdges")->arrVal;
                std::set<std::pair<int, int>> cutEdgeSet;
                for (const auto& ce : ceArr) {
                    int u = std::stoi(ce.get("from")->strVal.substr(1));
                    int v = std::stoi(ce.get("to")->strVal.substr(1));
                    cutEdgeSet.emplace(u, v);
                }
                std::vector<bool> vis(n, false);
                std::queue<int> q;
                vis[src] = true;
                q.push(src);
                while (!q.empty()) {
                    int u = q.front();
                    q.pop();
                    for (auto [eu, ev] : edges) {
                        if (eu == u && !cutEdgeSet.contains({ eu, ev }) && !vis[ev]) {
                            vis[ev] = true;
                            q.push(ev);
                        }
                    }
                }
                if (static_cast<int>(ceArr.size()) != bfMinE || vis[dst])
                    ++cutMismatches;
            }
        }
    }
    CHECK(cutMismatches == 0);
}

void planScheduleOracleAndScale()
{
    // 1. Unconstrained fast path uses CPM
    {
        const std::string p =
            R"({"tasks":[{"id":"a","duration":2},{"id":"b","after":["a"],"duration":3},{"id":"c","after":["a"],"duration":5}]})";
        auto r = runPlan({ "schedule" }, p);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("method")->strOr() == "cpm" && j->get("status")->strOr() == "optimal" &&
              j->get("makespan")->intOr() == 7 && j->get("objectiveScope")->strOr() == "resource-constrained");
    }

    // 2. Mandatory intentional-idle 2-worker lock fixture: A(1)->C(1)->D(3) + B(3), lock {B, C} -> opt 5 (vs non-delay 7)
    {
        const std::string idleFix = R"({"workers":2,"tasks":[
            {"id":"A","duration":1},
            {"id":"B","duration":3,"locks":["L"]},
            {"id":"C","after":["A"],"duration":1,"locks":["L"]},
            {"id":"D","after":["C"],"duration":3}
        ]})";
        auto r = runPlan({ "schedule" }, idleFix);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("makespan")->intOr(-1) == 5);
        // Even with --exact-limit 0 (pure Serial SGS), LFT finds optimal 5!
        auto rSgs = runPlan({ "schedule", "--exact-limit", "0" }, idleFix);
        auto jSgs = parseJson(rSgs.out);
        CHECK(rSgs.code == 0 && jSgs && jSgs->get("method")->strOr() == "sgs-best" &&
              jSgs->get("makespan")->intOr(-1) == 5);
        // Deadline checks: 5 -> optimal (0), 4 -> infeasible (1)
        CHECK(runPlan({ "schedule", "--deadline", "5" }, idleFix).code == 0);
        auto inf = runPlan({ "schedule", "--deadline", "4" }, idleFix);
        CHECK(inf.code == 1 && parseJson(inf.out)->get("status")->strOr() == "infeasible");
        CHECK(runPlan({ "schedule", "--text" }, idleFix).code == 0);
        CHECK(runPlan({ "schedule", "--mermaid" }, idleFix).out.find("gantt") != std::string::npos);
    }

    // 3. Independent exhaustive start-time oracle on 60 random tiny constrained DAGs
    // (workers + locks + multi-unit capacities + zero-duration milestones)
    PlanRng rng(0x5C4ED01EULL);
    int schedOracleMismatches = 0;
    for (int trial = 0; trial < 60; ++trial) {
        int n = rng.range(4, 6);
        int workers = rng.range(1, 3);
        int gpuCap = rng.range(2, 3);
        std::vector<int> dur(n), lockMask(n, 0), gpuUse(n, 0);
        for (int i = 0; i < n; ++i) {
            dur[i] = (rng.range(0, 7) == 0) ? 0 : rng.range(1, 3);
            if (dur[i] > 0) {
                if (rng.range(0, 2) == 0)
                    lockMask[i] |= 1;
                if (rng.range(0, 3) == 0)
                    lockMask[i] |= 2;
                if (rng.range(0, 2) == 0)
                    gpuUse[i] = rng.range(1, gpuCap);
            }
        }
        std::vector<std::vector<int>> preds(n);
        for (int u = 0; u < n; ++u)
            for (int v = u + 1; v < n; ++v)
                if (rng.range(0, 99) < 35)
                    preds[v].push_back(u);

        int horizon = 0;
        for (int d : dur)
            horizon += d;

        // Completely independent brute-force integer-tick start-time search over [0..horizon]
        int bfOpt = horizon;
        std::vector<int> bfStart(n, 0);
        std::vector<int> wOcc(horizon + 1, 0), l0Occ(horizon + 1, 0), l1Occ(horizon + 1, 0), gOcc(horizon + 1, 0);
        std::function<void(int, int)> brute = [&](int idx, int curMax) {
            if (curMax >= bfOpt)
                return;
            if (idx == n) {
                bfOpt = curMax;
                return;
            }
            int est = 0;
            for (int p : preds[idx])
                est = std::max(est, bfStart[p] + dur[p]);
            if (dur[idx] == 0) {
                bfStart[idx] = est;
                brute(idx + 1, std::max(curMax, est));
                return;
            }
            for (int s = est; s + dur[idx] < bfOpt; ++s) {
                bool ok = true;
                for (int t = s; t < s + dur[idx]; ++t) {
                    if (wOcc[t] + 1 > workers || ((lockMask[idx] & 1) && l0Occ[t] > 0) ||
                        ((lockMask[idx] & 2) && l1Occ[t] > 0) || gOcc[t] + gpuUse[idx] > gpuCap) {
                        ok = false;
                        break;
                    }
                }
                if (!ok)
                    continue;
                for (int t = s; t < s + dur[idx]; ++t) {
                    wOcc[t] += 1;
                    if (lockMask[idx] & 1)
                        l0Occ[t] += 1;
                    if (lockMask[idx] & 2)
                        l1Occ[t] += 1;
                    gOcc[t] += gpuUse[idx];
                }
                bfStart[idx] = s;
                brute(idx + 1, std::max(curMax, s + dur[idx]));
                for (int t = s; t < s + dur[idx]; ++t) {
                    wOcc[t] -= 1;
                    if (lockMask[idx] & 1)
                        l0Occ[t] -= 1;
                    if (lockMask[idx] & 2)
                        l1Occ[t] -= 1;
                    gOcc[t] -= gpuUse[idx];
                }
            }
        };
        brute(0, 0);

        // Serialize to JSON and run forge plan schedule
        std::string json = "{\"workers\":" + std::to_string(workers) + ",\"capacities\":{\"gpu\":" +
                           std::to_string(gpuCap) + "},\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"duration\":" + std::to_string(dur[v]) + ",\"after\":[";
            for (std::size_t k = 0; k < preds[v].size(); ++k) {
                if (k)
                    json += ",";
                json += "\"t" + std::to_string(preds[v][k]) + "\"";
            }
            json += "]";
            if (lockMask[v]) {
                json += ",\"locks\":[";
                bool f = true;
                if (lockMask[v] & 1) {
                    json += "\"L0\"";
                    f = false;
                }
                if (lockMask[v] & 2) {
                    if (!f)
                        json += ",";
                    json += "\"L1\"";
                }
                json += "]";
            }
            if (gpuUse[v] > 0)
                json += ",\"uses\":{\"gpu\":" + std::to_string(gpuUse[v]) + "}";
            json += "}";
        }
        json += "]}";

        auto r = runPlan({ "schedule" }, json);
        auto j = parseJson(r.out);
        if (r.code != 0 || !j || j->get("status")->strOr() != "optimal" || j->get("makespan")->intOr(-1) != bfOpt) {
            ++schedOracleMismatches;
            continue;
        }
        // Independent invariant check on returned schedule
        std::vector<int> gotS(n, -1), gotE(n, -1);
        for (const auto& e : j->get("entries")->arrVal) {
            int idx = std::stoi(e.get("id")->strVal.substr(1));
            gotS[idx] = static_cast<int>(e.get("start")->intOr(-1));
            gotE[idx] = static_cast<int>(e.get("end")->intOr(-1));
        }
        bool invOk = true;
        std::vector<int> cw(bfOpt + 1, 0), cl0(bfOpt + 1, 0), cl1(bfOpt + 1, 0), cg(bfOpt + 1, 0);
        for (int v = 0; v < n; ++v) {
            if (gotS[v] < 0 || gotE[v] != gotS[v] + dur[v] || gotE[v] > bfOpt)
                invOk = false;
            for (int p : preds[v])
                if (gotE[p] > gotS[v])
                    invOk = false;
            for (int t = gotS[v]; t < gotE[v]; ++t) {
                cw[t] += 1;
                if (lockMask[v] & 1)
                    cl0[t] += 1;
                if (lockMask[v] & 2)
                    cl1[t] += 1;
                cg[t] += gpuUse[v];
                if (cw[t] > workers || cl0[t] > 1 || cl1[t] > 1 || cg[t] > gpuCap)
                    invOk = false;
            }
        }
        if (!invOk)
            ++schedOracleMismatches;
    }
    CHECK(schedOracleMismatches == 0);

    // 4. Budget-hit status honesty & SGS-suboptimal exact-BnB improvement + large-capacity overflow guard
    {
        // Classic 2-worker bin-packing {3,3,2,2,2}: all 4 SGS rules give 7, exact-bnb proves 6.
        const std::string binPack = R"({"workers":2,"tasks":[
            {"id":"a","duration":3},
            {"id":"b","duration":3},
            {"id":"c","duration":2},
            {"id":"d","duration":2},
            {"id":"e","duration":2}
        ]})";
        auto sgsOnly = runPlan({ "schedule", "--exact-limit", "0" }, binPack);
        auto sj = parseJson(sgsOnly.out);
        CHECK(sgsOnly.code == 0 && sj && sj->get("makespan")->intOr(-1) == 7);
        auto exactBp = runPlan({ "schedule" }, binPack);
        auto ej = parseJson(exactBp.out);
        CHECK(exactBp.code == 0 && ej && ej->get("status")->strOr() == "optimal" &&
              ej->get("makespan")->intOr(-1) == 6);

        // Large capacity near INT64_MAX must not wrap signed addition and allow concurrent overload
        const std::string bigCap =
            R"({"capacities":{"mem":9223372036854775807},"tasks":[{"id":"a","duration":5,"uses":{"mem":5000000000000000000}},{"id":"b","duration":5,"uses":{"mem":5000000000000000000}}]})";
        auto rBig = runPlan({ "schedule" }, bigCap);
        auto jBig = parseJson(rBig.out);
        CHECK(rBig.code == 0 && jBig && jBig->get("status")->strOr() == "optimal" &&
              jBig->get("makespan")->intOr(-1) == 10);

        // Root energy bound ceil(9/2)=5 <= deadline 5, opt=6.
        // With --max-nodes 1 BnB cannot prove infeasibility -> "unknown" (never "infeasible");
        // with full search BnB proves "infeasible".
        const std::string threeTasks = R"({"workers":2,"tasks":[
            {"id":"a","duration":3},
            {"id":"b","duration":3},
            {"id":"c","duration":3}
        ]})";
        auto unk = runPlan({ "schedule", "--max-nodes", "1", "--deadline", "5" }, threeTasks);
        auto uj = parseJson(unk.out);
        CHECK(unk.code == 1 && uj && uj->get("status")->strOr() == "unknown");
        auto provedInf = runPlan({ "schedule", "--deadline", "5" }, threeTasks);
        auto ij = parseJson(provedInf.out);
        CHECK(provedInf.code == 1 && ij && ij->get("status")->strOr() == "infeasible");
    }

    // 5. Large-scale 5,000-task mixed DAG with huge 10^9 durations + sweep-line invariant verification
    {
        const int N = 5000;
        const std::int64_t baseDur = 1000000000LL;
        std::vector<std::int64_t> durs(N);
        std::vector<std::vector<int>> preds(N);
        std::vector<int> lockOf(N, -1);
        std::vector<int> gpuOf(N, 0);
        std::string json;
        json.reserve(450000);
        json += "{\"workers\":8,\"capacities\":{\"gpu\":4},\"tasks\":[";
        for (int i = 0; i < N; ++i) {
            if (i)
                json += ",";
            durs[i] = (i % 25 == 0) ? 0 : (baseDur + (i % 7) * 100000000LL);
            json += "{\"id\":\"n" + std::to_string(i) + "\",\"duration\":" + std::to_string(durs[i]);
            if (i >= 10) {
                int p1 = i - 10;
                preds[i].push_back(p1);
                json += ",\"after\":[\"n" + std::to_string(p1) + "\"";
                if (i % 3 == 0 && i >= 13) {
                    int p2 = i - 13;
                    preds[i].push_back(p2);
                    json += ",\"n" + std::to_string(p2) + "\"";
                }
                json += "]";
            }
            if (durs[i] > 0 && i % 50 == 1) {
                lockOf[i] = i % 4;
                json += ",\"locks\":[\"lk" + std::to_string(lockOf[i]) + "\"]";
            }
            if (durs[i] > 0 && i % 10 == 2) {
                gpuOf[i] = 2;
                json += ",\"uses\":{\"gpu\":2}";
            }
            json += "}";
        }
        json += "]}";

        auto r = runPlan({ "schedule" }, json);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("method")->strOr() == "sgs-best" &&
              j->get("entries")->arrVal.size() == static_cast<std::size_t>(N));
        if (j && j->get("entries")->arrVal.size() == static_cast<std::size_t>(N)) {
            std::vector<std::int64_t> st(N, -1), en(N, -1);
            std::map<std::int64_t, std::int64_t> wEv, gEv;
            std::map<std::int64_t, std::int64_t> lkEv[4];
            for (const auto& e : j->get("entries")->arrVal) {
                int idx = std::stoi(e.get("id")->strVal.substr(1));
                st[idx] = e.get("start")->intOr(-1);
                en[idx] = e.get("end")->intOr(-1);
                if (durs[idx] > 0) {
                    wEv[st[idx]] += 1;
                    wEv[en[idx]] -= 1;
                    if (gpuOf[idx] > 0) {
                        gEv[st[idx]] += gpuOf[idx];
                        gEv[en[idx]] -= gpuOf[idx];
                    }
                    if (lockOf[idx] >= 0) {
                        lkEv[lockOf[idx]][st[idx]] += 1;
                        lkEv[lockOf[idx]][en[idx]] -= 1;
                    }
                }
            }
            bool scaleOk = true;
            std::int64_t ms = j->get("makespan")->intOr(-1);
            for (int i = 0; i < N; ++i) {
                if (st[i] < 0 || en[i] != st[i] + durs[i] || en[i] > ms)
                    scaleOk = false;
                for (int p : preds[i])
                    if (en[p] > st[i])
                        scaleOk = false;
            }
            auto checkCap = [&](const std::map<std::int64_t, std::int64_t>& ev, std::int64_t cap) {
                std::int64_t cur = 0;
                for (auto [t, d] : ev) {
                    (void)t;
                    cur += d;
                    if (cur < 0 || cur > cap)
                        scaleOk = false;
                }
            };
            checkCap(wEv, 8);
            checkCap(gEv, 4);
            for (int k = 0; k < 4; ++k)
                checkCap(lkEv[k], 1);
            CHECK(scaleOk);
        }
    }
}

void planOptimizeOracleAndWorkflow()
{
    // 1. Biclique {A, B} -> {C, D} recognized as SP-poset (sp-dp); N-poset rejected -> dtctp-bnb
    {
        const std::string biclique = R"({"tasks":[
            {"id":"A","modes":[{"name":"s","duration":4,"cost":10},{"name":"f","duration":2,"cost":30}]},
            {"id":"B","modes":[{"name":"s","duration":5,"cost":10},{"name":"f","duration":2,"cost":25}]},
            {"id":"C","after":["A","B"],"modes":[{"name":"s","duration":4,"cost":10},{"name":"f","duration":2,"cost":20}]},
            {"id":"D","after":["A","B"],"modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]}
        ]})";
        auto r = runPlan({ "optimize", "--deadline", "5" }, biclique);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("method")->strOr() == "sp-dp" && j->get("status")->strOr() == "optimal" &&
              j->get("objectiveScope")->strOr() == "precedence-only" && j->get("makespan")->intOr() <= 5 &&
              j->get("totalCost")->intOr() == 85);

        // --max-states 1 forces SP-DP fallback to dtctp-bnb (still optimal!)
        auto rFall = runPlan({ "optimize", "--deadline", "5", "--max-states", "1" }, biclique);
        auto jf = parseJson(rFall.out);
        CHECK(rFall.code == 0 && jf && jf->get("method")->strOr() == "dtctp-bnb" &&
              jf->get("status")->strOr() == "optimal" && jf->get("totalCost")->intOr() == 85);
    }
    {
        // Forbidden N-poset: A->B, C->B, C->D
        const std::string nPoset = R"({"tasks":[
            {"id":"A","modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]},
            {"id":"B","after":["A","C"],"modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]},
            {"id":"C","modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]},
            {"id":"D","after":["C"],"modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]}
        ]})";
        auto r = runPlan({ "optimize", "--deadline", "4" }, nPoset);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("method")->strOr() == "dtctp-bnb" && j->get("status")->strOr() == "optimal");
    }

    // 2. Mandatory 5-task non-nested crashing fixture encoded as discrete modes!
    // A->B, A->E->D, C->D; durations (2->1, 3->2, 3->2, 2->1, 1->0); crash costs (5, 1, 1, 5, 2)
    // Initial makespan = 5. Deadline 4 -> cost 4 ({B,C,E}). Deadline 3 -> cost 12 ({A,B,C,D}, E uncrashed! NOT 14!).
    {
        const std::string nonNested = R"({"tasks":[
            {"id":"A","modes":[{"name":"n","duration":2,"cost":0},{"name":"c","duration":1,"cost":5}]},
            {"id":"B","after":["A"],"modes":[{"name":"n","duration":3,"cost":0},{"name":"c","duration":2,"cost":1}]},
            {"id":"C","modes":[{"name":"n","duration":3,"cost":0},{"name":"c","duration":2,"cost":1}]},
            {"id":"E","after":["A"],"modes":[{"name":"n","duration":1,"cost":0},{"name":"c","duration":0,"cost":2}]},
            {"id":"D","after":["E","C"],"modes":[{"name":"n","duration":2,"cost":0},{"name":"c","duration":1,"cost":5}]}
        ]})";
        auto r4 = runPlan({ "optimize", "--deadline", "4" }, nonNested);
        auto j4 = parseJson(r4.out);
        CHECK(r4.code == 0 && j4 && j4->get("status")->strOr() == "optimal" &&
              j4->get("method")->strOr() == "dtctp-bnb" && j4->get("totalCost")->intOr(-1) == 4);

        auto r3 = runPlan({ "optimize", "--deadline", "3" }, nonNested);
        auto j3 = parseJson(r3.out);
        CHECK(r3.code == 0 && j3 && j3->get("status")->strOr() == "optimal" &&
              j3->get("method")->strOr() == "dtctp-bnb" && j3->get("totalCost")->intOr(-1) == 12);

        // Infeasible deadline 2 -> feasibility-check exit 1; --emit-plan writes nothing on stdout
        auto r2 = runPlan({ "optimize", "--deadline", "2" }, nonNested);
        auto j2 = parseJson(r2.out);
        CHECK(r2.code == 1 && j2 && j2->get("status")->strOr() == "infeasible" &&
              j2->get("method")->strOr() == "feasibility-check");
        auto r2Emit = runPlan({ "optimize", "--deadline", "2", "--emit-plan" }, nonNested);
        CHECK(r2Emit.code == 1 && r2Emit.out.empty());

        // --max-nodes 1 at deadline 4 (root lb=0 < 4) returns honest "feasible" (never "optimal")
        auto rCap = runPlan({ "optimize", "--deadline", "4", "--max-nodes", "1" }, nonNested);
        auto jCap = parseJson(rCap.out);
        CHECK(rCap.code == 0 && jCap && jCap->get("status")->strOr() == "feasible");

        // Two-stage workflow: optimize --emit-plan piped into schedule
        auto emitted = runPlan({ "optimize", "--deadline", "3", "--emit-plan" }, nonNested);
        CHECK(emitted.code == 0 && emitted.err.empty());
        auto piped = runPlan({ "schedule", "-j", "2" }, emitted.out);
        auto pj = parseJson(piped.out);
        CHECK(piped.code == 0 && pj && pj->get("status")->strOr() == "optimal" && pj->get("makespan")->intOr() >= 3);
    }

    // 2b. Regression: overflowing all-cheapest seed in dtctp-bnb --budget still finds finite optimum,
    //     and deep 10,000-node chain does not overflow thread stack in critical/cut/optimize.
    {
        const std::string hugeSeedNPoset = R"({"tasks":[
            {"id":"A","modes":[{"name":"f","duration":1,"cost":10},{"name":"s","duration":9223372036854775807,"cost":0}]},
            {"id":"B","after":["A","C"],"modes":[{"name":"f","duration":1,"cost":10},{"name":"s","duration":10,"cost":0}]},
            {"id":"C","duration":1,"cost":0},
            {"id":"D","after":["C"],"duration":1,"cost":0}
        ]})";
        auto rHuge = runPlan({ "optimize", "--budget", "20" }, hugeSeedNPoset);
        auto jHuge = parseJson(rHuge.out);
        CHECK(rHuge.code == 0 && jHuge && jHuge->get("status")->strOr() == "optimal" &&
              jHuge->get("method")->strOr() == "dtctp-bnb" && jHuge->get("makespan")->intOr(-1) == 2 &&
              jHuge->get("totalCost")->intOr(-1) == 20);

        // Deep 10,000-node chain (must stay iterative without overflowing Windows' 1 MB stack)
        std::string chain;
        chain.reserve(800000);
        chain += "{\"tasks\":[";
        for (int i = 0; i < 10000; ++i) {
            if (i)
                chain += ",";
            chain += "{\"id\":\"c" + std::to_string(i) + "\"";
            if (i > 0)
                chain += ",\"after\":[\"c" + std::to_string(i - 1) + "\"]";
            chain += ",\"modes\":[{\"name\":\"s\",\"duration\":2,\"cost\":0},{\"name\":\"f\",\"duration\":1,\"cost\":1}]}";
        }
        chain += "]}";
        auto rc = runPlan({ "critical", "--top", "1" }, chain);
        auto jc = parseJson(rc.out);
        CHECK(rc.code == 0 && jc && jc->get("makespan")->intOr(-1) == 20000 &&
              jc->get("criticalPaths")->arrVal.size() == 1);
        auto rcv = runPlan({ "cut", "--vertex", "--from", "c0", "--to", "c9999" }, chain);
        auto jcv = parseJson(rcv.out);
        CHECK(rcv.code == 0 && jcv && jcv->get("status")->strOr() == "cut" && jcv->get("cutWeight")->intOr(-1) == 1);
        auto rce = runPlan({ "cut", "--edge", "--from", "c0", "--to", "c9999" }, chain);
        auto jce = parseJson(rce.out);
        CHECK(rce.code == 0 && jce && jce->get("status")->strOr() == "cut" && jce->get("cutWeight")->intOr(-1) == 1);
        auto ro = runPlan({ "optimize", "--deadline", "15000", "--max-nodes", "20" }, chain);
        auto jo = parseJson(ro.out);
        CHECK(ro.code == 0 && jo && jo->get("method")->strOr() == "dtctp-bnb" &&
              jo->get("makespan")->intOr(-1) <= 15000);
    }

    // 3. Exhaustive mode-enumeration oracle on 50 random SP & non-SP DAGs under both --deadline and --budget
    PlanRng rng(0x0D71F12EULL);
    int optMismatches = 0;
    int spCount = 0, bnbCount = 0;
    for (int trial = 0; trial < 50; ++trial) {
        int n = rng.range(4, 7);
        std::vector<std::vector<int>> preds(n);
        for (int u = 0; u < n; ++u)
            for (int v = u + 1; v < n; ++v)
                if (rng.range(0, 99) < 40)
                    preds[v].push_back(u);

        struct M {
            int d;
            int c;
        };
        std::vector<std::vector<M>> tModes(n);
        for (int v = 0; v < n; ++v) {
            int k = rng.range(1, 3);
            for (int m = 0; m < k; ++m)
                tModes[v].push_back({ rng.range(0, 8), rng.range(0, 20) });
        }

        // Brute-force enumerate all mode combinations
        int totalComb = 1;
        for (int v = 0; v < n; ++v)
            totalComb *= static_cast<int>(tModes[v].size());

        std::vector<std::pair<int, int>> allOutcomes;
        allOutcomes.reserve(totalComb);
        int minMs = std::numeric_limits<int>::max(), maxMs = 0;
        int minCost = std::numeric_limits<int>::max(), maxCost = 0;
        std::vector<int> es(n, 0);
        for (int code = 0; code < totalComb; ++code) {
            int tmp = code;
            int cost = 0;
            int ms = 0;
            for (int v = 0; v < n; ++v) {
                int m = tmp % static_cast<int>(tModes[v].size());
                tmp /= static_cast<int>(tModes[v].size());
                int e = 0;
                for (int p : preds[v])
                    e = std::max(e, es[p]);
                es[v] = e + tModes[v][m].d;
                ms = std::max(ms, es[v]);
                cost += tModes[v][m].c;
            }
            allOutcomes.emplace_back(ms, cost);
            minMs = std::min(minMs, ms);
            maxMs = std::max(maxMs, ms);
            minCost = std::min(minCost, cost);
            maxCost = std::max(maxCost, cost);
        }

        std::string json = "{\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"after\":[";
            for (std::size_t k = 0; k < preds[v].size(); ++k) {
                if (k)
                    json += ",";
                json += "\"t" + std::to_string(preds[v][k]) + "\"";
            }
            json += "],\"modes\":[";
            for (std::size_t m = 0; m < tModes[v].size(); ++m) {
                if (m)
                    json += ",";
                json += "{\"name\":\"m" + std::to_string(m) + "\",\"duration\":" + std::to_string(tModes[v][m].d) +
                        ",\"cost\":" + std::to_string(tModes[v][m].c) + "}";
            }
            json += "]}";
        }
        json += "]}";

        // Test --deadline at midpoint
        int T = (minMs + maxMs) / 2;
        int bfBestCost = std::numeric_limits<int>::max();
        for (auto [ms, c] : allOutcomes)
            if (ms <= T)
                bfBestCost = std::min(bfBestCost, c);
        auto rD = runPlan({ "optimize", "--deadline", std::to_string(T) }, json);
        auto jD = parseJson(rD.out);
        if (rD.code != 0 || !jD || jD->get("status")->strOr() != "optimal" ||
            jD->get("totalCost")->intOr(-1) != bfBestCost || jD->get("makespan")->intOr(-1) > T) {
            ++optMismatches;
        } else {
            if (jD->get("method")->strOr() == "sp-dp")
                ++spCount;
            else if (jD->get("method")->strOr() == "dtctp-bnb")
                ++bnbCount;
        }

        // Test --budget at midpoint
        int B = (minCost + maxCost) / 2;
        int bfBestMs = std::numeric_limits<int>::max();
        for (auto [ms, c] : allOutcomes)
            if (c <= B)
                bfBestMs = std::min(bfBestMs, ms);
        auto rB = runPlan({ "optimize", "--budget", std::to_string(B) }, json);
        auto jB = parseJson(rB.out);
        if (rB.code != 0 || !jB || jB->get("status")->strOr() != "optimal" ||
            jB->get("makespan")->intOr(-1) != bfBestMs || jB->get("totalCost")->intOr(-1) > B) {
            ++optMismatches;
        }
    }
    CHECK(optMismatches == 0 && spCount > 0 && bnbCount > 0);
}

void planSchedulePinTests()
{
    // 1. Unconstrained CPM with --pin: pinned task stays fixed, downstream shifts, pinned[] emitted
    {
        const std::string plan = R"({
            "tasks": [
                {"id": "a", "duration": 2},
                {"id": "b", "after": ["a"], "duration": 3},
                {"id": "c", "after": ["b"], "duration": 2}
            ]
        })";
        auto r = runPlan({ "schedule", "--pin", "b:5" }, plan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("method")->strOr() == "cpm" &&
              j->get("makespan")->intOr(-1) == 10);
        const JsonValue* pinned = j ? j->get("pinned") : nullptr;
        CHECK(pinned && pinned->arrVal.size() == 1 && pinned->arrVal[0].get("id")->strOr() == "b" &&
              pinned->arrVal[0].get("start")->intOr(-1) == 5 && pinned->arrVal[0].get("end")->intOr(-1) == 8);
        std::map<std::string, std::pair<std::int64_t, std::int64_t>> se;
        if (j && j->get("entries")) {
            for (const auto& e : j->get("entries")->arrVal)
                se[std::string(e.get("id")->strOr())] = { e.get("start")->intOr(-1), e.get("end")->intOr(-1) };
        }
        CHECK(se["a"] == std::make_pair(std::int64_t{ 0 }, std::int64_t{ 2 }) &&
              se["b"] == std::make_pair(std::int64_t{ 5 }, std::int64_t{ 8 }) &&
              se["c"] == std::make_pair(std::int64_t{ 8 }, std::int64_t{ 10 }));
        auto rt = runPlan({ "schedule", "--pin", "b:5", "--text" }, plan);
        CHECK(rt.code == 0 && rt.out.find("[pinned]") != std::string::npos);
    }

    // 2. Constrained RCPSP with --pin: lock reservation around pinned task & task ID containing ':'
    {
        const std::string plan = R"({
            "workers": 2,
            "tasks": [
                {"id": "db:a", "duration": 2, "locks": ["db"]},
                {"id": "db:b", "duration": 3, "locks": ["db"]},
                {"id": "db:c", "duration": 2, "locks": ["db"]}
            ]
        })";
        auto r = runPlan({ "schedule", "--pin", "db:b:2" }, plan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("makespan")->intOr(-1) == 7);
        std::map<std::string, std::pair<std::int64_t, std::int64_t>> se;
        if (j && j->get("entries")) {
            for (const auto& e : j->get("entries")->arrVal)
                se[std::string(e.get("id")->strOr())] = { e.get("start")->intOr(-1), e.get("end")->intOr(-1) };
        }
        CHECK(se["db:b"] == std::make_pair(std::int64_t{ 2 }, std::int64_t{ 5 }) &&
              ((se["db:a"] == std::make_pair(std::int64_t{ 0 }, std::int64_t{ 2 }) &&
                se["db:c"] == std::make_pair(std::int64_t{ 5 }, std::int64_t{ 7 })) ||
               (se["db:c"] == std::make_pair(std::int64_t{ 0 }, std::int64_t{ 2 }) &&
                se["db:a"] == std::make_pair(std::int64_t{ 5 }, std::int64_t{ 7 }))));
    }

    // 3. Pinned-successor pinLf forces unpinned predecessor to run BEFORE another unpinned task
    {
        const std::string plan = R"({
            "workers": 1,
            "tasks": [
                {"id": "a_other", "duration": 3},
                {"id": "z_pred", "duration": 2},
                {"id": "p_succ", "after": ["z_pred"], "duration": 2}
            ]
        })";
        // Exact BnB and sgs-best (--exact-limit 0) both must schedule z_pred at [0, 2) before
        // p_succ at [2, 4).
        for (const char* lim : { "24", "0" }) {
            auto r = runPlan({ "schedule", "--pin", "p_succ:2", "--exact-limit", lim }, plan);
            auto j = parseJson(r.out);
            CHECK(r.code == 0 && j && j->get("makespan")->intOr(-1) == 7);
            std::map<std::string, std::pair<std::int64_t, std::int64_t>> se;
            if (j && j->get("entries")) {
                for (const auto& e : j->get("entries")->arrVal)
                    se[std::string(e.get("id")->strOr())] = { e.get("start")->intOr(-1), e.get("end")->intOr(-1) };
            }
            CHECK(se["z_pred"] == std::make_pair(std::int64_t{ 0 }, std::int64_t{ 2 }) &&
                  se["p_succ"] == std::make_pair(std::int64_t{ 2 }, std::int64_t{ 4 }) &&
                  se["a_other"] == std::make_pair(std::int64_t{ 4 }, std::int64_t{ 7 }));
        }
    }

    // 4. Infeasible pin cases (all exit 1, status: "infeasible", infeasibleReason present)
    {
        // Pin before earliest precedence start (es)
        const std::string chain = R"({"tasks":[{"id":"a","duration":3},{"id":"b","after":["a"],"duration":2}]})";
        auto r1 = runPlan({ "schedule", "--pin", "b:2" }, chain);
        auto j1 = parseJson(r1.out);
        CHECK(r1.code == 1 && j1 && j1->get("status")->strOr() == "infeasible" &&
              j1->get("infeasibleReason") && !j1->get("infeasibleReason")->strOr().empty());

        // Transitive precedence violation between two pinned tasks: a(2) -> m(3) -> b(2), pin a:0,
        // b:4 (needs >=5)
        const std::string chain3 = R"({
            "tasks": [
                {"id": "a", "duration": 2},
                {"id": "m", "after": ["a"], "duration": 3},
                {"id": "b", "after": ["m"], "duration": 2}
            ]
        })";
        auto r2 = runPlan({ "schedule", "--pin", "a:0", "--pin", "b:4" }, chain3);
        auto j2 = parseJson(r2.out);
        CHECK(r2.code == 1 && j2 && j2->get("status")->strOr() == "infeasible" &&
              j2->get("infeasibleReason") && !j2->get("infeasibleReason")->strOr().empty());

        // Pinned tasks directly overcommit worker/lock capacity
        const std::string par = R"({"workers":1,"tasks":[{"id":"a","duration":3},{"id":"b","duration":3}]})";
        auto r3 = runPlan({ "schedule", "--pin", "a:0", "--pin", "b:2" }, par);
        auto j3 = parseJson(r3.out);
        CHECK(r3.code == 1 && j3 && j3->get("status")->strOr() == "infeasible" &&
              j3->get("infeasibleReason")->strOr().find("workers") != std::string::npos);

        // Pre-validation passes (pinned tasks don't overlap, precedence ok), but exact-bnb proves
        // unpinned predecessors A and B cannot both finish before their pinned successors on 1
        // worker.
        const std::string squeezed = R"({
            "workers": 1,
            "tasks": [
                {"id": "a", "duration": 2},
                {"id": "p", "after": ["a"], "duration": 2},
                {"id": "b", "duration": 2},
                {"id": "q", "after": ["b"], "duration": 2}
            ]
        })";
        auto r4 = runPlan({ "schedule", "--pin", "p:2", "--pin", "q:4" }, squeezed);
        auto j4 = parseJson(r4.out);
        CHECK(r4.code == 1 && j4 && j4->get("status")->strOr() == "infeasible" &&
              j4->get("method")->strOr() == "exact-bnb" && j4->get("infeasibleReason"));
    }

    // 5. CLI validation errors for --pin (all exit 2)
    {
        const std::string p = R"({"tasks":[{"id":"a","duration":2},{"id":"b","after":["a"],"duration":2}]})";
        CHECK(runPlan({ "schedule", "--pin", "missing:0" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "a:0", "--pin", "a:0" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "a:0", "--pin", "a:1" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "a:-1" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "nocolon" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", ":5" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "a:" }, p).code == 2);
        // --reach drops b, so pinning b fails with unknown task ID (exit 2)
        CHECK(runPlan({ "schedule", "--reach", "a", "--pin", "b:2" }, p).code == 2);
    }
}

void planDiffTests()
{
    const std::string dir = makeTempDir();
    const std::string oldPath = dir + "old.json";
    const std::string newPath = dir + "new.json";
    const std::string cycPath = dir + "cyc.json";

    const std::string oldPlan = R"({
        "workers": 2,
        "tasks": [
            {"id": "a", "duration": 3, "cost": 10, "group": "core"},
            {"id": "b", "after": ["a"], "duration": 4, "cost": 20, "group": "core", "locks": ["db"]},
            {"id": "c", "after": ["a"], "duration": 2, "cost": 5, "group": "ui"},
            {"id": "old_only", "after": ["c"], "duration": 1, "cost": 3}
        ]
    })";
    const std::string newPlan = R"({
        "workers": 2,
        "tasks": [
            {"id": "a", "duration": 2, "cost": 15, "group": "platform"},
            {"id": "b", "after": ["a"], "duration": 2, "cost": 20, "group": "core", "locks": ["cache"]},
            {"id": "c", "after": ["a"], "duration": 5, "cost": 5, "group": "ui"},
            {"id": "new_only", "after": ["c"], "duration": 2, "cost": 7}
        ]
    })";
    const std::string cycPlan = R"({
        "tasks": [
            {"id": "a", "after": ["b"], "duration": 1},
            {"id": "b", "after": ["a"], "duration": 1}
        ]
    })";

    writeFixture(oldPath, oldPlan);
    writeFixture(newPath, newPlan);
    writeFixture(cycPath, cycPlan);

    // 1. Help & CLI error cases
    CHECK(runPlan({ "diff", "--help" }).code == 0);
    CHECK(runPlan({ "diff", oldPath }).code == 2);
    CHECK(runPlan({ "diff", "-", "-" }, oldPlan).code == 2);
    CHECK(runPlan({ "diff", "-", newPath }, "", true).code == 2);

    // 2. Structural + CPM impact diff
    {
        auto r = runPlan({ "diff", oldPath, newPath });
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("oldValid")->boolOr() && j->get("newValid")->boolOr());
        CHECK(j->get("addedTasks")->arrVal.size() == 1 && j->get("addedTasks")->arrVal[0].strOr() == "new_only");
        CHECK(j->get("removedTasks")->arrVal.size() == 1 && j->get("removedTasks")->arrVal[0].strOr() == "old_only");
        CHECK(j->get("modifiedTasks")->arrVal.size() == 3);
        CHECK(j->get("addedEdges")->arrVal.size() == 1 && j->get("removedEdges")->arrVal.size() == 1);
        // Old CPM: a(3)->b(4) makespan 7, cost 38. New CPM: a(2)->c(5)->new_only(2) makespan 9,
        // cost 47.
        CHECK(j->get("oldMakespan")->intOr(-1) == 7 && j->get("newMakespan")->intOr(-1) == 9 &&
              j->get("makespanDelta")->intOr(0) == 2 && j->get("oldTotalCost")->intOr(-1) == 38 &&
              j->get("newTotalCost")->intOr(-1) == 47 && j->get("costDelta")->intOr(0) == 9);
        // Criticality shifted from {a, b} to {a, c, new_only}
        std::set<std::string> newlyCrit, noLongerCrit;
        for (const auto& v : j->get("newlyCritical")->arrVal)
            newlyCrit.emplace(v.strOr());
        for (const auto& v : j->get("noLongerCritical")->arrVal)
            noLongerCrit.emplace(v.strOr());
        CHECK(newlyCrit == std::set<std::string>({ "c", "new_only" }) &&
              noLongerCrit == std::set<std::string>({ "b" }));
        // b and c both shifted es from 3 -> 2 (delta -1); churn = 1 added + 1 removed + 2 shifted =
        // 4
        CHECK(j->get("startShifts")->arrVal.size() == 2 && j->get("churnCount")->intOr(-1) == 4 &&
              !j->get("slackChanges")->arrVal.empty());
    }

    // 3. Scheduled diff with -j 2 and --pin on <new>
    {
        auto r = runPlan({ "diff", "--jobs", "2", "--pin", "c:4", oldPath, newPath });
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("scheduleDiff"));
        const JsonValue* sd = j->get("scheduleDiff");
        CHECK(sd->get("oldStatus")->strOr() == "optimal" && sd->get("newStatus")->strOr() == "optimal" &&
              sd->get("oldMakespan")->intOr(-1) == 7 && sd->get("newMakespan")->intOr(-1) == 11 &&
              sd->get("makespanDelta")->intOr(0) == 4 && sd->get("movedTasks")->arrVal.size() == 3 &&
              sd->get("churnCount")->intOr(-1) == 5);
    }

    // 4. Stdin ('-') + --text + cyclic plan structural diff vs --schedule rejection
    {
        auto rs = runPlan({ "diff", "-", newPath }, oldPlan);
        auto js = parseJson(rs.out);
        CHECK(rs.code == 0 && js && js->get("makespanDelta")->intOr(0) == 2);

        auto rt = runPlan({ "diff", "--text", "--schedule", oldPath, newPath });
        CHECK(rt.code == 0 && rt.out.find("cpm:") != std::string::npos && rt.out.find("schedule:") != std::string::npos);

        auto rc = runPlan({ "diff", oldPath, cycPath });
        auto jc = parseJson(rc.out);
        CHECK(rc.code == 0 && jc && jc->get("oldValid")->boolOr() && !jc->get("newValid")->boolOr() &&
              !jc->get("oldMakespan"));

        auto rcs = runPlan({ "diff", "--schedule", oldPath, cycPath });
        CHECK(rcs.code == 1 && rcs.err.find("acyclic") != std::string::npos);
    }

    removeAll(dir);
}

void planMcfCrashTests()
{
    // 1. Strict schema validation for minDuration / crashCostPerUnit
    const char* badCrashSchemas[] = {
        R"({"tasks":[{"id":"a","duration":3,"minDuration":4,"crashCostPerUnit":1}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":1}]})",
        R"({"tasks":[{"id":"a","duration":3,"crashCostPerUnit":2}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":-1,"crashCostPerUnit":1}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":1,"crashCostPerUnit":-1}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":1.5,"crashCostPerUnit":1}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":0,"crashCostPerUnit":1,"locks":["db"]}]})",
        R"({"tasks":[{"id":"a","minDuration":1,"crashCostPerUnit":1,"modes":[{"name":"n","duration":2,"cost":0}]}]})",
    };
    for (const char* s : badCrashSchemas) {
        auto r = runPlan({ "check" }, s);
        CHECK(r.code == 2);
    }

    // check --reduce preserves minDuration & crashCostPerUnit verbatim
    {
        const std::string withRedundant = R"({
            "tasks": [
                {"id": "a", "duration": 3, "minDuration": 1, "crashCostPerUnit": 4},
                {"id": "b", "after": ["a"], "duration": 2},
                {"id": "c", "after": ["a", "b"], "duration": 2}
            ]
        })";
        auto rr = runPlan({ "check", "--reduce" }, withRedundant);
        auto jr = parseJson(rr.out);
        CHECK(rr.code == 0 && jr && jr->get("tasks")->arrVal[0].get("minDuration")->intOr(-1) == 1 &&
              jr->get("tasks")->arrVal[0].get("crashCostPerUnit")->intOr(-1) == 4 &&
              jr->get("tasks")->arrVal[2].get("after")->arrVal.size() == 1);
    }

    // 2. MANDATORY 5-task uncrashing counterexample (spec §5.6)
    // A->B, A->E->D, C->D; dur (2,3,3,2,1), minDur (1,2,2,1,0), crashCost (5,1,1,5,2)
    {
        const std::string counterexample = R"({
            "tasks": [
                {"id": "A", "duration": 2, "minDuration": 1, "crashCostPerUnit": 5},
                {"id": "B", "after": ["A"], "duration": 3, "minDuration": 2, "crashCostPerUnit": 1},
                {"id": "C", "duration": 3, "minDuration": 2, "crashCostPerUnit": 1},
                {"id": "E", "after": ["A"], "duration": 1, "minDuration": 0, "crashCostPerUnit": 2},
                {"id": "D", "after": ["C", "E"], "duration": 2, "minDuration": 1, "crashCostPerUnit": 5}
            ]
        })";

        // --deadline 4 => cost 4, crashes {B, C, E}
        auto r4 = runPlan({ "optimize", "--deadline", "4" }, counterexample);
        auto j4 = parseJson(r4.out);
        CHECK(r4.code == 0 && j4 && j4->get("status")->strOr() == "optimal" &&
              j4->get("method")->strOr() == "mcf-crash" && j4->get("makespan")->intOr(-1) == 4 &&
              j4->get("totalCost")->intOr(-1) == 4);

        // --deadline 3 => cost 12 (NOT 14!), crashes {A, B, C, D} and UNCRASHES E (crashedBy == 0)
        auto r3 = runPlan({ "optimize", "--deadline", "3" }, counterexample);
        auto j3 = parseJson(r3.out);
        CHECK(r3.code == 0 && j3 && j3->get("status")->strOr() == "optimal" &&
              j3->get("method")->strOr() == "mcf-crash" && j3->get("makespan")->intOr(-1) == 3 &&
              j3->get("totalCost")->intOr(-1) == 12);
        std::map<std::string, std::int64_t> crashed;
        if (j3 && j3->get("assignments")) {
            for (const auto& a : j3->get("assignments")->arrVal)
                crashed[std::string(a.get("id")->strOr())] = a.get("crashedBy")->intOr(-1);
        }
        CHECK(crashed["A"] == 1 && crashed["B"] == 1 && crashed["C"] == 1 && crashed["D"] == 1 && crashed["E"] == 0);

        // --budget queries
        auto rb12 = runPlan({ "optimize", "--budget", "12" }, counterexample);
        auto jb12 = parseJson(rb12.out);
        CHECK(rb12.code == 0 && jb12 && jb12->get("makespan")->intOr(-1) == 3 && jb12->get("totalCost")->intOr(-1) == 12);

        auto rb11 = runPlan({ "optimize", "--budget", "11" }, counterexample);
        auto jb11 = parseJson(rb11.out);
        CHECK(rb11.code == 0 && jb11 && jb11->get("makespan")->intOr(-1) == 4 && jb11->get("totalCost")->intOr(-1) == 4);

        auto rb3 = runPlan({ "optimize", "--budget", "3" }, counterexample);
        auto jb3 = parseJson(rb3.out);
        CHECK(rb3.code == 0 && jb3 && jb3->get("makespan")->intOr(-1) == 5 && jb3->get("totalCost")->intOr(-1) == 0);

        // --pareto exact breakpoints: (3, 12), (4, 4), (5, 0)
        auto rp = runPlan({ "optimize", "--pareto" }, counterexample);
        auto jp = parseJson(rp.out);
        CHECK(rp.code == 0 && jp && jp->get("status")->strOr() == "optimal" &&
              jp->get("method")->strOr() == "mcf-crash" && jp->get("frontierKind")->strOr() == "breakpoints" &&
              jp->get("complete")->boolOr() && jp->get("totalPoints")->intOr(-1) == 3 &&
              !jp->get("truncated")->boolOr());
        const JsonValue* pts = jp ? jp->get("points") : nullptr;
        CHECK(pts && pts->arrVal.size() == 3 &&
              pts->arrVal[0].get("makespan")->intOr(-1) == 3 && pts->arrVal[0].get("totalCost")->intOr(-1) == 12 &&
              pts->arrVal[0].get("slope")->intOr(-1) == 8 &&
              pts->arrVal[1].get("makespan")->intOr(-1) == 4 && pts->arrVal[1].get("totalCost")->intOr(-1) == 4 &&
              pts->arrVal[1].get("slope")->intOr(-1) == 4 &&
              pts->arrVal[2].get("makespan")->intOr(-1) == 5 && pts->arrVal[2].get("totalCost")->intOr(-1) == 0);

        // --emit-plan strips minDuration/crashCostPerUnit and pipes into check + schedule
        auto re = runPlan({ "optimize", "--deadline", "3", "--emit-plan" }, counterexample);
        auto je = parseJson(re.out);
        CHECK(re.code == 0 && je && !je->get("tasks")->arrVal[0].get("minDuration") &&
              !je->get("tasks")->arrVal[0].get("crashCostPerUnit"));
        auto rc = runPlan({ "check" }, re.out);
        auto rs = runPlan({ "schedule" }, re.out);
        auto js = parseJson(rs.out);
        CHECK(rc.code == 0 && rs.code == 0 && js && js->get("makespan")->intOr(-1) == 3);
    }

    // 3. Exhaustive brute-force oracle on 35 random crashing DAGs (including 0-cost crashes & multi-unit ranges)
    {
        PlanRng rng(0xC4A54123ULL);
        int mismatches = 0;
        for (int trial = 0; trial < 35; ++trial) {
            int n = rng.range(5, 6);
            std::vector<std::vector<int>> preds(n);
            for (int u = 0; u < n; ++u)
                for (int v = u + 1; v < n; ++v)
                    if (rng.range(0, 99) < 42)
                        preds[v].push_back(u);

            std::vector<int> dur(n), minDur(n), baseCost(n), crashCost(n);
            int totalComb = 1;
            for (int v = 0; v < n; ++v) {
                int span = rng.range(0, 3);
                minDur[v] = rng.range(0, 4);
                dur[v] = minDur[v] + span;
                baseCost[v] = rng.range(0, 5);
                crashCost[v] = (rng.range(0, 5) == 0) ? 0 : rng.range(1, 10);
                totalComb *= (span + 1);
            }

            // Brute-force optimal cost for every achievable makespan
            std::map<int, int> bfBestCostForMs;
            int minMs = std::numeric_limits<int>::max(), maxMs = 0;
            int minCost = std::numeric_limits<int>::max(), maxCost = 0;
            std::vector<int> ef(n, 0);
            for (int code = 0; code < totalComb; ++code) {
                int tmp = code;
                int ms = 0;
                int cost = 0;
                for (int v = 0; v < n; ++v) {
                    int span = dur[v] - minDur[v];
                    int crashed = tmp % (span + 1);
                    tmp /= (span + 1);
                    int d = dur[v] - crashed;
                    int e = 0;
                    for (int p : preds[v])
                        e = std::max(e, ef[p]);
                    ef[v] = e + d;
                    ms = std::max(ms, ef[v]);
                    cost += baseCost[v] + crashed * crashCost[v];
                }
                auto it = bfBestCostForMs.find(ms);
                if (it == bfBestCostForMs.end() || cost < it->second)
                    bfBestCostForMs[ms] = cost;
                minMs = std::min(minMs, ms);
                maxMs = std::max(maxMs, ms);
                minCost = std::min(minCost, cost);
                maxCost = std::max(maxCost, cost);
            }

            auto bfMinCostByDeadline = [&](int T) {
                int best = std::numeric_limits<int>::max();
                for (auto [m, c] : bfBestCostForMs)
                    if (m <= T)
                        best = std::min(best, c);
                return best;
            };
            auto bfMinMsByBudget = [&](int B) {
                int best = std::numeric_limits<int>::max();
                for (auto [m, c] : bfBestCostForMs)
                    if (c <= B)
                        best = std::min(best, m);
                return best;
            };

            std::string json = "{\"tasks\":[";
            for (int v = 0; v < n; ++v) {
                if (v)
                    json += ",";
                json += "{\"id\":\"t" + std::to_string(v) + "\",\"after\":[";
                for (std::size_t k = 0; k < preds[v].size(); ++k) {
                    if (k)
                        json += ",";
                    json += "\"t" + std::to_string(preds[v][k]) + "\"";
                }
                json += "],\"duration\":" + std::to_string(dur[v]) + ",\"cost\":" + std::to_string(baseCost[v]) +
                        ",\"minDuration\":" + std::to_string(minDur[v]) +
                        ",\"crashCostPerUnit\":" + std::to_string(crashCost[v]) + "}";
            }
            json += "]}";

            // Check --deadline at minMs, midpoint, and maxMs
            for (int T : { minMs, (minMs + maxMs) / 2, maxMs }) {
                auto r = runPlan({ "optimize", "--deadline", std::to_string(T) }, json);
                auto j = parseJson(r.out);
                if (r.code != 0 || !j || j->get("method")->strOr() != "mcf-crash" ||
                    j->get("totalCost")->intOr(-1) != bfMinCostByDeadline(T) || j->get("makespan")->intOr(-1) > T) {
                    ++mismatches;
                }
            }

            // Check --budget at minCost and midpoint
            for (int B : { minCost, (minCost + maxCost) / 2 }) {
                auto r = runPlan({ "optimize", "--budget", std::to_string(B) }, json);
                auto j = parseJson(r.out);
                if (r.code != 0 || !j || j->get("method")->strOr() != "mcf-crash" ||
                    j->get("makespan")->intOr(-1) != bfMinMsByBudget(B) || j->get("totalCost")->intOr(-1) > B) {
                    ++mismatches;
                }
            }

            // Check --pareto breakpoints reproduce exact min cost at EVERY integer makespan in
            // [minMs, maxMs]
            auto rp = runPlan({ "optimize", "--pareto" }, json);
            auto jp = parseJson(rp.out);
            if (rp.code != 0 || !jp || !jp->get("points") || jp->get("points")->arrVal.empty()) {
                ++mismatches;
            } else {
                const auto& pts = jp->get("points")->arrVal;
                if (pts[0].get("makespan")->intOr(-1) != minMs ||
                    pts.back().get("totalCost")->intOr(-1) != minCost) {
                    ++mismatches;
                }
                for (int T = minMs; T <= maxMs; ++T) {
                    int curveCost = -1;
                    if (T >= pts.back().get("makespan")->intOr(-1)) {
                        curveCost = static_cast<int>(pts.back().get("totalCost")->intOr(-1));
                    } else {
                        for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
                            int t0 = static_cast<int>(pts[i].get("makespan")->intOr(-1));
                            int t1 = static_cast<int>(pts[i + 1].get("makespan")->intOr(-1));
                            if (T >= t0 && T <= t1) {
                                int c1 = static_cast<int>(pts[i + 1].get("totalCost")->intOr(-1));
                                int sl = static_cast<int>(pts[i].get("slope")->intOr(-1));
                                curveCost = c1 + (t1 - T) * sl;
                                break;
                            }
                        }
                    }
                    if (curveCost != bfMinCostByDeadline(T))
                        ++mismatches;
                }
            }
        }
        CHECK(mismatches == 0);
    }

    // 4. Large-scale 10^9 duration crashing + INT64_MAX overflow error (exit 1)
    {
        const std::string huge = R"({
            "tasks": [
                {"id": "a", "duration": 1000000000, "minDuration": 900000000, "crashCostPerUnit": 3},
                {"id": "b", "after": ["a"], "duration": 1000000000, "minDuration": 800000000, "crashCostPerUnit": 7}
            ]
        })";
        auto rd = runPlan({ "optimize", "--deadline", "1850000000" }, huge);
        auto jd = parseJson(rd.out);
        // Crash a by 100,000,000 (cost 300,000,000) + b by 50,000,000 (cost 350,000,000) =
        // 650,000,000
        CHECK(rd.code == 0 && jd && jd->get("makespan")->intOr(-1) == 1850000000 &&
              jd->get("totalCost")->intOr(-1) == 650000000);

        auto rb = runPlan({ "optimize", "--budget", "300000007" }, huge);
        auto jb = parseJson(rb.out);
        CHECK(rb.code == 0 && jb && jb->get("makespan")->intOr(-1) == 1899999999 &&
              jb->get("totalCost")->intOr(-1) == 300000007);

        auto rp = runPlan({ "optimize", "--pareto" }, huge);
        auto jp = parseJson(rp.out);
        CHECK(rp.code == 0 && jp && jp->get("points")->arrVal.size() == 3 &&
              jp->get("points")->arrVal[0].get("makespan")->intOr(-1) == 1700000000 &&
              jp->get("points")->arrVal[0].get("totalCost")->intOr(-1) == 1700000000);

        // Overflow guard: crash cost exceeds INT64_MAX -> named error exit 1
        const std::string ovf = R"({
            "tasks": [
                {"id": "a", "duration": 1000000000000, "minDuration": 0, "crashCostPerUnit": 1000000000000}
            ]
        })";
        auto ro = runPlan({ "optimize", "--deadline", "0" }, ovf);
        CHECK(ro.code == 1 && ro.err.find("overflow") != std::string::npos);
    }
}

void planParetoTests()
{
    // 1. CLI guard: --pareto cannot be combined with --emit-plan
    CHECK(runPlan({ "optimize", "--pareto", "--emit-plan" }, R"({"tasks":[]})").code == 2);

    // 2. Biclique SP-poset ({A,B} -> {C,D}) and non-SP N-poset (A->B, C->B, C->D) vs brute-force Pareto
    auto checkDiscretePareto = [](const std::string& json, const std::string& expectedMethod,
                                  const std::vector<std::pair<std::int64_t, std::int64_t>>& expected) {
        auto r = runPlan({ "optimize", "--pareto" }, json);
        auto j = parseJson(r.out);
        if (r.code != 0 || !j || j->get("status")->strOr() != "optimal" ||
            j->get("method")->strOr() != expectedMethod || j->get("frontierKind")->strOr() != "discrete" ||
            !j->get("complete")->boolOr() || j->get("truncated")->boolOr())
            return false;
        const JsonValue* pts = j->get("points");
        if (!pts || pts->arrVal.size() != expected.size())
            return false;
        for (std::size_t i = 0; i < expected.size(); ++i) {
            if (pts->arrVal[i].get("makespan")->intOr(-1) != expected[i].first ||
                pts->arrVal[i].get("totalCost")->intOr(-1) != expected[i].second)
                return false;
        }
        return true;
    };

    const std::string biclique = R"({
        "tasks": [
            {"id": "A", "modes": [{"name":"s","duration":4,"cost":1},{"name":"f","duration":2,"cost":5}]},
            {"id": "B", "modes": [{"name":"s","duration":3,"cost":1},{"name":"f","duration":1,"cost":4}]},
            {"id": "C", "after": ["A","B"], "modes": [{"name":"s","duration":4,"cost":1},{"name":"f","duration":2,"cost":6}]},
            {"id": "D", "after": ["A","B"], "modes": [{"name":"s","duration":3,"cost":1},{"name":"f","duration":2,"cost":3}]}
        ]
    })";
    // Stage 1 (A||B): (4,2), (3,6), (2,9); Stage 2 (C||D): (4,2), (3,7), (2,9)
    // Series Minkowski + Pareto prune: (4,18), (5,15), (6,11), (7,8), (8,4)
    CHECK(checkDiscretePareto(biclique, "sp-dp", { { 4, 18 }, { 5, 15 }, { 6, 11 }, { 7, 8 }, { 8, 4 } }));

    const std::string nPoset = R"({
        "tasks": [
            {"id": "A", "modes": [{"name":"s","duration":4,"cost":0},{"name":"f","duration":2,"cost":5}]},
            {"id": "C", "modes": [{"name":"s","duration":3,"cost":0},{"name":"f","duration":1,"cost":3}]},
            {"id": "B", "after": ["A","C"], "modes": [{"name":"s","duration":4,"cost":0},{"name":"f","duration":2,"cost":4}]},
            {"id": "D", "after": ["C"], "modes": [{"name":"s","duration":5,"cost":0},{"name":"f","duration":2,"cost":2}]}
        ]
    })";
    // Non-SP N-poset: exhaustively (4,14), (5,11), (6,6), (8,0)
    CHECK(checkDiscretePareto(nPoset, "dtctp-bnb", { { 4, 14 }, { 5, 11 }, { 6, 6 }, { 8, 0 } }));

    // 3. --max-points truncation vs --max-nodes search budget
    {
        auto rTrunc = runPlan({ "optimize", "--pareto", "--max-points", "2" }, biclique);
        auto jTrunc = parseJson(rTrunc.out);
        CHECK(rTrunc.code == 0 && jTrunc && jTrunc->get("status")->strOr() == "optimal" &&
              jTrunc->get("complete")->boolOr() && jTrunc->get("truncated")->boolOr() &&
              jTrunc->get("totalPoints")->intOr(-1) == 5 && jTrunc->get("points")->arrVal.size() == 2);

        // Force BnB budget hit on N-poset with --max-nodes 2
        auto rBud = runPlan({ "optimize", "--pareto", "--max-nodes", "2" }, nPoset);
        auto jBud = parseJson(rBud.out);
        CHECK(rBud.code == 0 && jBud && jBud->get("status")->strOr() == "feasible" &&
              !jBud->get("complete")->boolOr() && !jBud->get("points")->arrVal.empty());
    }

    // 4. --pareto with --deadline and --budget filters (both feasible subset & infeasible empty)
    {
        auto rf = runPlan({ "optimize", "--pareto", "--deadline", "6", "--budget", "12" }, nPoset);
        auto jf = parseJson(rf.out);
        CHECK(rf.code == 0 && jf && jf->get("status")->strOr() == "optimal" &&
              jf->get("points")->arrVal.size() == 2 &&
              jf->get("points")->arrVal[0].get("makespan")->intOr(-1) == 5 &&
              jf->get("points")->arrVal[1].get("makespan")->intOr(-1) == 6);

        // No single solution on N-poset has makespan <= 5 AND cost <= 5 -> infeasible (exit 1)
        auto ri = runPlan({ "optimize", "--pareto", "--deadline", "5", "--budget", "5" }, nPoset);
        auto ji = parseJson(ri.out);
        CHECK(ri.code == 1 && ji && ji->get("status")->strOr() == "infeasible" && ji->get("complete")->boolOr() &&
              ji->get("points")->arrVal.empty());

        // Same infeasible filter test on SP-poset (biclique): makespan <= 5 AND cost <= 10 ->
        // infeasible
        auto risp = runPlan({ "optimize", "--pareto", "--deadline", "5", "--budget", "10" }, biclique);
        auto jisp = parseJson(risp.out);
        CHECK(risp.code == 1 && jisp && jisp->get("status")->strOr() == "infeasible" &&
              jisp->get("points")->arrVal.empty());
    }

    // 5. Mixed plan (modes + small-range crashing) vs exhaustive oracle & large-range rejection
    {
        const std::string mixed = R"({
            "tasks": [
                {"id": "A", "modes": [{"name":"s","duration":4,"cost":1},{"name":"f","duration":2,"cost":7}]},
                {"id": "B", "after": ["A"], "duration": 4, "cost": 2, "minDuration": 1, "crashCostPerUnit": 3}
            ]
        })";
        // A in {(2,7),(4,1)}, B in {(1,11),(2,8),(3,5),(4,2)}
        // Series Pareto: (3,18), (4,15), (5,12), (6,9), (7,6), (8,3)
        CHECK(checkDiscretePareto(mixed, "sp-dp",
                                  { { 3, 18 }, { 4, 15 }, { 5, 12 }, { 6, 9 }, { 7, 6 }, { 8, 3 } }));

        const std::string mixedTooWide = R"({
            "tasks": [
                {"id": "A", "modes": [{"name":"s","duration":4,"cost":1},{"name":"f","duration":2,"cost":7}]},
                {"id": "B", "after": ["A"], "duration": 200, "minDuration": 100, "crashCostPerUnit": 3}
            ]
        })";
        CHECK(runPlan({ "optimize", "--deadline", "150" }, mixedTooWide).code == 2);
    }

    // 6. Random 25-trial SP & non-SP Pareto brute-force oracle
    {
        PlanRng rng(0x9A8E7001ULL);
        int mismatches = 0;
        int spHits = 0, bnbHits = 0;
        for (int trial = 0; trial < 25; ++trial) {
            int n = rng.range(4, 6);
            std::vector<std::vector<int>> preds(n);
            for (int u = 0; u < n; ++u)
                for (int v = u + 1; v < n; ++v)
                    if (rng.range(0, 99) < 42)
                        preds[v].push_back(u);

            std::vector<std::vector<std::pair<int, int>>> tModes(n);
            int totalComb = 1;
            for (int v = 0; v < n; ++v) {
                int k = rng.range(1, 3);
                for (int m = 0; m < k; ++m)
                    tModes[v].emplace_back(rng.range(0, 7), rng.range(0, 15));
                totalComb *= k;
            }

            std::vector<std::pair<int, int>> outcomes;
            outcomes.reserve(totalComb);
            std::vector<int> ef(n, 0);
            for (int code = 0; code < totalComb; ++code) {
                int tmp = code;
                int ms = 0, cost = 0;
                for (int v = 0; v < n; ++v) {
                    int m = tmp % static_cast<int>(tModes[v].size());
                    tmp /= static_cast<int>(tModes[v].size());
                    int e = 0;
                    for (int p : preds[v])
                        e = std::max(e, ef[p]);
                    ef[v] = e + tModes[v][m].first;
                    ms = std::max(ms, ef[v]);
                    cost += tModes[v][m].second;
                }
                outcomes.emplace_back(ms, cost);
            }
            std::sort(outcomes.begin(), outcomes.end());
            std::vector<std::pair<int, int>> bfPareto;
            for (auto [ms, c] : outcomes) {
                if (bfPareto.empty() || c < bfPareto.back().second) {
                    if (!bfPareto.empty() && bfPareto.back().first == ms)
                        bfPareto.back().second = c;
                    else
                        bfPareto.emplace_back(ms, c);
                }
            }

            std::string json = "{\"tasks\":[";
            for (int v = 0; v < n; ++v) {
                if (v)
                    json += ",";
                json += "{\"id\":\"t" + std::to_string(v) + "\",\"after\":[";
                for (std::size_t k = 0; k < preds[v].size(); ++k) {
                    if (k)
                        json += ",";
                    json += "\"t" + std::to_string(preds[v][k]) + "\"";
                }
                json += "],\"modes\":[";
                for (std::size_t m = 0; m < tModes[v].size(); ++m) {
                    if (m)
                        json += ",";
                    json += "{\"name\":\"m" + std::to_string(m) + "\",\"duration\":" +
                            std::to_string(tModes[v][m].first) + ",\"cost\":" + std::to_string(tModes[v][m].second) +
                            "}";
                }
                json += "]}";
            }
            json += "]}";

            auto r = runPlan({ "optimize", "--pareto" }, json);
            auto j = parseJson(r.out);
            if (r.code != 0 || !j || j->get("status")->strOr() != "optimal" || !j->get("complete")->boolOr()) {
                ++mismatches;
                continue;
            }
            if (j->get("method")->strOr() == "sp-dp")
                ++spHits;
            else if (j->get("method")->strOr() == "dtctp-bnb")
                ++bnbHits;
            const auto& pts = j->get("points")->arrVal;
            if (pts.size() != bfPareto.size()) {
                ++mismatches;
                continue;
            }
            for (std::size_t i = 0; i < bfPareto.size(); ++i) {
                if (pts[i].get("makespan")->intOr(-1) != bfPareto[i].first ||
                    pts[i].get("totalCost")->intOr(-1) != bfPareto[i].second)
                    ++mismatches;
            }
        }
        CHECK(mismatches == 0 && spHits > 0 && bnbHits > 0);
    }
}

void planWhatifTests()
{
    // 1. False bottleneck vs true lock-serialized bottleneck + limitingChain resource handoff
    const std::string plan = R"({
        "workers": 2,
        "tasks": [
            {"id": "decoy", "duration": 50},
            {"id": "trainA", "duration": 30, "locks": ["gpu"]},
            {"id": "trainB", "duration": 30, "locks": ["gpu"]}
        ]
    })";
    {
        auto r = runPlan({ "whatif" }, plan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && r.err.empty() && j.has_value());
        if (j) {
            const auto* base = j->get("baseline");
            CHECK(base && base->get("makespan")->intOr() == 60);
            CHECK(base && base->get("cpmMakespan")->intOr() == 50);
            CHECK(base && base->get("contentionDelay")->intOr() == 10);
            CHECK(base && base->get("idleWorkerTime")->intOr() == 10); // 2*60 - 110 = 10

            const auto* chain = base ? base->get("limitingChain") : nullptr;
            CHECK(chain && chain->isArray() && chain->arrVal.size() == 2);
            if (chain && chain->arrVal.size() == 2) {
                CHECK(chain->arrVal[1].get("blockedBy")->strOr() == "resource");
                CHECK(chain->arrVal[1].get("resource")->strOr() == "gpu");
            }

            const auto* tl = j->get("taskLeverage");
            CHECK(tl && tl->isArray() && tl->arrVal.size() == 3);
            if (tl && tl->arrVal.size() == 3) {
                // trainA and trainB save 10 when halved (60 -> 50); decoy (longest task at 50!)
                // saves 0 even when zeroed!
                CHECK(tl->arrVal[0].get("halveSaved")->intOr() == 10);
                CHECK(tl->arrVal[1].get("halveSaved")->intOr() == 10);
                CHECK(tl->arrVal[2].get("id")->strOr() == "decoy");
                CHECK(tl->arrVal[2].get("halveSaved")->intOr() == 0);
                CHECK(tl->arrVal[2].get("zeroSaved")->intOr() == 0);
                CHECK(tl->arrVal[2].get("falseBottleneck")->boolOr() == true);
            }

            const auto* ll = j->get("lockLeverage");
            CHECK(ll && ll->isArray() && ll->arrVal.size() == 1);
            if (ll && ll->arrVal.size() == 1) {
                CHECK(ll->arrVal[0].get("name")->strOr() == "gpu");
                // With workers=2, decoy(50) + trainA(30) saturate both workers during [0,30), so
                // trainB(30) still finishes at 60 even without the gpu lock!
                CHECK(ll->arrVal[0].get("makespanSaved")->intOr() == 0);
            }
        }
        // With -j 3 workers, removing the gpu lock lets trainA and trainB run in parallel -> saves
        // 10 (60 -> 50)!
        auto r3 = runPlan({ "whatif", "--jobs=3" }, plan);
        auto j3 = parseJson(r3.out);
        CHECK(r3.code == 0 && j3 && j3->get("lockLeverage")->arrVal.size() == 1 &&
              j3->get("lockLeverage")->arrVal[0].get("makespanSaved")->intOr() == 10);
    }

    // 2. --trace JSONL overlay + explicit scenario (--drop-lock + --scale + --drop-edge + --workers-to) + validation
    {
        const std::string dir = makeTempDir();
        const std::string traceFile = dir + "trace.jsonl";
        writeFixture(traceFile, "{\"id\":\"a\",\"duration\":10}\n{\"id\":\"b\",\"duration\":40}\n{\"id\":\"c\",\"duration\":20}\n");

        const std::string dag = R"({
            "workers": 1,
            "tasks": [
                {"id": "a", "duration": 1},
                {"id": "b", "after": ["a"], "duration": 1, "locks": ["io"]},
                {"id": "c", "after": ["a"], "duration": 1, "locks": ["io"]}
            ]
        })";

        auto r = runPlan({ "whatif", "--trace", traceFile, "--workers-to", "2", "--drop-lock", "io", "--scale", "b:50" }, dag);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j.has_value());
        if (j) {
            // Baseline (-j 1 with trace 10+40+20): makespan = 70
            CHECK(j->get("baseline")->get("makespan")->intOr() == 70);
            // Scenario (workers=2, no io lock, b scaled 50% -> 20): a(10) + max(b(20), c(20)) = 30
            // -> saved 40!
            const auto* sc = j->get("scenario");
            CHECK(sc && sc->isObject());
            if (sc && sc->isObject()) {
                CHECK(sc->get("makespan")->intOr() == 30);
                CHECK(sc->get("makespanSaved")->intOr() == 40);
            }
        }

        // Unknown IDs / missing edges / bad locks fail loudly with exit 2
        CHECK(runPlan({ "whatif", "--scale", "missing:50" }, dag).code == 2);
        CHECK(runPlan({ "whatif", "--drop-lock", "nonexistent" }, dag).code == 2);
        CHECK(runPlan({ "whatif", "--drop-edge", "b->c" }, dag).code == 2);
        CHECK(runPlan({ "whatif", "--help" }).code == 0);
        CHECK(runPlan({ "whatif", "--text" }, plan).code == 0);

        removeAll(dir);
    }
}

// --- plan run: every task is this test binary's "plan-step" child, which records its start and end
// ---

std::string planQuote(std::string_view text)
{
    JsonWriter w;
    w.string(text);
    return w.text();
}

// One plan-step task. fields: more JSON members, each followed by a comma. writes: files the step
// writes, relative to the plan's directory.
std::string planStepJson(const std::string& dir, const std::string& id, int sleepMs, int exitCode,
                         const std::string& fields = {}, const std::vector<std::string>& writes = {})
{
    std::string run = "[" + planQuote(testExecutablePath()) + ",\"--child\",\"plan-step\"," + planQuote(dir) + "," +
                      planQuote(id) + ",\"" + std::to_string(sleepMs) + "\",\"" + std::to_string(exitCode) + "\"";
    for (const std::string& w : writes)
        run += "," + planQuote(w);
    return "{\"id\":" + planQuote(id) + "," + fields + "\"run\":" + run + "]}";
}

std::string planOf(const std::vector<std::string>& tasks)
{
    std::string text = "{\"tasks\":[";
    for (std::size_t i = 0; i < tasks.size(); ++i)
        text += (i ? "," : "") + tasks[i];
    return text + "]}";
}

PlanRunCapture runPlanArgs(const std::vector<std::string>& args)
{
    std::vector<std::string_view> views(args.begin(), args.end());
    return runPlan(std::span<const std::string_view>(views));
}

// The {start, end} steady-clock ns a plan-step wrote, or nothing when it did not run.
std::optional<std::pair<long long, long long>> planStepTimes(const std::string& dir, const std::string& name)
{
    auto text = readFile(dir + name + ".times");
    long long start = 0;
    long long end = 0;
    std::istringstream fields(text.value_or(""));
    if (!(fields >> start >> end))
        return std::nullopt;
    return std::make_pair(start, end);
}

void planClearTimes(const std::string& dir, std::initializer_list<const char*> names)
{
    std::error_code ec;
    for (const char* name : names)
        std::filesystem::remove(pathFromUtf8(dir + name + ".times"), ec);
}

// The most intervals open at once; one ending exactly when another starts does not overlap it.
int planMaxOverlap(const std::vector<std::pair<long long, long long>>& intervals)
{
    std::vector<std::pair<long long, int>> events;
    for (auto [s, e] : intervals) {
        events.emplace_back(s, 1);
        events.emplace_back(e, -1);
    }
    std::sort(events.begin(), events.end());
    int open = 0;
    int most = 0;
    for (auto [t, delta] : events) {
        open += delta;
        most = std::max(most, open);
    }
    return most;
}

// A task's field from a `plan run --json` summary, "" when absent.
std::string planRunField(const std::optional<JsonValue>& summary, std::string_view id, const char* field)
{
    const JsonValue* tasks = summary ? summary->get("tasks") : nullptr;
    for (std::size_t i = 0; tasks && i < tasks->arrVal.size(); ++i) {
        const JsonValue& t = tasks->arrVal[i];
        if (t.get("id")->strOr() == id && t.get(field))
            return t.get(field)->isString() ? std::string(t.get(field)->strOr()) : std::to_string(t.get(field)->intOr(-1));
    }
    return {};
}

// Kills pid at once, as Task Manager or kill -9 would: no signal handler or cleanup runs.
void planKillHard(unsigned long pid)
{
#ifdef _WIN32
    if (HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, pid)) {
        TerminateProcess(process, 1);
        CloseHandle(process);
    }
#else
    kill(static_cast<pid_t>(pid), SIGKILL);
#endif
}

bool planProcessGone(unsigned long pid)
{
#ifdef _WIN32
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process)
        return true;
    bool gone = WaitForSingleObject(process, 5000) == WAIT_OBJECT_0;
    CloseHandle(process);
    return gone;
#else
    for (int i = 0; i < 500; ++i) {
        if (kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
#endif
}

void planRunTests()
{
    // 1. Dispatch order at -j 1: least CPM latest start, then id (a, c, b, d; id order or the
    //    waves order would be a, b, c, d), and run without --apply reports that order and the waves
    //    without running anything.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "a", 0, 0, "\"duration\":1,"),
                                        planStepJson(dir, "b", 0, 0, "\"duration\":1,\"after\":[\"a\"],"),
                                        planStepJson(dir, "c", 0, 0, "\"duration\":5,\"after\":[\"a\"],"),
                                        planStepJson(dir, "d", 0, 0, "\"duration\":1,") }));
        auto dry = runPlanArgs({ "run", "--json", planPath });
        auto dj = parseJson(dry.out);
        CHECK(dry.code == 0 && dj.has_value());
        if (dj) {
            std::string order;
            for (const JsonValue& v : dj->get("order")->arrVal)
                order += std::string(v.strOr()) + " ";
            CHECK(order == "a c b d ");
            CHECK(dj->get("waves")->arrVal.size() == 2 && dj->get("waves")->arrVal[0].arrVal.size() == 2 &&
                  dj->get("waves")->arrVal[0].arrVal[1].strOr() == "d");
            CHECK(dj->get("tasks")->arrVal[0].get("decision")->strOr() == "run");
        }
        CHECK(!planStepTimes(dir, "a") && !std::filesystem::exists(pathFromUtf8(planPath + ".run")));

        auto r = runPlanArgs({ "run", "--apply", "-j", "1", planPath });
        CHECK(r.code == 0);
        std::vector<std::pair<long long, std::string>> starts;
        for (const char* id : { "a", "b", "c", "d" }) {
            auto t = planStepTimes(dir, id);
            CHECK(t.has_value());
            if (t)
                starts.emplace_back(t->first, id);
        }
        std::sort(starts.begin(), starts.end());
        std::string actual;
        for (const auto& s : starts)
            actual += s.second + " ";
        CHECK(actual == "a c b d ");
        CHECK(r.err.find("[4/4] ok") != std::string::npos);
        removeAll(dir);
    }

    // 2. -j 2 caps four 300 ms independent tasks at two at once (and uses both slots).
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "p1", 300, 0), planStepJson(dir, "p2", 300, 0),
                                        planStepJson(dir, "p3", 300, 0), planStepJson(dir, "p4", 300, 0) }));
        auto r = runPlanArgs({ "run", "--apply", "--jobs", "2", planPath });
        CHECK(r.code == 0);
        std::vector<std::pair<long long, long long>> intervals;
        for (const char* id : { "p1", "p2", "p3", "p4" })
            if (auto t = planStepTimes(dir, id))
                intervals.push_back(*t);
        CHECK(intervals.size() == 4 && planMaxOverlap(intervals) == 2);
        removeAll(dir);
    }

    // 3. Tasks sharing lock L never overlap, while an unlocked task runs alongside them.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "l1", 150, 0, "\"locks\":[\"L\"],"),
                                        planStepJson(dir, "l2", 150, 0, "\"locks\":[\"L\"],"),
                                        planStepJson(dir, "l3", 150, 0, "\"locks\":[\"L\"],"),
                                        planStepJson(dir, "free", 450, 0) }));
        auto r = runPlanArgs({ "run", "--apply", "-j", "4", planPath });
        CHECK(r.code == 0);
        std::vector<std::pair<long long, long long>> locked;
        for (const char* id : { "l1", "l2", "l3" })
            if (auto t = planStepTimes(dir, id))
                locked.push_back(*t);
        CHECK(locked.size() == 3 && planMaxOverlap(locked) == 1);
        auto free = planStepTimes(dir, "free");
        CHECK(free && planMaxOverlap({ *free, locked.empty() ? *free : locked[0] }) == 2);
        removeAll(dir);
    }

    // 4. A failure blocks its dependants; without --keep-going nothing new starts, with it the
    //    independent task still runs. Exit 3 either way.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "a", 0, 3, "\"duration\":10,"),
                                        planStepJson(dir, "b", 0, 0, "\"after\":[\"a\"],"),
                                        planStepJson(dir, "c", 0, 0, "\"duration\":1,") }));
        auto r = runPlanArgs({ "run", "--apply", "-j", "1", "--json", planPath });
        auto j = parseJson(r.out);
        CHECK(r.code == 3);
        CHECK(planRunField(j, "a", "status") == "failed" && planRunField(j, "a", "exitCode") == "3");
        CHECK(planRunField(j, "b", "status") == "blocked" && planRunField(j, "c", "status") == "not-run");
        CHECK(!planStepTimes(dir, "b") && !planStepTimes(dir, "c"));
        CHECK(r.err.find("failed a (exit code 3") != std::string::npos && r.err.find("; log: ") != std::string::npos);
        // The failed step's output follows its status line on stderr.
        CHECK(r.err.find("; log: ") < r.err.find("step a\n") && r.err.find("step a\n") != std::string::npos);

        auto k = runPlanArgs({ "run", "--apply", "-j", "1", "--keep-going", "--json", planPath });
        auto kj = parseJson(k.out);
        CHECK(k.code == 3);
        CHECK(planRunField(kj, "b", "status") == "blocked" && planRunField(kj, "c", "status") == "ok");
        CHECK(!planStepTimes(dir, "b") && planStepTimes(dir, "c"));
        // The failed step's stdout went to its log.
        const JsonValue* tasks = kj ? kj->get("tasks") : nullptr;
        CHECK(tasks && readFile(std::string(tasks->arrVal[0].get("log")->strOr())).value_or("") == "step a\n");
        removeAll(dir);
    }

    // 5. timeoutMs kills the task's whole process tree: the child and the grandchild it started.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        const std::string pidFile = dir + "grandchild.pid";
        writeFixture(planPath, "{\"tasks\":[{\"id\":\"t\",\"timeoutMs\":1500,\"run\":[" + planQuote(testExecutablePath()) +
                                   ",\"--child\",\"plan-tree\"," + planQuote(pidFile) + "]}]}");
        auto started = std::chrono::steady_clock::now();
        auto r = runPlanArgs({ "run", "--apply", "--json", planPath });
        auto elapsed = std::chrono::steady_clock::now() - started;
        auto j = parseJson(r.out);
        CHECK(r.code == 3 && planRunField(j, "t", "status") == "timeout");
        CHECK(elapsed < std::chrono::seconds(20));
        auto pidText = readFile(pidFile);
        CHECK(pidText.has_value());
        if (pidText)
            CHECK(planProcessGone(std::stoul(*pidText)));
        removeAll(dir);
    }

    // 5b. Killing forge itself (no cleanup runs) takes its running task and the task's grandchild with
    //     it, within a bounded time. No timeoutMs: the kill-with-parent guard is independent of it.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        const std::string pidFile = dir + "grandchild.pid";
        const std::string forgePidFile = dir + "forge.pid";
        writeFixture(planPath, "{\"tasks\":[{\"id\":\"t\",\"run\":[" + planQuote(testExecutablePath()) +
                                   ",\"--child\",\"plan-tree\"," + planQuote(pidFile) + "]}]}");
        std::thread forge([&] {
            (void)runProcess(testExecutablePath(),
                             std::vector<std::string>{ "--child", "plan-run", forgePidFile, "run", "--apply", planPath }, "");
        });
        auto waitFile = [](const std::string& path) {
            for (int i = 0; i < 1000 && readFile(path).value_or("").empty(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return readFile(path);
        };
        auto forgePid = waitFile(forgePidFile);
        auto grandchildPid = waitFile(pidFile);
        auto taskPid = waitFile(pidFile + ".self");
        CHECK(forgePid && grandchildPid && taskPid);
        if (forgePid && grandchildPid && taskPid) {
            planKillHard(std::stoul(*forgePid));
            CHECK(planProcessGone(std::stoul(*taskPid)));
            CHECK(planProcessGone(std::stoul(*grandchildPid)));
            planKillHard(std::stoul(*taskPid));
            planKillHard(std::stoul(*grandchildPid));
        } else if (forgePid) {
            planKillHard(std::stoul(*forgePid));
        }
        forge.join();
        removeAll(dir);
    }

    // 5c. A task that exits on its own leaves its descendants alone: the kill-with-parent guard only
    //     acts when forge dies first.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        const std::string pidFile = dir + "grandchild.pid";
        writeFixture(planPath, "{\"tasks\":[{\"id\":\"t\",\"run\":[" + planQuote(testExecutablePath()) +
                                   ",\"--child\",\"plan-tree\"," + planQuote(pidFile) + ",\"leave\"]}]}");
        auto r = runPlanArgs({ "run", "--apply", "--json", planPath });
        CHECK(r.code == 0 && planRunField(parseJson(r.out), "t", "status") == "ok");
        auto pidText = readFile(pidFile);
        CHECK(pidText.has_value());
        if (pidText) {
            const unsigned long pid = std::stoul(*pidText);
            CHECK(!planProcessGone(pid));
            planKillHard(pid);
        }
        removeAll(dir);
    }

    // 6. Content-hash skipping: skipped while argv, inputs and outputs are unchanged; rerun when an
    //    input's bytes change, an output disappears, or a file joins an input glob.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "gen", 0, 0, "\"inputs\":[\"in/*.txt\"],\"outputs\":[\"out/gen.txt\"],",
                                                     { "out/gen.txt" }) }));
        std::filesystem::create_directories(pathFromUtf8(dir + "in"));
        writeFixture(dir + "in/a.txt", "one");
        auto runGen = [&] {
            planClearTimes(dir, { "gen" });
            auto r = runPlanArgs({ "run", "--apply", "--json", planPath });
            return planRunField(parseJson(r.out), "gen", "status") + (planStepTimes(dir, "gen") ? "+ran" : "");
        };
        CHECK(runGen() == "ok+ran");
        CHECK(runGen() == "skipped");
        auto dry = runPlanArgs({ "run", planPath });
        CHECK(dry.code == 0 && dry.out.find("gen  skip") != std::string::npos);
        writeFixture(dir + "in/a.txt", "two");
        CHECK(runGen() == "ok+ran");
        std::filesystem::remove(pathFromUtf8(dir + "out/gen.txt"));
        CHECK(runGen() == "ok+ran");
        writeFixture(dir + "in/b.txt", "new");
        CHECK(runGen() == "ok+ran");
        CHECK(runGen() == "skipped");

        // An input pattern that matches nothing fails the task instead of hashing nothing.
        writeFixture(planPath, planOf({ planStepJson(dir, "gen", 0, 0, "\"inputs\":[\"in/*.c\"],\"outputs\":[],") }));
        auto missing = runPlanArgs({ "run", "--apply", "--json", planPath });
        CHECK(missing.code == 3 && missing.out.find("matches no file") != std::string::npos);
        removeAll(dir);
    }

    // 7. A run's --trace feeds straight into whatif --trace: chain x -> y, so the whatif baseline
    //    makespan is the sum of the two observed durations.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        const std::string tracePath = dir + "trace.jsonl";
        writeFixture(planPath, planOf({ planStepJson(dir, "x", 50, 0), planStepJson(dir, "y", 100, 0, "\"after\":[\"x\"],") }));
        auto r = runPlanArgs({ "run", "--apply", "--trace", tracePath, planPath });
        CHECK(r.code == 0);
        std::int64_t sum = 0;
        const std::string traceText = readFile(tracePath).value_or("");
        for (std::string_view line : splitLines(traceText)) {
            if (auto row = parseJson(line); row && row->get("duration"))
                sum += row->get("duration")->intOr();
        }
        CHECK(sum >= 150);
        auto w = runPlanArgs({ "whatif", "--trace", tracePath, planPath });
        auto wj = parseJson(w.out);
        CHECK(w.code == 0 && wj && wj->get("baseline")->get("makespan")->intOr() == sum);
        removeAll(dir);
    }

    // 8. The run fields: other subcommands ignore them and --reduce keeps them; malformed ones and
    //    a stdin plan without --state-dir are rejected.
    {
        const std::string plan = R"({"tasks":[{"id":"a","run":["x","-y"],"inputs":["i"],"outputs":["o"],"timeoutMs":5},
                                              {"id":"b","after":["a"]}]})";
        CHECK(runPlan({ "waves" }, plan).code == 0);
        auto reduced = parseJson(runPlan({ "check", "--reduce" }, plan).out);
        CHECK(reduced && reduced->get("tasks")->arrVal[0].get("run")->arrVal.size() == 2 &&
              reduced->get("tasks")->arrVal[0].get("timeoutMs")->intOr() == 5);
        CHECK(runPlan({ "waves" }, R"({"tasks":[{"id":"a","run":["x"],"inputs":["i"]}]})").code == 2);
        CHECK(runPlan({ "waves" }, R"({"tasks":[{"id":"a","run":[]}]})").code == 2);
        CHECK(runPlan({ "waves" }, R"({"tasks":[{"id":"a","run":["x"],"timeoutMs":0}]})").code == 2);
        CHECK(runPlan({ "waves" }, R"({"tasks":[{"id":"a","timeoutMs":10}]})").code == 2);
        CHECK(runPlan({ "run" }, plan).code == 2);
        CHECK(runPlan({ "run", "--help" }).code == 0);
    }
}

// --- plan run: depfiles, the shared output cache, stored durations ---

// The prerequisites of Make-format dependency files; each expected list is read off its text by
// hand with the escapes clang and GNU make use.
void planDependencyFileParsing()
{
    auto deps = [](std::string_view text) {
        auto parsed = parseDependencyFile(text);
        if (!parsed)
            return "error: " + parsed.error();
        std::string joined;
        for (const std::string& d : *parsed)
            joined += d + "|";
        return joined;
    };
    // clang-cl's form: CRLF, a continuation, escaped spaces, drive letters in the target and a
    // prerequisite, $$ for $, \# for #, and a repeat named once.
    CHECK(deps("C:\\out\\a.obj: a.cpp b\\ c.h \\\r\n  C:\\Program\\ Files\\x.h $$d.h e\\#f.h a.cpp\r\n") ==
          "a.cpp|b c.h|C:\\Program Files\\x.h|$d.h|e#f.h|");
    // 2N+1 backslashes before a space are N backslashes and a space: clang's escape for "\ ".
    CHECK(deps("t: a\\\\\\ b\n") == "a\\ b|");
    // A separator apart from its target; gcc -MP's phony rules add no prerequisites.
    CHECK(deps("t : a \\\n b\na:\nb:\n") == "a|b|");
    CHECK(deps("t:\n").empty());
    CHECK(deps("a.cpp b.h\n").starts_with("error: "));
    CHECK(deps("").starts_with("error: "));
}

// One plan-make task: input in.txt, output out/<id>.o, the dependencies plan-make reads and names
// in its depfile, and that depfile ("" for none). fields: more JSON members, each followed by a
// comma. filler: bytes plan-make adds to the output.
std::string planMakeTask(const std::string& id, const std::vector<std::string>& deps, const std::string& depfile = "c.d",
                         const std::string& fields = {}, int filler = 0)
{
    std::string run = "[" + planQuote(testExecutablePath()) + ",\"--child\",\"plan-make\",\"out/" + id + ".o\",\"" +
                      std::to_string(filler) + "\"," + planQuote(depfile.empty() ? "-" : depfile);
    for (const std::string& d : deps)
        run += "," + planQuote(d);
    std::string task = "{\"id\":" + planQuote(id) + "," + fields + "\"run\":" + run +
                       "],\"inputs\":[\"in.txt\"],\"outputs\":[\"out/" + id + ".o\"]";
    if (!depfile.empty())
        task += ",\"depfile\":" + planQuote(depfile);
    return task + "}";
}

// The lines plan-make has appended to dir's runs.log: how many times it ran there.
std::size_t planMakeRuns(const std::string& dir)
{
    return splitLines(readFile(dir + "runs.log").value_or("")).size();
}

// The entry directories of a --cache store, <cache>/<key>/<variant>/ holding entry.json, each with
// the total bytes of its other files.
std::vector<std::uintmax_t> planCacheEntries(const std::string& cache)
{
    namespace fs = std::filesystem;
    std::vector<std::uintmax_t> entries;
    std::error_code ec;
    for (const fs::directory_entry& key : fs::directory_iterator(pathFromUtf8(cache), ec)) {
        if (!key.is_directory() || key.path().filename() == "tmp")
            continue;
        for (const fs::directory_entry& variant : fs::directory_iterator(key.path(), ec)) {
            if (!fs::exists(variant.path() / "entry.json", ec))
                continue;
            std::uintmax_t bytes = 0;
            for (const fs::directory_entry& file : fs::directory_iterator(variant.path(), ec))
                if (file.path().filename() != "entry.json")
                    bytes += file.file_size(ec);
            entries.push_back(bytes);
        }
    }
    return entries;
}

// depfile: a run records the files its depfile names, relative to the plan's directory, so a moved
// plan still skips; a changed or a missing recorded file runs the task again; the depfile is
// deleted; a depfile that is not written, or names a missing file, fails the task; a file edited
// while the task ran leaves it unrecorded and out of the cache.
void planRunDepfileTests()
{
    const std::string root = makeTempDir();
    std::string dir = root + "a/";
    std::filesystem::create_directories(pathFromUtf8(dir + "sub dir"));
    writeFixture(dir + "in.txt", "in");
    writeFixture(dir + "h1.h", "one");
    writeFixture(dir + "sub dir/h 2.h", "two");
    auto plan = [&](const std::string& task) { writeFixture(dir + "plan.json", planOf({ task })); };
    // Task c's status after a run, "+ran" when plan-make ran.
    auto runC = [&](const std::vector<std::string>& extra = {}) {
        std::size_t before = planMakeRuns(dir);
        std::vector<std::string> args{ "run", "--apply", "--json" };
        args.insert(args.end(), extra.begin(), extra.end());
        args.push_back(dir + "plan.json");
        auto r = runPlanArgs(args);
        return planRunField(parseJson(r.out), "c", "status") + (planMakeRuns(dir) > before ? "+ran" : "");
    };
    plan(planMakeTask("c", { "in.txt", "h1.h", "sub dir/h 2.h" }));
    CHECK(runC() == "ok+ran");
    CHECK(readFile(dir + "out/c.o").value_or("") == "inonetwo");
    CHECK(!std::filesystem::exists(pathFromUtf8(dir + "c.d")));
    CHECK(runC() == "skipped");
    std::error_code ec;
    std::filesystem::rename(pathFromUtf8(root + "a"), pathFromUtf8(root + "b"), ec);
    CHECK(!ec);
    dir = root + "b/";
    CHECK(runC() == "skipped");
    writeFixture(dir + "sub dir/h 2.h", "TWO");
    CHECK(runC() == "ok+ran");
    CHECK(runC() == "skipped");
    std::filesystem::remove(pathFromUtf8(dir + "h1.h"));
    CHECK(runC() == "failed+ran");
    writeFixture(dir + "h1.h", "one");
    plan(planMakeTask("c", { "in.txt" }, "", "\"depfile\":\"c.d\","));
    CHECK(runC() == "failed+ran");

    const std::string cache = makeTempDir();
    plan(planMakeTask("c", { "in.txt", "+h1.h" }));
    CHECK(runC({ "--cache", cache }) == "ok+ran");
    CHECK(runC({ "--cache", cache }) == "ok+ran");
    CHECK(planCacheEntries(cache).empty());
    removeAll(cache);
    removeAll(root);
}

// --cache: a second directory holding the same files restores the first one's output without
// running the task (fail.flag would fail it), records it, and skips the next run without the store,
// also after the first directory's header changed; "cache": false stays out; a changed prerequisite
// misses; a stored output that lost its bytes is not restored and its entry is dropped.
void planRunCacheTests()
{
    const std::string cache = makeTempDir();
    auto makeDir = [](std::string_view header, bool fail) {
        std::string dir = makeTempDir();
        writeFixture(dir + "in.txt", "in");
        writeFixture(dir + "h.h", header);
        writeFixture(dir + "plan.json",
                     planOf({ planMakeTask("c", { "in.txt", "h.h" }), planMakeTask("nc", { "in.txt" }, "", "\"cache\":false,") }));
        if (fail)
            writeFixture(dir + "fail.flag", "");
        return dir;
    };
    auto run = [&](const std::string& dir, bool apply = true) {
        std::vector<std::string> args{ "run", "--json", "--cache", cache, dir + "plan.json" };
        if (apply)
            args.insert(args.begin() + 1, "--apply");
        return parseJson(runPlanArgs(args).out);
    };
    const std::string a = makeDir("head", false);
    auto first = run(a);
    CHECK(planRunField(first, "c", "status") == "ok" && planRunField(first, "nc", "status") == "ok");
    CHECK(planCacheEntries(cache).size() == 1);
    writeFixture(a + "h.h", "changed");

    const std::string b = makeDir("head", true);
    auto preview = run(b, false);
    const JsonValue* decisions = preview ? preview->get("tasks") : nullptr;
    CHECK(decisions && decisions->arrVal.size() == 2 && decisions->arrVal[0].get("decision")->strOr() == "restore");
    auto second = run(b);
    CHECK(planRunField(second, "c", "status") == "restored" && planRunField(second, "nc", "status") == "failed");
    CHECK(readFile(b + "out/c.o").value_or("") == "inhead" && planMakeRuns(b) == 0);
    std::filesystem::remove(pathFromUtf8(b + "fail.flag"));
    auto third = parseJson(runPlanArgs({ "run", "--apply", "--json", b + "plan.json" }).out);
    CHECK(planRunField(third, "c", "status") == "skipped");

    const std::string c = makeDir("other", true);
    CHECK(planRunField(run(c), "c", "status") == "failed");

    std::error_code ec;
    for (const auto& key : std::filesystem::recursive_directory_iterator(pathFromUtf8(cache), ec))
        if (key.is_regular_file() && key.path().filename() != "entry.json")
            std::ofstream(key.path(), std::ios::binary | std::ios::app) << "!";
    const std::string d = makeDir("head", true);
    CHECK(planRunField(run(d), "c", "status") == "failed");
    CHECK(planCacheEntries(cache).empty());
    for (const std::string& dir : { cache, a, b, c, d })
        removeAll(dir);
}

// --cache-max-bytes: after a store, the entries least recently stored or restored are deleted while
// the store is over the cap. x and y are stored, x is restored elsewhere, then z is stored with
// room for two entries: y goes, x and z stay.
void planRunCacheEvictionTests()
{
    const std::string cache = makeTempDir();
    auto makeDir = [](bool fail) {
        std::string dir = makeTempDir();
        writeFixture(dir + "in.txt", "in");
        std::vector<std::string> tasks;
        for (const char* id : { "x", "y", "z" })
            tasks.push_back(planMakeTask(id, { "in.txt" }, "", "", 10000));
        writeFixture(dir + "plan.json", planOf(tasks));
        if (fail)
            writeFixture(dir + "fail.flag", "");
        return dir;
    };
    auto run = [&](const std::string& dir, const std::string& id, const std::string& maxBytes) {
        auto r = runPlanArgs({ "run", "--apply", "--json", "--cache", cache, "--cache-max-bytes", maxBytes, "--reach", id,
                               dir + "plan.json" });
        // Entry times must differ: file times on Windows advance in clock ticks of up to 15.6 ms.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return planRunField(parseJson(r.out), id, "status");
    };
    const std::string p = makeDir(false), q = makeDir(false), r = makeDir(true);
    CHECK(run(p, "x", "1000000") == "ok");
    CHECK(run(p, "y", "1000000") == "ok");
    CHECK(run(q, "x", "1000000") == "restored");
    // Each entry holds 10002 output bytes and its entry.json: three exceed 25000 bytes, two fit.
    CHECK(run(p, "z", "25000") == "ok");
    CHECK(planCacheEntries(cache).size() == 2);
    CHECK(run(r, "x", "1000000") == "restored");
    CHECK(run(r, "y", "1000000") == "failed");
    CHECK(run(r, "z", "1000000") == "restored");
    for (const std::string& dir : { cache, p, q, r })
        removeAll(dir);
}

// A store interrupted by killing forge leaves no partial entry: whenever the kill lands, every
// entry directory left in the store is complete. The 32 MiB output keeps the store busy long enough
// for the kill to land inside it.
void planRunCacheInterruptedStoreTests()
{
    const std::string cache = makeTempDir();
    const std::string dir = makeTempDir();
    const std::string pidFile = dir + "forge.pid";
    constexpr int filler = 32 << 20;
    writeFixture(dir + "in.txt", "in");
    writeFixture(dir + "plan.json", planOf({ planMakeTask("big", { "in.txt" }, "", "", filler) }));
    std::atomic<bool> exited = false;
    std::thread forge([&] {
        (void)runProcess(testExecutablePath(),
                         std::vector<std::string>{ "--child", "plan-run", pidFile, "run", "--apply", "--cache", cache, dir + "plan.json" },
                         "");
        exited = true;
    });
    // The store has begun once a directory appears below <cache>/tmp, or anywhere else in the cache
    // for a store that writes in place.
    auto began = [&] {
        for (const std::string& name : filesInDir(cache))
            if (name != "tmp" || !filesInDir(cache + "tmp/").empty())
                return true;
        return false;
    };
    for (int i = 0; i < 600000 && !exited && !began(); ++i)
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    if (auto pid = readFile(pidFile); pid && !exited)
        planKillHard(std::stoul(*pid));
    forge.join();
    for (std::uintmax_t bytes : planCacheEntries(cache))
        CHECK(bytes == 2 + filler);
    std::size_t visible = 0;
    for (const std::string& name : filesInDir(cache))
        visible += name != "tmp";
    CHECK(visible == planCacheEntries(cache).size());
    removeAll(cache);
    removeAll(dir);
}

// With no declared durations, ready tasks start longest stored duration first (the state written by
// hand, as a previous run leaves it); a task with none counts as the longest; ties go by id.
void planRunStoredDurationTests()
{
    const std::string dir = makeTempDir();
    writeFixture(dir + "in.txt", "in");
    writeFixture(dir + "plan.json", planOf({ planMakeTask("a", { "in.txt" }, ""), planMakeTask("b", { "in.txt" }, ""),
                                             planMakeTask("c", { "in.txt" }, ""), planMakeTask("d", { "in.txt" }, "") }));
    std::filesystem::create_directories(pathFromUtf8(dir + "plan.json.run"));
    writeFixture(dir + "plan.json.run/state.json", R"({"version":1,"tasks":{"a":{"key":"k","durationMs":5},)"
                                                   R"("b":{"key":"k","durationMs":30},"c":{"key":"k","durationMs":20}}})");
    auto dry = parseJson(runPlanArgs({ "run", "--json", dir + "plan.json" }).out);
    std::string order;
    for (std::size_t i = 0; dry && i < dry->get("order")->arrVal.size(); ++i)
        order += std::string(dry->get("order")->arrVal[i].strOr()) + " ";
    CHECK(order == "b d c a ");
    removeAll(dir);
}
} // namespace

int runPlanTests()
{
    int before = checks, failedBefore = failures;
    graphAlgorithmTests();
#ifdef _WIN32
    replaceFailureLeavesTheFilesEachCodeAllows();
    replaceWaitsOutHoldsWithinOneBudgetPerProcess();
#endif
    planStrictSchemaAndArithmetic();
    planCheckWavesAndCriticalOracles();
    planCutOracleAndEdgeCases();
    planScheduleOracleAndScale();
    planOptimizeOracleAndWorkflow();
    planSchedulePinTests();
    planDiffTests();
    planMcfCrashTests();
    planParetoTests();
    planWhatifTests();
    planRunTests();
    planDependencyFileParsing();
    planRunDepfileTests();
    planRunCacheTests();
    planRunCacheEvictionTests();
    planRunCacheInterruptedStoreTests();
    planRunStoredDurationTests();
    std::fprintf(stderr, "plan: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
