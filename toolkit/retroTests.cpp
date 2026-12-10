// Tests of retro.cpp, run by tests.cpp.
#include "tests.h"

// `forge nudge` advises on a pending shell call that uses a tool forge replaces, and on an edit
// that defines a new function while the repository holds likely helpers; it says nothing otherwise
// and lists the repository only when an edit defines a function.
void nudgeAdvisesShellIncumbentsAndNewFunctionsOnly()
{
    int listed = 0;
    std::vector<IndexedFunction> repo;
    for (auto [file, first, name, comment] : std::initializer_list<std::tuple<const char*, int, const char*, const char*>>{
             { "toolkit/forge.cpp", 120, "parseUnsignedInt64", "Parses a decimal unsigned count." },
             { "toolkit/json.cpp", 40, "writeIndent", "Writes indentation." },
             { "toolkit/new.cpp", 7, "parseCount", "Parses a count." } }) {
        IndexedFunction fn;
        fn.file = file;
        fn.first = first;
        fn.last = first + 5;
        fn.lang = "cpp";
        fn.name = name;
        fn.signature = std::string("int ") + name + "(std::string_view text)";
        fn.comment = comment;
        repo.push_back(std::move(fn));
    }
    auto advice = [&](std::string_view hook) {
        auto parsed = parseJson(hook);
        CHECK(parsed.has_value());
        return parsed ? nudgeAdvice(*parsed, repoIndexRoot, [&] {
            ++listed;
            return repo;
        })
                      : std::string();
    };

    std::string lines = advice(R"({"tool_name":"Bash","tool_input":{"command":"sed -n '1,5p' a.txt | head -3 | sed s/a/b/"}})");
    CHECK(lines.find("`sed`, `head` -> `forge lines`") != std::string::npos);
    CHECK(lines.find("forge lines", lines.find("forge lines") + 1) == std::string::npos);
    std::string search = advice(R"({"tool_name":"Bash","tool_input":{"command":"grep -rn foo src | sort | wc -l"}})");
    CHECK(search.find("`grep` -> `forge grep`") != std::string::npos);
    CHECK(search.find("`wc` -> `forge lines`") != std::string::npos);
    CHECK(search.find("forge sort") == std::string::npos);
    std::string power = advice(R"({"tool_name":"PowerShell","tool_input":{"command":"Get-Content a.txt | Select-String foo | ConvertFrom-Json"}})");
    CHECK(power.find("`Get-Content` -> `forge lines`") != std::string::npos);
    CHECK(power.find("`Select-String` -> `forge grep`") != std::string::npos);
    CHECK(power.find("`ConvertFrom-Json` -> `forge json`") != std::string::npos);
#ifdef _WIN32
    CHECK(advice(R"({"tool_name":"Bash","tool_input":{"command":"tasklist"}})").find("`tasklist` -> `forge ps`") != std::string::npos);
#else
    CHECK(advice(R"({"tool_name":"Bash","tool_input":{"command":"tasklist"}})").empty());
#endif
    for (std::string_view quiet : { R"({"tool_name":"Bash","tool_input":{"command":"git status && forge lines a.txt --head 3"}})",
                                    R"({"tool_name":"Bash","tool_input":{"command":"echo \"sed | head | grep\""}})",
                                    R"({"tool_name":"Read","tool_input":{"file_path":"a.cpp"}})", R"({"tool_name":"Bash"})", R"([])" })
        CHECK(advice(quiet).empty());
    CHECK(listed == 0);

    std::string added = advice(
        R"({"tool_name":"Edit","tool_input":{"file_path":"toolkit/new.cpp","old_string":"int keep(int a)\n{\n    return a;\n}\n",)"
        R"("new_string":"int keep(int a)\n{\n    return a + 1;\n}\n\n// Parses a count.\nint parseCount(std::string_view text)\n{\n    return 0;\n}\n"}})");
    CHECK(listed == 1);
    CHECK(added.find("new function `parseCount`") != std::string::npos);
    CHECK(added.find("toolkit/forge.cpp:120 parseUnsignedInt64") != std::string::npos);
    CHECK(added.find("writeIndent") == std::string::npos);
    CHECK(added.find("toolkit/new.cpp:7") == std::string::npos);
    CHECK(added.find("`keep`") == std::string::npos);
    CHECK(added.find("forge similar --find") != std::string::npos);

    std::string written = advice(
        R"({"tool_name":"Write","tool_input":{"file_path":"toolkit/absent/other.cpp","content":"int parseCount(std::string_view text)\n{\n    return 0;\n}\n"}})");
    CHECK(listed == 2);
    CHECK(written.find("toolkit/forge.cpp:120 parseUnsignedInt64") != std::string::npos);

    // The same new function in a file inside the repository (absolute path) is advised; in a file
    // outside it (a sibling of the root) nothing is advised and the repository is not listed.
    std::filesystem::path root = pathFromUtf8(repoIndexRoot());
    auto writeAt = [&](const std::filesystem::path& file) {
        JsonWriter hook;
        hook.beginObject()
            .key("tool_name")
            .string("Write")
            .key("tool_input")
            .beginObject()
            .key("file_path")
            .string(pathToUtf8(file))
            .key("content")
            .string("int parseCount(std::string_view text)\n{\n    return 0;\n}\n")
            .endObject()
            .endObject();
        return advice(hook.text());
    };
    CHECK(!writeAt(root / "toolkit" / "absent" / "inside.cpp").empty());
    CHECK(listed == 3);
    CHECK(writeAt(root.parent_path() / "forgeNudgeOutside" / "scratch.cpp").empty());
    CHECK(listed == 3);

    for (std::string_view quiet :
         { R"({"tool_name":"Edit","tool_input":{"file_path":"a.cpp","old_string":"int keep(int a)\n{\n    return a;\n}\n","new_string":"int keep(int a)\n{\n    return a + 1;\n}\n"}})",
           R"({"tool_name":"Edit","tool_input":{"file_path":"notes.md","old_string":"a","new_string":"int parseCount(std::string_view text)\n{\n    return 0;\n}\n"}})",
           R"({"tool_name":"Edit","tool_input":{"file_path":"a.cpp","old_string":"x","new_string":"int zebraQuux(int a)\n{\n    return a;\n}\n"}})",
           R"({"tool_name":"Edit","tool_input":{"file_path":"toolkit/new.h","old_string":"x","new_string":"// Parses a count.\nint parseCount(std::string_view text);\n"}})" })
        CHECK(advice(quiet).empty());
    CHECK(listed == 4);
}

void retroAggregatesMultiHostCostsSkillsAndSubagents()
{
    auto qJson = [](std::string_view s) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '\\') out += "\\\\";
            else if (c == '"') out += "\\\"";
            else out.push_back(c);
        }
        out += "\"";
        return out;
    };
    auto git = [](const std::string& repo, std::vector<std::string> args) {
        std::vector<std::string> full = { "-C", repo };
        full.insert(full.end(), args.begin(), args.end());
        return runProcess("git", full, "");
    };
    auto writeBin = [](const std::string& p, std::string_view content) {
        std::ofstream f(p, std::ios::binary);
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
    };

    std::string tmp = makeTempDir();
    std::string repoDir = tmp + "MyProj";
    std::filesystem::create_directories(repoDir);
    CHECK(git(repoDir, { "init", "-q" }).has_value());
    CHECK(git(repoDir, { "config", "user.email", "t@t" }).has_value());
    CHECK(git(repoDir, { "config", "user.name", "Tester" }).has_value());
    writeBin(repoDir + "/core.cpp", "int main() { return 0; }\n");
    CHECK(git(repoDir, { "add", "-A" }).has_value());
    CHECK(git(repoDir, { "commit", "-q", "-m", "feat: init core" }).has_value());

    // 1. Claude Code fixture with streamed requestId deduplication + subagent sidechain
    std::string encoded;
    for (unsigned char c : repoDir)
        encoded.push_back(((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? static_cast<char>(c) : '-');
    std::string claudeRoot = tmp + "claude";
    std::string claudeProj = claudeRoot + "/" + encoded;
    std::filesystem::create_directories(claudeProj + "/sess-cc1/subagents");
    {
        std::string ccMain;
        ccMain += "{\"type\":\"user\",\"sessionId\":\"sess-cc1\",\"cwd\":" + qJson(repoDir) +
                  ",\"gitBranch\":\"main\",\"timestamp\":\"2026-10-15T10:00:00.000Z\",\"message\":{\"role\":\"user\",\"content\":\"go\"}}\n";
        ccMain += "{\"type\":\"assistant\",\"sessionId\":\"sess-cc1\",\"requestId\":\"r1\",\"apiBlockIndex\":0,\"timestamp\":\"2026-10-15T10:00:05.000Z\","
                  "\"message\":{\"role\":\"assistant\",\"model\":\"claude-opus-5\",\"usage\":{\"input_tokens\":50,\"output_tokens\":200,\"cache_read_input_tokens\":1000,\"cache_creation_input_tokens\":300},"
                  "\"content\":[{\"type\":\"thinking\",\"thinking\":\"plan\"}]}}\n";
        ccMain += "{\"type\":\"assistant\",\"sessionId\":\"sess-cc1\",\"requestId\":\"r1\",\"apiBlockIndex\":1,\"timestamp\":\"2026-10-15T10:00:10.000Z\","
                  "\"message\":{\"role\":\"assistant\",\"model\":\"claude-opus-5\",\"usage\":{\"input_tokens\":50,\"output_tokens\":200,\"cache_read_input_tokens\":1000,\"cache_creation_input_tokens\":300},"
                  "\"content\":[{\"type\":\"tool_use\",\"id\":\"tu1\",\"name\":\"Skill\",\"input\":{\"skill\":\"forge:retro\"}}]}}\n";
        ccMain += "{\"type\":\"user\",\"sessionId\":\"sess-cc1\",\"uuid\":\"result1\",\"timestamp\":\"2026-10-15T10:00:12.000Z\","
                  "\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"tu1\",\"content\":\"Launching skill: forge:retro\"}]}}\n";
        const std::string prefix = "Base directory for this skill: /test/retro";
        ccMain += "{\"type\":\"user\",\"sessionId\":\"sess-cc1\",\"parentUuid\":\"result1\",\"sourceToolUseID\":\"tu1\",\"isMeta\":true,"
                  "\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":" +
                  qJson(prefix + std::string(400 - prefix.size(), 'S')) + "}]}}\n";
        ccMain += "{\"type\":\"user\",\"sessionId\":\"sess-cc1\",\"parentUuid\":\"other-result\",\"isMeta\":true,"
                  "\"message\":{\"role\":\"user\",\"content\":" +
                  qJson(prefix + std::string(800, 'X')) + "}}\n";
        writeBin(claudeProj + "/sess-cc1.jsonl", ccMain);
    }
    writeBin(claudeProj + "/sess-cc1/subagents/agent-sub1.meta.json",
             "{\"agentType\":\"Explore\",\"spawnDepth\":1,\"model\":\"sonnet\"}\n");
    writeBin(claudeProj + "/sess-cc1/subagents/agent-sub1.jsonl",
             "{\"type\":\"assistant\",\"sessionId\":\"sess-cc1\",\"requestId\":\"sr1\",\"timestamp\":\"2026-10-15T10:00:15.000Z\","
             "\"message\":{\"role\":\"assistant\",\"model\":\"claude-sonnet-5\",\"usage\":{\"input_tokens\":20,\"output_tokens\":80,\"cache_read_input_tokens\":500,\"cache_creation_input_tokens\":0},"
             "\"content\":[{\"type\":\"tool_use\",\"id\":\"st1\",\"name\":\"Grep\",\"input\":{}}]}}\n");

    // Claude Code session with an idle gap, a slash-command prompt, and cumulative cost-state lines
    // (duplicated, as measured on this machine). Wall clock 2 h 0 min 50 s, active 30 s + 20 s.
    {
        auto line = [&](std::string_view type, std::string_view ts, std::string_view message) {
            return "{\"type\":\"" + std::string(type) + "\",\"sessionId\":\"costcc01\",\"cwd\":" + qJson(repoDir) +
                   ",\"timestamp\":\"" + std::string(ts) + "\"," + std::string(message) + "}\n";
        };
        auto reply = [&](std::string_view ts, std::string_view requestId) {
            return line("assistant", ts,
                        "\"requestId\":\"" + std::string(requestId) + "\",\"message\":{\"role\":\"assistant\",\"model\":\"claude-opus-5\","
                                                                      "\"usage\":{\"input_tokens\":1,\"output_tokens\":1},\"content\":[{\"type\":\"text\",\"text\":\"ok\"}]}");
        };
        auto cost = [](std::string_view usd, std::string_view unknown) {
            return "{\"type\":\"cost-state\",\"sessionId\":\"costcc01\",\"totalCostUSD\":" + std::string(usd) +
                   ",\"modelUsage\":{\"claude-opus-5\":{\"costUSD\":" + std::string(usd) + "}},\"hasUnknownModelCost\":" +
                   std::string(unknown) + "}\n";
        };
        std::string cc;
        cc += line("user", "2026-10-15T09:00:00.000Z", "\"message\":{\"role\":\"user\",\"content\":\"first\"}");
        cc += reply("2026-10-15T09:00:30.000Z", "c1");
        // Written after the reply but stamped earlier (lines are not guaranteed time-ordered); the
        // span must keep its latest end, so active stays 40 s rather than 30 s.
        cc += line("user", "2026-10-15T09:00:20.000Z",
                   "\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"t0\",\"content\":\"x\"}]}");
        cc += cost("2.0508", "false") + cost("2.0508", "false");
        cc += line("user", "2026-10-15T11:00:30.000Z",
                   "\"message\":{\"role\":\"user\",\"content\":\"<command-name>/retro</command-name>\"}");
        cc += reply("2026-10-15T11:00:40.000Z", "c2");
        // A later streamed line of the same request with no content: only the merged turn carries
        // its timestamp, so the span ends at 11:00:50 (active 30 s + 20 s).
        cc += line("assistant", "2026-10-15T11:00:50.000Z",
                   "\"requestId\":\"c2\",\"message\":{\"role\":\"assistant\",\"model\":\"claude-opus-5\","
                   "\"usage\":{\"input_tokens\":1,\"output_tokens\":1},\"content\":[]}");
        cc += cost("15.7737", "false") + cost("15.7737", "true");
        writeBin(claudeProj + "/costcc01.jsonl", cc);
    }

    // 2. Copilot CLI / Agent Host fixture
    std::string copRoot = tmp + "copilot";
    std::filesystem::create_directories(copRoot + "/session-state/cop-12345678");
    {
        std::string copEv;
        copEv += "{\"type\":\"session.start\",\"timestamp\":\"2026-10-15T11:00:00.000Z\",\"data\":{\"sessionId\":\"cop-12345678\",\"githubMcpToolConfig\":{},\"context\":{\"cwd\":" + qJson(repoDir) + "}}}\n";
        copEv += "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-10-15T11:00:01.000Z\",\"data\":{\"name\":\"deploy-extension\",\"contentLength\":1200}}\n";
        copEv += "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T11:00:02.000Z\",\"data\":{\"apiCallId\":\"a6398\",\"model\":\"gpt-6.1-sol\",\"reasoningOpaque\":\"ok\"}}\n";
        copEv += "{\"type\":\"session.shutdown\",\"timestamp\":\"2026-10-15T11:01:00.000Z\",\"data\":{\"totalPremiumRequests\":2,\"totalNanoAiu\":500000000,\"tokenDetails\":{\"input\":{\"tokenCount\":100},\"cache_read\":{\"tokenCount\":4000},\"cache_write\":{\"tokenCount\":200},\"output\":{\"tokenCount\":300}}}}\n";
        writeBin(copRoot + "/session-state/cop-12345678/events.jsonl", copEv);
    }
    auto copSession = [&](std::string_view id, std::string_view events) {
        std::filesystem::create_directories(copRoot + "/session-state/" + std::string(id));
        std::string text = "{\"type\":\"session.start\",\"timestamp\":\"2026-10-15T12:00:00.000Z\",\"data\":{\"sessionId\":\"" +
                           std::string(id) + "\",\"context\":{\"cwd\":" + qJson(repoDir) + "}}}\n";
        writeBin(copRoot + "/session-state/" + std::string(id) + "/events.jsonl", text + std::string(events));
    };
    // Closed five days late (measured shape of Copilot session a034f209): 64 s of work ending at
    // the turn_end plus 10 s after a second prompt, wall clock 7200 min. Main and one subagent
    // carry per-agent nano-AIU, the subagent's over two models so it must be summed; the shutdown,
    // checkpoint and hook are not work.
    copSession("cop-aaaa0001",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"name\":\"deploy-extension\",\"contentLength\":100}}\n"
               "{\"type\":\"session.usage_record\",\"timestamp\":\"2026-10-15T12:00:10.000Z\",\"data\":{\"usage\":{\"model\":\"m1\",\"inputTokens\":1000,"
               "\"outputTokens\":50,\"cacheReadTokens\":200,\"cacheWriteTokens\":100,\"cost\":1}}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:20.000Z\",\"data\":{\"apiCallId\":\"a6417\",\"model\":\"m1\"}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T12:00:30.000Z\",\"data\":{}}\n"
               "{\"type\":\"subagent.started\",\"timestamp\":\"2026-10-15T12:00:40.000Z\",\"agentId\":\"subag01\",\"data\":{\"agentType\":\"Planner\"}}\n"
               "{\"type\":\"subagent.completed\",\"timestamp\":\"2026-10-15T12:01:00.000Z\",\"agentId\":\"subag01\",\"data\":{\"totalToolCalls\":4}}\n"
               "{\"type\":\"session.usage_checkpoint\",\"timestamp\":\"2026-10-15T12:01:01.000Z\",\"data\":{\"totalNanoAiu\":2000000000,\"totalPremiumRequests\":1}}\n"
               "{\"type\":\"assistant.turn_end\",\"timestamp\":\"2026-10-15T12:01:05.000Z\",\"data\":{}}\n"
               "{\"type\":\"hook.end\",\"timestamp\":\"2026-10-17T12:00:00.000Z\",\"data\":{}}\n"
               // A second prompt two days later must open a new span, not extend the first.
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-17T12:00:00.000Z\",\"data\":{\"content\":\"more\"}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-17T12:00:10.000Z\",\"data\":{}}\n"
               "{\"type\":\"session.shutdown\",\"timestamp\":\"2026-10-20T12:00:00.000Z\",\"data\":{\"totalPremiumRequests\":1,\"totalNanoAiu\":5000000000,"
               "\"agentMetrics\":{\"main\":{\"modelMetrics\":{\"m1\":{\"totalNanoAiu\":3000000000.0,"
               "\"tokenDetails\":{\"input\":{\"tokenCount\":100},\"cache_read\":{\"tokenCount\":800},\"cache_write\":{\"tokenCount\":0},\"output\":{\"tokenCount\":300}}}}},"
               "\"subag01\":{\"modelMetrics\":{\"m0\":{\"totalNanoAiu\":500000000.0},\"m2\":{\"requests\":{\"count\":3},\"totalNanoAiu\":1500000000.0,"
               "\"tokenDetails\":{\"input\":{\"tokenCount\":400},\"cache_read\":{\"tokenCount\":100},\"cache_write\":{\"tokenCount\":0},\"output\":{\"tokenCount\":60}}}}}}}}\n");
    // Never closed: no shutdown, no usage_record; only a cumulative checkpoint. Tokens are unknown,
    // not zero.
    copSession("cop-open0001",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"name\":\"create-extension\",\"contentLength\":400}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:05.000Z\",\"data\":{\"apiCallId\":\"a6437\",\"model\":\"m1\"}}\n"
               "{\"type\":\"session.usage_checkpoint\",\"timestamp\":\"2026-10-15T12:00:06.000Z\",\"data\":{\"totalNanoAiu\":2000000000,\"totalPremiumRequests\":1}}\n");
    copSession("cop-open0002",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"apiCallId\":\"a6441\",\"model\":\"m1\"}}\n");
    // Per-request usage_record without a shutdown is recorded usage, not a gap.
    copSession("cop-recs0001",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"name\":\"deploy-extension\",\"contentLength\":50}}\n"
               "{\"type\":\"session.usage_record\",\"timestamp\":\"2026-10-15T12:00:03.000Z\",\"data\":{\"usage\":{\"model\":\"m1\",\"inputTokens\":500,\"outputTokens\":20}}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:04.000Z\",\"data\":{\"apiCallId\":\"a6447\",\"model\":\"m1\"}}\n");

    // 3. VS Code Chat fixture
    std::string vscRoot = tmp + "vscode";
    std::filesystem::create_directories(vscRoot + "/ws1/chatSessions");
    {
        std::string uri = (repoDir.starts_with("/") ? "file://" : "file:///") + repoDir;
        uri = slashes(std::move(uri));
        writeBin(vscRoot + "/ws1/workspace.json", "{\"folder\":" + qJson(uri) + "}\n");
        std::string vscChat;
        vscChat += "{\"kind\":0,\"v\":{\"sessionId\":\"vsc-87654321\",\"creationDate\":1792065600000,\"requests\":[]}}\n";
        vscChat += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"responseTimestamp\":1792065660000,\"modelId\":\"gpt-6.1-sol\"}]}\n";
        vscChat += "{\"kind\":1,\"k\":[\"requests\",0,\"promptTokens\"],\"v\":5000}\n";
        vscChat += "{\"kind\":1,\"k\":[\"requests\",0,\"completionTokens\"],\"v\":250}\n";
        vscChat += "{\"kind\":1,\"k\":[\"requests\",0,\"copilotCredits\"],\"v\":1.5}\n";
        vscChat += "{\"kind\":1,\"k\":[\"requests\",0,\"result\"],\"v\":{\"metadata\":{\"resolvedModel\":\"gpt-6.1-sol\",\"toolCallRounds\":[{\"thinking\":[\"ok\"],\"toolCalls\":[{\"id\":\"tc1\",\"name\":\"runSubagent\",\"arguments\":\"{\\\"agentName\\\":\\\"Explore\\\"}\"}]}]}}}\n";
        // Two more requests that have no result: 90 s of agent time after a 9 min idle gap, and one
        // with no timestamp that only reports elapsedMs (30 s). Active = 60 + 90 + 30 s; wall =
        // 11.5 min.
        vscChat += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r1\",\"timestamp\":1792066200000,\"responseTimestamp\":1792066290000}]}\n";
        vscChat += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r2\",\"elapsedMs\":30000}]}\n";
        writeBin(vscRoot + "/ws1/chatSessions/vsc-87654321.jsonl", vscChat);
    }

    Result r = runForge({ "retro", "--project", repoDir, "--since", "2026-01-01", "--until", "2026-12-31",
                          "--claude-projects-dir", claudeRoot, "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot,
                          "--stdout" });
    CHECK(r.code == 0);
    auto shows = [](const Result& result, std::string_view text) { return result.out.find(text) != std::string::npos; };
    CHECK(shows(r, "**Commits:** 1  **Sessions:** 8"));

    // Sessions: tokens are main + subagent, input and output; active time excludes idle gaps and
    // bookkeeping events; an unrecorded session says so instead of showing zero.
    CHECK(shows(r, "| session | turns | tokens | active | wall clock |"));
    CHECK(shows(r, "| costcc01 | 2 | 4 | 50 s | 120 min |"));
    CHECK(shows(r, "| sess-cc1 | 1 | 2150 | 12 s | 12 s |"));
    CHECK(shows(r, "| cop-1234 | 1 | 4600 | n/a | 1 min |"));
    CHECK(shows(r, "| cop-aaaa | 1 | 1760 | 1 min | 7200 min |"));
    CHECK(shows(r, "| cop-open | 1 | not recorded | 4 s | 6 s |"));
    CHECK(shows(r, "| cop-open | 1 | not recorded | 1 s | 2 s |"));
    CHECK(shows(r, "| cop-recs | 1 | 520 | 3 s | 4 s |"));
    CHECK(shows(r, "| vsc-8765 | 1 | 5250 | 3 min | 11 min |"));

    // Cost table: USD is the last cumulative cost-state (not the first, not a sum), flagged when
    // the model was unknown; a Claude Code session with none says not recorded; other hosts have no
    // USD. nano-AIU is shown beside tokens, not only when they are absent.
    CHECK(shows(r, "| credits / req | USD |\n|---|---|---|---|---|---|---|---|---|"));
    CHECK(shows(r, "| costcc01 | claude-code | 2 (0) | 2 | 0 | 0 (0) | 0 | \xe2\x80\x94 | $15.77 (incl. unknown-model cost) |"));
    CHECK(shows(r, "| sess-cc1 | claude-code | 1350 (1000) | 200 | 1 | 520 (500) | 80 | \xe2\x80\x94 | not recorded |"));
    CHECK(shows(r, "| cop-1234 | vscode-agent | 4300 (4000) | 300 | 0 | 0 (0) | 0 | 2 prem req, 0.5B nAIU | \xe2\x80\x94 |"));
    CHECK(shows(r, "| cop-aaaa | copilot-cli | 900 (800) | 300 | 1 | 500 (100) | 60 | 1 prem req, 5.0B nAIU | \xe2\x80\x94 |"));
    CHECK(shows(r, "| cop-open | copilot-cli | not recorded | not recorded | 0 | 0 (0) | 0 | 1 prem req, 2.0B nAIU | \xe2\x80\x94 |"));
    CHECK(shows(r, "| vsc-8765 | vscode-chat | 5000 (0) | 250 | 1 | 0 (0) | 0 | 1.50 credits | \xe2\x80\x94 |"));

    // Each unrecorded value is listed once per session with its reason.
    const std::string copilotGap =
        "Copilot wrote no session.shutdown or session.usage_record events for this session "
        "(typically one that was never closed); only nano-AIU checkpoints exist";
    CHECK(shows(r, "Not recorded:\n\n- "));
    CHECK(shows(r, "- cop-open: " + copilotGap + "\n- cop-open: " + copilotGap + "\n"));
    CHECK(shows(r, "- sess-cc1: Claude Code wrote no cost-state line to this transcript; its cost total is unknown\n"));
    CHECK(!shows(r, "- costcc01:"));
    CHECK(!shows(r, "- cop-1234:"));
    CHECK(!shows(r, "- cop-recs:"));

    // Skills: one of three deploy-extension calls (the shutdown-only session) has no span tokens.
    CHECK(shows(r, "## Skills & workflow cost"));
    CHECK(shows(r, "| deploy-extension | 3 | 1200 chars (~300 tok) | 3 | 0 | 1 | 1500 / 70 (1 of 3 calls not recorded) | 1 prem req, 2.0B nAIU |"));
    CHECK(shows(r, "| create-extension | 1 | 400 chars (~100 tok) | 1 | 0 | 0 | not recorded | 1 prem req, 2.0B nAIU |"));
    CHECK(shows(r, "| forge:retro | 1 | 400 chars (~100 tok) |"));

    // Subagents: per-agent nano-AIU from the shutdown's agentMetrics, em dash when none.
    CHECK(shows(r, "## Subagents across the window"));
    CHECK(shows(r, "| subagent type | runs | turns | tool calls | input (cached) | output | nAIU |"));
    CHECK(shows(r, "| Planner | 1 | 3 | 4 | 500 (100) | 60 | 2.0B nAIU |"));
    CHECK(shows(r, "| Explore | 2 | 2 | 1 | 520 (500) | 80 | \xe2\x80\x94 |"));

    // Signals: a session left open for hours is not long (costcc01 wall clock is over the 2 h
    // threshold, its active time is 40 s); with the threshold under 40 s the active-time title
    // appears.
    CHECK(!shows(r, "min active"));
    CHECK(shows(r, "(tokens not recorded for 2 sessions, 2 turns)"));
    Result rl = runForge({ "retro", "--project", repoDir, "--since", "2026-01-01", "--until", "2026-12-31",
                           "--claude-projects-dir", claudeRoot, "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot,
                           "--threshold", "long_session_ms=30000", "--stdout" });
    CHECK(rl.code == 0);
    CHECK(shows(rl, "session costcc01: 2 turns, 0 min active"));
    CHECK(shows(rl, "session cop-aaaa: 1 turns, 1 min active"));
    CHECK(!shows(rl, "session cop-open"));
    CHECK(!shows(rl, "session sess-cc1"));

    // Also test --watch-once + --json
    std::string liveOut = tmp + "live.json";
    Result rw = runForge({ "retro", "--project", repoDir, "--since", "2026-01-01", "--until", "2026-12-31",
                           "--claude-projects-dir", claudeRoot, "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot,
                           "--watch-once", "--live-path", liveOut, "--json" });
    CHECK(rw.code == 0);
    CHECK(shows(rw, "\"sessionCount\":8"));
    CHECK(shows(rw, "\"activeMs\":50000"));
    CHECK(shows(rw, "\"activeMs\":74000"));
    CHECK(shows(rw, "\"costUsd\":15.7737"));
    CHECK(shows(rw, "\"costUsd\":null"));
    CHECK(shows(rw, "\"usageGap\":null"));
    CHECK(shows(rw, "\"usageGap\":" + std::string("\"") + copilotGap + "\""));
    CHECK(shows(rw, "\"usageGap\":\"Copilot wrote no per-request session.usage_record events, so tokens cannot be attributed to this skill's span\""));
    CHECK(shows(rw, "\"agentType\":\"Planner\""));
    CHECK(shows(rw, "\"outputTokens\":60,\"nanoAiu\":2000000000}"));
    auto liveBytes = readFile(liveOut);
    CHECK(liveBytes.has_value());
    if (liveBytes)
        CHECK(*liveBytes == rw.out);

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// forge retro counts each model call and token once. Fixture shapes are the measured ones (names,
// paths and text replaced): a Copilot CLI / Agent Host session that wrote several assistant.message
// events per model call (same apiCallId), one harness message with none, a session.shutdown, then a
// session.resume whose usage records and checkpoints follow it in the same events.jsonl; and a VS
// Code chat log whose kind 2 entries carry i (truncate the array to i, then append), as VS Code
// writes when a finished request replaces its in-progress copy.
void retroCountsEachModelCallAndTokenOnce()
{
    auto quote = [](std::string_view s) {
        JsonWriter w;
        w.string(s);
        return w.text();
    };
    std::string tmp = makeTempDir();
    std::string repoDir = tmp + "OnceProj";
    std::filesystem::create_directories(repoDir);
    auto git = [&](std::vector<std::string> args) {
        args.insert(args.begin(), { "-C", repoDir });
        return runProcess("git", args, "");
    };
    CHECK(git({ "init", "-q" }).has_value());
    CHECK(git({ "config", "user.email", "t@t" }).has_value());
    CHECK(git({ "config", "user.name", "Tester" }).has_value());
    writeFixture(repoDir + "/a.cpp", "int a;\n");
    CHECK(git({ "add", "-A" }).has_value());
    CHECK(git({ "commit", "-q", "-m", "init" }).has_value());

    std::string copDir = tmp + "copilot/session-state/cop-resume01";
    std::filesystem::create_directories(copDir);
    auto ev = [](std::string_view type, std::string_view ts, std::string_view data, std::string_view agentId = "") {
        return "{\"type\":\"" + std::string(type) + "\",\"data\":" + std::string(data) +
               (agentId.empty() ? std::string() : ",\"agentId\":\"" + std::string(agentId) + "\"") +
               ",\"timestamp\":\"2026-10-15T" + std::string(ts) + "Z\"}\n";
    };
    auto message = [&](std::string_view ts, std::string_view api, std::string_view agentId = "") {
        return ev("assistant.message", ts, "{\"messageId\":\"m\",\"apiCallId\":\"" + std::string(api) + "\",\"model\":\"m1\",\"content\":\"\",\"toolRequests\":[]}", agentId);
    };
    auto record = [&](std::string_view ts, std::string_view api, std::string_view tokens, std::string_view agentId = "") {
        return ev("session.usage_record", ts, "{\"usage\":{\"model\":\"m1\",\"apiCallId\":\"" + std::string(api) + "\"," + std::string(tokens) + "}}", agentId);
    };
    std::string cop;
    cop += ev("session.start", "12:00:00.000", "{\"sessionId\":\"cop-resume01\",\"context\":{\"cwd\":" + quote(repoDir) + "}}");
    cop += ev("user.message", "12:00:01.000", "{\"content\":\"go\"}");
    cop += message("12:00:02.000", "api-1") + message("12:00:02.010", "api-1");
    cop += record("12:00:02.020", "api-1", "\"inputTokens\":1000,\"outputTokens\":100,\"cacheReadTokens\":600,\"cost\":1");
    cop += ev("assistant.message", "12:00:03.000", "{\"messageId\":\"h\",\"content\":\"\",\"toolRequests\":[]}");
    cop += ev("session.usage_checkpoint", "12:00:04.000", "{\"totalNanoAiu\":1000000000,\"totalPremiumRequests\":1}");
    cop += ev("session.shutdown", "12:00:05.000",
              "{\"totalPremiumRequests\":1,\"totalNanoAiu\":1000000000,\"agentMetrics\":{\"main\":{\"modelMetrics\":{\"m1\":"
              "{\"requests\":{\"count\":1},\"usage\":{\"inputTokens\":1000,\"outputTokens\":100,\"cacheReadTokens\":600}}}}}}");
    cop += ev("session.resume", "12:10:00.000", "{\"eventCount\":8}");
    cop += ev("user.message", "12:10:01.000", "{\"content\":\"more\"}");
    cop += message("12:10:02.000", "api-2") + message("12:10:02.010", "api-2");
    cop += record("12:10:02.020", "api-2", "\"inputTokens\":2000,\"outputTokens\":200,\"cacheReadTokens\":1500,\"cost\":1");
    cop += ev("subagent.started", "12:10:03.000", "{\"toolCallId\":\"t9\",\"agentName\":\"general-purpose\"}", "sub-1");
    cop += message("12:10:04.000", "api-3", "sub-1");
    cop += record("12:10:04.010", "api-3", "\"inputTokens\":300,\"outputTokens\":30,\"cacheReadTokens\":100,\"cost\":0", "sub-1");
    cop += ev("subagent.completed", "12:10:05.000", "{\"toolCallId\":\"t9\",\"totalTokens\":330,\"totalToolCalls\":0}", "sub-1");
    cop += ev("session.usage_checkpoint", "12:10:06.000", "{\"totalNanoAiu\":4000000000,\"totalPremiumRequests\":2}");
    writeFixture(copDir + "/events.jsonl", cop);

    std::string vscDir = tmp + "vscode/ws1";
    std::filesystem::create_directories(vscDir + "/chatSessions");
    writeFixture(vscDir + "/workspace.json", "{\"folder\":" + quote(slashes((repoDir.starts_with("/") ? "file://" : "file:///") + repoDir)) + "}\n");
    auto part = [](std::string_view id, std::string_view tool, std::string_view extra = "") {
        return "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"" + std::string(id) + "\",\"toolId\":\"" + std::string(tool) + "\"" + std::string(extra) + "}";
    };
    auto rounds = [](std::string_view id, std::string_view name) {
        return "{\"metadata\":{\"toolCallRounds\":[{\"toolCalls\":[{\"id\":\"" + std::string(id) + "\",\"name\":\"" + std::string(name) + "\",\"arguments\":\"{}\"}]}]}}";
    };
    std::string vsc;
    vsc += "{\"kind\":0,\"v\":{\"sessionId\":\"vsc-splice01\",\"creationDate\":1792065600000,\"requests\":[]}}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"response\":[" + part("call_a", "copilot_readFile") + "]}]}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"responseTimestamp\":1792065610000,"
           "\"promptTokens\":1000,\"completionTokens\":100,\"copilotCredits\":1,\"result\":" +
           rounds("call_a__vscode-1", "read_file") + ",\"response\":[" + part("call_a", "copilot_readFile", ",\"isComplete\":true") + "]}],\"i\":0}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r1\",\"timestamp\":1792065620000,\"response\":[]}]}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\",1,\"response\"],\"v\":[" + part("call_b", "run_in_terminal") + "]}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\",1,\"response\"],\"v\":[" + part("call_b", "run_in_terminal", ",\"isComplete\":true") + "," +
           part("call_c", "copilot_findFiles", ",\"subAgentInvocationId\":\"s1\"") + "],\"i\":0}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",1,\"promptTokens\"],\"v\":2000}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",1,\"completionTokens\"],\"v\":200}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",1,\"copilotCredits\"],\"v\":9}\n";
    vsc += "{\"kind\":3,\"k\":[\"requests\",1,\"copilotCredits\"]}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",1,\"result\"],\"v\":" + rounds("call_b__vscode-2", "run_in_terminal") + "}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r2\",\"timestamp\":1792065700000,\"responseTimestamp\":1792065710000,\"response\":[]}]}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",2,\"promptTokens\"],\"v\":3000}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",2,\"completionTokens\"],\"v\":300}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",2,\"copilotCredits\"],\"v\":2}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",2,\"result\"],\"v\":{\"metadata\":{}}}\n";
    writeFixture(vscDir + "/chatSessions/vsc-splice01.jsonl", vsc);

    Result r = runForge({ "retro", "--project", repoDir, "--since", "2026-01-01", "--until", "2026-12-31", "--json",
                          "--claude-projects-dir", tmp + "claude", "--copilot-dir", tmp + "copilot",
                          "--vscode-storage-dir", tmp + "vscode" });
    CHECK(r.code == 0);
    auto report = parseJson(r.out);
    CHECK(report.has_value());
    auto session = [&](std::string_view id) -> const JsonValue* {
        if (const JsonValue* list = report ? report->get("sessions") : nullptr)
            for (const auto& s : list->arrVal)
                if (s.get("sessionId") && s.get("sessionId")->strOr() == id)
                    return &s;
        return nullptr;
    };
    auto field = [](const JsonValue* s, std::string_view key) { return s && s->get(key) ? s->get(key)->doubleOr(-1) : -1.0; };

    // Copilot: three model calls (api-1, api-2, api-3), not six messages; tokens are the shutdown's
    // totals plus the records after it, the subagent's from its own record (not again from
    // subagent.completed); premium requests and nano-AIU from the checkpoint after the shutdown.
    const JsonValue* c = session("cop-resume01");
    CHECK(c != nullptr);
    CHECK(field(c, "turns") == 3);
    CHECK(field(c, "inputTokens") == 3000);
    CHECK(field(c, "cacheReadTokens") == 2100);
    CHECK(field(c, "outputTokens") == 300); // main agent only, as inputTokens; the subagent's 30 apart
    CHECK(field(c, "subagentInputTokens") == 300);
    CHECK(field(c, "subagentOutputTokens") == 30);
    CHECK(field(c, "premiumRequests") == 2);
    CHECK(field(c, "nanoAiu") == 4000000000.0);

    // VS Code: three requests, each counted once with its own tokens; the deleted credits are gone.
    const JsonValue* v = session("vsc-splice01");
    CHECK(v != nullptr);
    CHECK(field(v, "turns") == 3);
    CHECK(field(v, "inputTokens") == 6000);
    CHECK(field(v, "outputTokens") == 600);
    CHECK(field(v, "copilotCredits") == 3);

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// forge retro --tools: one JSONL record per tool call from each host's transcript shape (measured
// on this machine's Claude Code, Copilot CLI and VS Code Chat files), with command heads for shell
// tools.
void retroToolsEmitsOneRecordPerCallWithCommandHeads()
{
    auto quote = [](std::string_view s) {
        JsonWriter w;
        w.string(s);
        return w.text();
    };
    std::string tmp = makeTempDir();
    std::string repoDir = tmp + "ToolProj";
    std::filesystem::create_directories(repoDir);

    // Claude Code: Bash and PowerShell tool_use blocks, their tool_result blocks (is_error, "Exit
    // code N"), a non-shell tool, an out-of-window call, invalid UTF-8, and a subagent transcript.
    std::string encoded;
    for (unsigned char c : repoDir)
        encoded.push_back(((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? static_cast<char>(c) : '-');
    std::string claudeRoot = tmp + "claude";
    std::string claudeSession = claudeRoot + "/" + encoded + "/tools-cc1";
    std::filesystem::create_directories(claudeSession + "/subagents");
    auto ccLine = [&](std::string_view role, std::string_view ts, std::string_view content) {
        return "{\"type\":\"" + std::string(role) + "\",\"sessionId\":\"tools-cc1\",\"cwd\":" + quote(repoDir) +
               ",\"timestamp\":\"" + std::string(ts) + "\",\"message\":{\"role\":\"" + std::string(role) +
               "\",\"content\":" + std::string(content) + "}}\n";
    };
    auto use = [&](std::string_view id, std::string_view name, std::string_view input) {
        return "[{\"type\":\"tool_use\",\"id\":\"" + std::string(id) + "\",\"name\":\"" + std::string(name) +
               "\",\"input\":" + std::string(input) + "}]";
    };
    auto shell = [&](std::string_view command) { return "{\"command\":" + quote(command) + ",\"description\":\"d\"}"; };
    auto result = [&](std::string_view id, bool isError, std::string_view text) {
        return "[{\"tool_use_id\":\"" + std::string(id) + "\",\"type\":\"tool_result\",\"content\":" + quote(text) +
               ",\"is_error\":" + (isError ? "true" : "false") + "}]";
    };
    std::string cc;
    cc += ccLine("user", "2026-10-15T09:59:00.000Z", "\"go\"");
    cc += ccLine("assistant", "2026-10-15T09:59:30.000Z", use("t0", "Bash", shell("early")));
    cc += ccLine("assistant", "2026-10-15T10:00:01.000Z", use("t1", "Bash", shell("cd a && git status | head -5")));
    cc += ccLine("user", "2026-10-15T10:00:02.000Z", result("t1", true, "Exit code 2\nfatal"));
    cc += ccLine("assistant", "2026-10-15T10:00:03.000Z", use("t2", "Bash", shell("FOO=1 make")));
    cc += ccLine("user", "2026-10-15T10:00:04.000Z", result("t2", false, "ok"));
    cc += ccLine("assistant", "2026-10-15T10:00:05.000Z", use("t3", "Bash", shell("grep \"a|b\" x.txt | wc -l")));
    cc += ccLine("assistant", "2026-10-15T10:00:06.000Z",
                 use("t4", "Bash", shell("cat > s.py <<'EOF'\nrm -rf x | y\nEOF\npython -I s.py 2>&1; sudo env A=1 ls -la")));
    cc += ccLine("assistant", "2026-10-15T10:00:07.000Z", use("p1", "PowerShell", shell("Get-Content x | Select-Object -First 5")));
    cc += ccLine("assistant", "2026-10-15T10:00:08.000Z",
                 use("p2", "PowerShell", shell("$env:X = 'a|b'; Set-Location 'C:\\w'; & \"C:\\Program Files\\Git\\bin\\bash.exe\" build.sh")));
    const std::string psKeywords = "if($LASTEXITCODE -ne 0){ exit 1 }; $h = @{Old='x';New='y'}; if (-not (Test-Path x)) { exit 2 }";
    cc += ccLine("assistant", "2026-10-15T10:00:08.500Z", use("p3", "PowerShell", shell(psKeywords)));
    cc += ccLine("assistant", "2026-10-15T10:00:09.000Z", use("r1", "Read", "{\"file_path\":\"a.cpp\"}"));
    // A raw 0xFF byte and an unpaired surrogate escape: the record must still be valid UTF-8.
    cc += ccLine("assistant", "2026-10-15T10:00:10.000Z",
                 "[{\"type\":\"tool_use\",\"id\":\"t9\",\"name\":\"Bash\",\"input\":{\"command\":\"echo \xff\\ud800 done\"}}]");
    // Search patterns: a search tool's argument (Glob's is a file name, not a search); value
    // options (-A 3, -m 5, -t cpp, -g, --glob, -C 2) are not patterns; -e repeats; -f files and an
    // expanded $PAT are not read; Select-String arrays, positional and ambiguous parameters;
    // findstr /C:.
    cc += ccLine("assistant", "2026-10-15T10:00:12.000Z", use("g1", "Grep", "{\"pattern\":\"alpha|beta\",\"path\":\"src\"}"));
    cc += ccLine("assistant", "2026-10-15T10:00:13.000Z", use("g2", "Glob", "{\"pattern\":\"**/*.cpp\"}"));
    const std::string grepOptions = "grep -n -A 3 -e error -e 'warn|fail' --include=*.cpp -m 5 src | rg -t cpp -g '*.h' TODO";
    const std::string grepDialects = "grep -rnE \"class|struct\" toolkit && forge grep --glob '*.cpp' --top 5 -j 2 -C 2 \"omega\\|sigma\" && "
                                     "grep \"gamma\\|delta\" f; egrep -f pats.txt x";
    const std::string grepUnread = "grep \"$PAT\" f; grep -- -x f; grep -f pats.txt f; n=$(grep -n '^int main' a.c | cut -d: -f1); "
                                   "(cd x && grep 'beta)' && rg iota)";
    const std::string psSearch = "Get-ChildItem -Recurse | Select-String -Pattern 'alpha','beta' -Context 2 | sls -SimpleMatch gamma; "
                                 "findstr /S /C:\"delta one\" /C:epsilon *.txt";
    const std::string psSearch2 = "Select-String -Path x.txt 'zeta\\|eta'; Select-String -Pa foo x; rg '(red|green)' .; "
                                  "$n = (Get-Content x | sls kappa); $m = @(Get-Content x | sls 'lambda')";
    cc += ccLine("assistant", "2026-10-15T10:00:14.000Z", use("b1", "Bash", shell(grepOptions)));
    cc += ccLine("assistant", "2026-10-15T10:00:15.000Z", use("b2", "Bash", shell(grepDialects)));
    cc += ccLine("assistant", "2026-10-15T10:00:16.000Z", use("b3", "Bash", shell(grepUnread)));
    cc += ccLine("assistant", "2026-10-15T10:00:17.000Z", use("b4", "Bash", shell("grep -f pats.txt f")));
    cc += ccLine("assistant", "2026-10-15T10:00:18.000Z", use("ps1", "PowerShell", shell(psSearch)));
    cc += ccLine("assistant", "2026-10-15T10:00:19.000Z", use("ps2", "PowerShell", shell(psSearch2)));
    writeFixture(claudeSession + ".jsonl", cc);
    writeFixture(claudeSession + "/subagents/agent-s1.meta.json", "{\"agentType\":\"Explore\"}\n");
    writeFixture(claudeSession + "/subagents/agent-s1.jsonl",
                 "{\"type\":\"assistant\",\"isSidechain\":true,\"sessionId\":\"tools-cc1\",\"timestamp\":\"2026-10-15T10:00:11.000Z\","
                 "\"message\":{\"role\":\"assistant\",\"content\":" +
                     use("s1", "Bash", shell("ls -la")) + "}}\n");

    // Copilot CLI: execution_start / execution_complete pairs by toolCallId; success stays true for
    // a non-zero shellExecution.exitCode (measured), a subagent's calls carry a top-level agentId.
    std::string copRoot = tmp + "copilot";
    auto copSession = [&](std::string_view id, std::string_view cwd, std::string_view events) {
        std::filesystem::create_directories(copRoot + "/session-state/" + std::string(id));
        writeFixture(copRoot + "/session-state/" + std::string(id) + "/events.jsonl",
                     "{\"type\":\"session.start\",\"timestamp\":\"2026-10-15T12:00:00.000Z\",\"data\":{\"sessionId\":\"" +
                         std::string(id) + "\",\"context\":{\"cwd\":" + quote(cwd) + "}}}\n" + std::string(events));
    };
    copSession("cop-tools1", repoDir,
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"toolCallId\":\"p1\",\"toolName\":\"powershell\","
               "\"arguments\":{\"command\":\"git log | Select-Object -First 3\",\"description\":\"d\"},\"turnId\":\"0\"}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T12:00:03.000Z\",\"data\":{\"toolCallId\":\"p1\",\"success\":true,"
               "\"result\":{\"content\":\"x\"},\"shellExecution\":{\"exitCode\":1}}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:04.000Z\",\"data\":{\"toolCallId\":\"p2\",\"toolName\":\"view\",\"arguments\":{\"path\":\"a.cpp\"}}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T12:00:05.000Z\",\"data\":{\"toolCallId\":\"p2\",\"success\":false,"
               "\"error\":{\"code\":\"failure\",\"message\":\"m\"}}}\n"
               "{\"type\":\"tool.execution_start\",\"agentId\":\"sub1\",\"timestamp\":\"2026-10-15T12:00:06.000Z\",\"data\":{\"toolCallId\":\"p3\","
               "\"toolName\":\"powershell\",\"arguments\":{\"command\":\"Get-ChildItem\"}}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:07.000Z\",\"data\":{\"model\":\"m1\"}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:08.000Z\",\"data\":{\"toolCallId\":\"p4\",\"toolName\":\"rg\","
               "\"arguments\":{\"pattern\":\"error|failed|failure\",\"paths\":[\"src\"]}}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:09.000Z\",\"data\":{\"toolCallId\":\"p5\",\"toolName\":\"grep\","
               "\"arguments\":{\"pattern\":\"alpha|beta\"}}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:10.000Z\",\"data\":{\"toolCallId\":\"p6\",\"toolName\":\"grep_search\","
               "\"arguments\":{\"query\":\"^(begin)$|\\\\bend\\\\b|ab|x+y\",\"isRegexp\":true}}}\n");
    copSession("cop-elsewhere", tmp + "Elsewhere",
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"toolCallId\":\"q1\",\"toolName\":\"view\",\"arguments\":{}}}\n");

    // VS Code Chat: result.metadata.toolCallRounds ids are the response parts' toolCallId plus
    // "__vscode-<n>"; terminal exit codes and subagent calls exist only in the response parts.
    std::string vscRoot = tmp + "vscode";
    std::filesystem::create_directories(vscRoot + "/ws1/chatSessions");
    {
        std::string uri = slashes((repoDir.starts_with("/") ? "file://" : "file:///") + repoDir);
        writeFixture(vscRoot + "/ws1/workspace.json", "{\"folder\":" + quote(uri) + "}\n");
        std::string chat;
        chat += "{\"kind\":0,\"v\":{\"sessionId\":\"vsc-tools1\",\"creationDate\":1792065600000,\"requests\":[]}}\n";
        chat += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"modelId\":\"m\"}]}\n";
        chat += "{\"kind\":2,\"k\":[\"requests\",0,\"response\"],\"v\":[{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"call_A\","
                "\"toolId\":\"run_in_terminal\",\"toolSpecificData\":{\"kind\":\"terminal\",\"language\":\"pwsh\",\"commandLine\":{\"original\":" +
                quote("npm test; Get-Content log | Select-Object -Last 2") +
                "},\"terminalCommandState\":{\"exitCode\":1}}},"
                "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"toolu_S\",\"toolId\":\"copilot_listDirectory\",\"subAgentInvocationId\":\"call_X\"},"
                "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"call_G\",\"toolId\":\"copilot_findTextInFiles\"},"
                "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"call_H\",\"toolId\":\"copilot_findTextInFiles\"}]}\n";
        chat += "{\"kind\":1,\"k\":[\"requests\",0,\"result\"],\"v\":{\"metadata\":{\"toolCallRounds\":[{\"toolCalls\":["
                "{\"id\":\"call_A__vscode-1\",\"name\":\"run_in_terminal\",\"arguments\":" +
                quote("{\"command\":\"npm test\"}") + "},"
                                                      "{\"id\":\"call_B__vscode-2\",\"name\":\"read_file\",\"arguments\":" +
                quote("{\"filePath\":\"a.cpp\"}") + "},{\"id\":\"call_G__vscode-3\",\"name\":\"grep_search\",\"arguments\":" +
                quote("{\"query\":\"Error|failed\",\"isRegexp\":true}") + "},{\"id\":\"call_I__vscode-4\",\"name\":\"github_text_search\",\"arguments\":" +
                quote("{\"query\":\"efg|ab\",\"scope\":\"repo\"}") + "}]}]}}}\n";
        writeFixture(vscRoot + "/ws1/chatSessions/vsc-tools1.jsonl", chat);
    }

    std::vector<std::string_view> base = { "retro", "--tools", "--project", repoDir, "--since", "2026-10-15T10:00:00",
                                           "--until", "2026-12-31", "--claude-projects-dir", claudeRoot,
                                           "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot };
    auto withArgs = [&](std::initializer_list<std::string_view> extra) {
        std::vector<std::string_view> args = base;
        args.insert(args.end(), extra.begin(), extra.end());
        return runForge(args);
    };
    auto records = [](const Result& r) {
        std::vector<JsonValue> out;
        for (std::string_view line : splitLines(r.out)) {
            CHECK(validateUtf8(line).has_value());
            auto parsed = parseJson(line);
            CHECK(parsed && parsed->isObject());
            if (parsed)
                out.push_back(std::move(*parsed));
        }
        return out;
    };
    auto find = [](const std::vector<JsonValue>& rs, std::string_view key, std::string_view value) -> const JsonValue* {
        for (const auto& r : rs)
            if (auto* v = r.get(key); v && v->isString() && v->strVal == value)
                return &r;
        return nullptr;
    };
    auto heads = [](const JsonValue* r) {
        std::vector<std::string> out;
        if (auto* h = r ? r->get("heads") : nullptr; h && h->isArray())
            for (const auto& e : h->arrVal)
                out.push_back(e.strVal);
        return out;
    };
    auto targets = [](const JsonValue* r) {
        std::vector<std::string> out;
        if (auto* t = r ? r->get("targets") : nullptr; t && t->isArray())
            for (const auto& e : t->arrVal)
                out.push_back(e.strVal);
        return out;
    };
    using Heads = std::vector<std::string>;

    Result r = withArgs({});
    CHECK(r.code == 0);
    auto rs = records(r);
    // 17 Claude main (t0 is before --since) + 1 subagent + 6 Copilot (cop-elsewhere is another
    // project) + 6 VS Code.
    CHECK(rs.size() == 30);

    // Claude: heads drop cd, assignments, sudo/env and here-document bodies; quoted pipes do not
    // split; targets resolve script/subcommand runners (git status, build.sh, s.py).
    const JsonValue* t1 = find(rs, "command", "cd a && git status | head -5");
    CHECK(t1 != nullptr);
    if (t1) {
        CHECK(t1->get("host")->strVal == "claude");
        CHECK(t1->get("sessionId")->strVal == "tools-cc1");
        CHECK(t1->get("timestamp")->strVal == "2026-10-15T10:00:01.000Z");
        CHECK(t1->get("project")->strVal == "ToolProj");
        CHECK(t1->get("projectPath")->strVal == repoDir);
        CHECK(t1->get("tool")->strVal == "Bash");
        CHECK(!t1->get("isSubagent")->boolOr(true));
        CHECK(t1->get("isShell")->boolOr(false));
        CHECK(t1->get("head")->strVal == "git");
        CHECK(t1->get("target")->strVal == "git status");
        CHECK(t1->get("failStreak")->intOr() == 1);
        CHECK(t1->get("exitCode")->intOr() == 2);
        CHECK(t1->get("error")->boolOr(false));
    }
    CHECK(heads(t1) == Heads({ "git", "head" }));
    CHECK(targets(t1) == Heads({ "git status", "head" }));
    const JsonValue* t2 = find(rs, "command", "FOO=1 make");
    CHECK(heads(t2) == Heads({ "make" }));
    CHECK(t2 && t2->get("target")->strVal == "make" && t2->get("failStreak")->intOr() == 0 &&
          t2->get("exitCode")->isNull() && !t2->get("error")->boolOr(true));
    const JsonValue* t3 = find(rs, "command", "grep \"a|b\" x.txt | wc -l");
    CHECK(heads(t3) == Heads({ "grep", "wc" }));
    CHECK(t3 && t3->get("error")->isNull());
    const JsonValue* t4 = find(rs, "command", "cat > s.py <<'EOF'\nrm -rf x | y\nEOF\npython -I s.py 2>&1; sudo env A=1 ls -la");
    CHECK(heads(t4) == Heads({ "cat", "python", "ls" }));
    CHECK(targets(t4) == Heads({ "cat", "s.py", "ls" }));
    CHECK(heads(find(rs, "command", "Get-Content x | Select-Object -First 5")) == Heads({ "Get-Content", "Select-Object" }));
    const JsonValue* p2 = find(rs, "command", "$env:X = 'a|b'; Set-Location 'C:\\w'; & \"C:\\Program Files\\Git\\bin\\bash.exe\" build.sh");
    CHECK(heads(p2) == Heads({ "bash" }));
    CHECK(p2 && p2->get("target")->strVal == "build.sh");
    // Glued keywords, hash-table literal ; and -operators: these produced if($LASTEXITCODE, Old and
    // -not heads on this machine's transcripts before the rules covered them.
    CHECK(heads(find(rs, "command", psKeywords)) == Heads({ "Test-Path" }));
    const JsonValue* read = find(rs, "tool", "Read");
    CHECK(read && !read->get("isShell")->boolOr(true) && read->get("command")->isNull() && read->get("head")->isNull() &&
          read->get("heads")->isNull() && read->get("target")->isNull() && read->get("targets")->isNull() &&
          read->get("failStreak")->isNull());
    CHECK(find(rs, "command", "early") == nullptr);
    const JsonValue* bad = nullptr;
    for (const auto& rec : rs)
        if (auto* c = rec.get("command"); c && c->isString() && c->strVal.starts_with("echo "))
            bad = &rec;
    CHECK(bad && bad->get("command")->strVal.find("\xEF\xBF\xBD") != std::string::npos && heads(bad) == Heads({ "echo" }));
    const JsonValue* sub = find(rs, "command", "ls -la");
    CHECK(sub && sub->get("isSubagent")->boolOr(false) && sub->get("sessionId")->strVal == "tools-cc1");

    // Copilot: exit code from shellExecution, error from success, subagent from agentId.
    const JsonValue* p1 = find(rs, "command", "git log | Select-Object -First 3");
    CHECK(p1 && p1->get("host")->strVal == "copilot" && p1->get("tool")->strVal == "powershell" &&
          p1->get("exitCode")->intOr() == 1 && !p1->get("error")->boolOr(true) && !p1->get("isSubagent")->boolOr(true));
    CHECK(heads(p1) == Heads({ "git", "Select-Object" }));
    const JsonValue* view = find(rs, "tool", "view");
    CHECK(view && view->get("error")->boolOr(false) && view->get("sessionId")->strVal == "cop-tools1");
    const JsonValue* p3 = find(rs, "command", "Get-ChildItem");
    CHECK(p3 && p3->get("isSubagent")->boolOr(false));

    // VS Code: the response part supplies the run command and exit code; a call only in
    // toolCallRounds and a subagent call only in the response parts both appear.
    const JsonValue* term = find(rs, "tool", "run_in_terminal");
    CHECK(term && term->get("host")->strVal == "vscode" && term->get("exitCode")->intOr() == 1 &&
          term->get("timestamp")->strVal == "2026-10-15T12:00:00.000Z" && term->get("project")->strVal == "ToolProj");
    CHECK(heads(term) == Heads({ "npm", "Get-Content", "Select-Object" }));
    CHECK(find(rs, "tool", "read_file") != nullptr);
    const JsonValue* listDir = find(rs, "tool", "copilot_listDirectory");
    CHECK(listDir && listDir->get("isSubagent")->boolOr(false));

    // patterns: null when the call searches nothing, [] when it searches but no pattern can be
    // read.
    using Patterns = std::optional<std::vector<std::string>>;
    auto patterns = [](const JsonValue* r) -> Patterns {
        const JsonValue* p = r ? r->get("patterns") : nullptr;
        CHECK(p && (p->isNull() || p->isArray()));
        if (!p || !p->isArray())
            return std::nullopt;
        std::vector<std::string> out;
        for (const auto& e : p->arrVal)
            out.push_back(e.strVal);
        return out;
    };
    for (const auto& rec : rs)
        CHECK(rec.get("patterns") != nullptr);
    CHECK(patterns(find(rs, "tool", "Grep")) == Patterns(Heads({ "alpha|beta" })));
    CHECK(patterns(find(rs, "tool", "Glob")) == std::nullopt);
    CHECK(patterns(read) == std::nullopt);
    CHECK(patterns(t1) == std::nullopt);
    CHECK(patterns(t3) == Patterns(Heads({ "a|b" })));
    CHECK(patterns(find(rs, "command", grepOptions)) == Patterns(Heads({ "error", "warn|fail", "TODO" })));
    CHECK(patterns(find(rs, "command", grepDialects)) == Patterns(Heads({ "class|struct", "omega\\|sigma", "gamma\\|delta" })));
    // A search inside $( ) counts; a subshell's closing ) is no part of the pattern, a quoted one
    // is.
    CHECK(patterns(find(rs, "command", grepUnread)) == Patterns(Heads({ "-x", "^int main", "beta)", "iota" })));
    CHECK(patterns(find(rs, "command", "grep -f pats.txt f")) == Patterns(Heads{}));
    CHECK(patterns(find(rs, "command", psSearch)) == Patterns(Heads({ "alpha", "beta", "gamma", "delta one", "epsilon" })));
    CHECK(patterns(find(rs, "command", psSearch2)) == Patterns(Heads({ "zeta\\|eta", "(red|green)", "kappa", "lambda" })));
    CHECK(patterns(find(rs, "tool", "rg")) == Patterns(Heads({ "error|failed|failure" })));
    CHECK(patterns(find(rs, "tool", "grep")) == Patterns(Heads({ "alpha|beta" })));
    CHECK(patterns(find(rs, "tool", "grep_search")) == Patterns(Heads({ "^(begin)$|\\bend\\b|ab|x+y" })));
    CHECK(patterns(find(rs, "tool", "github_text_search")) == Patterns(Heads({ "efg|ab" })));
    // VS Code names a call by its response part's toolId; the arguments are the round's.
    std::vector<Patterns> findText;
    for (const auto& rec : rs)
        if (rec.get("tool")->strVal == "copilot_findTextInFiles")
            findText.push_back(patterns(&rec));
    CHECK(findText == std::vector<Patterns>({ Patterns(Heads({ "Error|failed" })), Patterns(Heads{}) }));

    // --all-projects adds the other project's session; --no-commands keeps heads, drops text and
    // patterns.
    CHECK(records(withArgs({ "--all-projects" })).size() == 31);
    Result quiet = withArgs({ "--no-commands" });
    CHECK(quiet.code == 0 && quiet.out.find("cd a &&") == std::string::npos);
    auto quietRs = records(quiet);
    CHECK(quietRs.size() == 30);
    bool anyCommand = false;
    for (const auto& rec : quietRs)
        anyCommand = anyCommand || !rec.get("command")->isNull() || patterns(&rec);
    CHECK(!anyCommand);
    CHECK(quiet.out.find("alpha") == std::string::npos);
    CHECK(find(quietRs, "head", "npm") != nullptr);
    CHECK(find(quietRs, "target", "git status") != nullptr);

    // --summary: calls by host and tool, then heads over every pipeline segment.
    Result summary = withArgs({ "--summary" });
    CHECK(summary.code == 0);
    auto rowIn = [](std::string_view text, std::vector<std::string_view> cells) {
        for (std::string_view line : splitLines(text)) {
            std::vector<std::string_view> words;
            for (std::size_t i = 0; i < line.size();) {
                std::size_t j = line.find(' ', i);
                if (j == std::string_view::npos)
                    j = line.size();
                if (j > i)
                    words.push_back(line.substr(i, j - i));
                i = j + 1;
            }
            if (words == cells)
                return true;
        }
        return false;
    };
    auto hasRow = [&](std::vector<std::string_view> cells) { return rowIn(summary.out, std::move(cells)); };
    CHECK(hasRow({ "claude", "Bash", "10" }));
    CHECK(hasRow({ "claude", "PowerShell", "5" }));
    CHECK(hasRow({ "copilot", "powershell", "2" }));
    CHECK(hasRow({ "vscode", "run_in_terminal", "1" }));
    CHECK(hasRow({ "Select-Object", "3" }));
    CHECK(hasRow({ "git", "2" }));
    CHECK(hasRow({ "build.sh", "1", "0", "0" }));
    CHECK(hasRow({ "git", "status", "1", "1", "1" }));
    // Word pairs: words that are alternatives of one pattern, counted once per distinct pattern
    // text (alpha|beta comes from Claude Grep and Copilot grep). \| separates only in a basic-regex
    // grep or a PowerShell command (not in forge grep under Bash); nested (red|green), two-letter
    // and non-word alternatives, and a pattern left with one word (efg|ab) give no pair.
    CHECK(summary.out.find("25 distinct search patterns, 8 with two or more one-word alternatives\n") != std::string::npos);
    CHECK(summary.out.find("top 9 alternative word pairs") != std::string::npos);
    CHECK(hasRow({ "first", "second", "patterns" }));
    CHECK(hasRow({ "error", "failed", "2" }));
    CHECK(hasRow({ "error", "failure", "1" }));
    CHECK(hasRow({ "failed", "failure", "1" }));
    CHECK(hasRow({ "alpha", "beta", "1" }));
    CHECK(hasRow({ "class", "struct", "1" }));
    CHECK(hasRow({ "fail", "warn", "1" }));
    CHECK(hasRow({ "delta", "gamma", "1" }));
    CHECK(hasRow({ "eta", "zeta", "1" }));
    CHECK(hasRow({ "begin", "end", "1" }));
    for (std::string_view word : { "omega", "sigma", "red", "green", "efg", "ab" })
        CHECK(summary.out.find(" " + std::string(word) + " ") == std::string::npos);
    // --top limits the pairs as it does the heads: count first, then the pair.
    Result top2 = withArgs({ "--summary", "--top", "2" });
    CHECK(top2.out.find("top 2 alternative word pairs") != std::string::npos);
    CHECK(rowIn(top2.out, { "error", "failed", "2" }) && rowIn(top2.out, { "alpha", "beta", "1" }));
    CHECK(top2.out.find("begin") == std::string::npos);

    // Relative --since; flags that only apply to --tools/--episodes, and report flags, are named
    // errors.
    CHECK(records(runForge({ "retro", "--tools", "--all-projects", "--since", "10000d", "--claude-projects-dir", claudeRoot,
                             "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot }))
              .size() == 32);
    CHECK(records(runForge({ "retro", "--tools", "--all-projects", "--since", "1d", "--claude-projects-dir", claudeRoot,
                             "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot }))
              .empty());
    Result orphan = runForge({ "retro", "--summary" });
    CHECK(orphan.code == 2 && orphan.err == "forge retro: --summary, --no-commands and --all-projects need --tools or --episodes\n");
    Result mixed = runForge({ "retro", "--tools", "--json" });
    CHECK(mixed.code == 2 && mixed.err == "forge retro: --tools writes JSONL to stdout; --json, --stdout, --watch, --threshold and --live-path do not apply\n");
    Result both = runForge({ "retro", "--tools", "--episodes" });
    CHECK(both.code == 2 && both.err == "forge retro: --tools, --episodes and --sessions cannot be combined\n");
    Result epMixed = runForge({ "retro", "--episodes", "--json" });
    CHECK(epMixed.code == 2 && epMixed.err == "forge retro: --episodes writes JSONL to stdout; --json, --stdout, --watch, --threshold and --live-path do not apply\n");

    // A transcript last written before --since is not read (no event in it can be newer), even
    // though these fixtures' timestamps lie inside the window; written again, it is read.
    std::error_code ec;
    auto setWritten = [&](std::filesystem::file_time_type when) {
        for (const std::string& root : { claudeRoot, copRoot, vscRoot })
            for (const auto& entry : std::filesystem::recursive_directory_iterator(pathFromUtf8(root), ec))
                if (entry.is_regular_file())
                    std::filesystem::last_write_time(entry.path(), when, ec);
    };
    const std::size_t windowed = records(withArgs({})).size();
    CHECK(windowed > 0);
    setWritten(std::chrono::clock_cast<std::chrono::file_clock>(
        std::chrono::sys_days{ std::chrono::year{ 2026 } / 10 / 1 }));
    CHECK(records(withArgs({})).empty());
    setWritten(std::filesystem::file_time_type::clock::now());
    CHECK(records(withArgs({})).size() == windowed);

    std::filesystem::remove_all(tmp, ec);
}

// forge retro --sessions: one JSONL record per session of every project, from transcript layouts
// nested below each root (two machines' Claude trees, a partial backup copy of one session, a
// copied `~/.claude` with its history.jsonl, Copilot and VS Code stores one level down). The record
// is the report's session object plus cache-write tokens, the day-by-model token split, typed skill
// commands and per-tool calls and errors.
void retroSessionsEmitsOneRecordPerSessionFromNestedRoots()
{
    auto quote = [](std::string_view s) {
        JsonWriter w;
        w.string(s);
        return w.text();
    };
    std::string tmp = makeTempDir();
    // Lines no adapter reads, to make a file the larger copy without changing what it records.
    const std::string padding = "{\"type\":\"progress\",\"data\":\"" + std::string(4000, 'p') + "\"}\n";

    // Claude Code, machine A: a typed skill command (its skill prompt's parentUuid is the command
    // message), a typed built-in command (no skill prompt), turns on two UTC days and two models, a
    // Skill tool load, and a subagent transcript padded to be larger than the session's own file.
    std::string claudeRoot = tmp + "claude";
    std::string projA = claudeRoot + "/machineA/projects/-w-ProjA";
    std::filesystem::create_directories(projA + "/sess-a1/subagents");
    auto ccLine = [&](std::string_view sid, std::string_view type, std::string_view ts, std::string_view rest) {
        return "{\"type\":\"" + std::string(type) + "\",\"sessionId\":\"" + std::string(sid) + "\",\"cwd\":\"/w/Proj" +
               std::string(sid == "sess-b1" ? "B" : "A") + "\",\"timestamp\":\"" + std::string(ts) + "\"," +
               std::string(rest) + "}\n";
    };
    auto turn = [&](std::string_view sid, std::string_view ts, std::string_view req, std::string_view model,
                    std::string_view usage, std::string_view content) {
        return ccLine(sid, "assistant", ts,
                      "\"requestId\":\"" + std::string(req) + "\",\"message\":{\"role\":\"assistant\",\"model\":\"" +
                          std::string(model) + "\",\"usage\":" + std::string(usage) + ",\"content\":" + std::string(content) + "}");
    };
    auto usage = [](int in, int out, int read, int write) {
        return "{\"input_tokens\":" + std::to_string(in) + ",\"output_tokens\":" + std::to_string(out) +
               ",\"cache_read_input_tokens\":" + std::to_string(read) + ",\"cache_creation_input_tokens\":" +
               std::to_string(write) + "}";
    };
    auto use = [](std::string_view id, std::string_view name, std::string_view input) {
        return "{\"type\":\"tool_use\",\"id\":\"" + std::string(id) + "\",\"name\":\"" + std::string(name) + "\",\"input\":" +
               std::string(input) + "}";
    };
    auto result = [&](std::string_view sid, std::string_view ts, std::string_view id, std::string_view errorFlag) {
        return ccLine(sid, "user", ts,
                      "\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"" +
                          std::string(id) + "\",\"content\":\"x\"" + std::string(errorFlag) + "}]}");
    };
    auto userText = [&](std::string_view sid, std::string_view ts, std::string_view uuid, std::string_view text) {
        return ccLine(sid, "user", ts,
                      "\"uuid\":\"" + std::string(uuid) + "\",\"message\":{\"role\":\"user\",\"content\":" + quote(text) + "}");
    };
    std::string a1;
    a1 += userText("sess-a1", "2026-11-01T23:59:00.000Z", "u1", "go");
    a1 += userText("sess-a1", "2026-11-01T23:59:03.000Z", "cmd2",
                   "<command-name>/model</command-name>\n<command-message>model</command-message>\n<command-args></command-args>");
    a1 += userText("sess-a1", "2026-11-01T23:59:04.000Z", "out2", "<local-command-stdout>Set model</local-command-stdout>");
    a1 += userText("sess-a1", "2026-11-01T23:59:05.000Z", "cmd1",
                   "<command-message>deploy</command-message>\n<command-name>/deploy</command-name>");
    a1 += ccLine("sess-a1", "user", "2026-11-01T23:59:06.000Z",
                 "\"parentUuid\":\"cmd1\",\"isMeta\":true,\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\","
                 "\"text\":\"Base directory for this skill: /s/deploy\\n\\nDeploy.\"}]}");
    a1 += turn("sess-a1", "2026-11-01T23:59:30.000Z", "q1", "claude-opus-5", usage(10, 20, 100, 40),
               "[" + use("t1", "Bash", "{\"command\":\"make\"}") + "]");
    a1 += result("sess-a1", "2026-11-01T23:59:40.000Z", "t1", ",\"is_error\":true");
    a1 += turn("sess-a1", "2026-11-02T00:00:30.000Z", "q2", "claude-opus-5", usage(1, 2, 3, 4),
               "[" + use("t2", "Bash", "{\"command\":\"make\"}") + "]");
    a1 += result("sess-a1", "2026-11-02T00:00:35.000Z", "t2", ",\"is_error\":false");
    a1 += turn("sess-a1", "2026-11-02T00:00:40.000Z", "q3", "claude-sonnet-5", usage(5, 6, 7, 8),
               "[" + use("r1", "Read", "{\"file_path\":\"a.cpp\"}") + "," + use("k1", "Skill", "{\"skill\":\"lint\"}") + "]");
    a1 += result("sess-a1", "2026-11-02T00:00:45.000Z", "r1", "");
    a1 += result("sess-a1", "2026-11-02T00:00:46.000Z", "k1", "");
    a1 += "{\"type\":\"cost-state\",\"sessionId\":\"sess-a1\",\"totalCostUSD\":1.5,\"hasUnknownModelCost\":false}\n";
    writeFixture(projA + "/sess-a1.jsonl", a1);
    writeFixture(projA + "/sess-a1/subagents/agent-x1.meta.json", "{\"agentType\":\"Explore\"}\n");
    writeFixture(projA + "/sess-a1/subagents/agent-x1.jsonl",
                 turn("sess-a1", "2026-11-02T00:01:00.000Z", "s1", "claude-sonnet-5", usage(50, 60, 70, 80),
                      "[" + use("g1", "Grep", "{}") + "]") +
                     result("sess-a1", "2026-11-02T00:01:05.000Z", "g1", ",\"is_error\":true") + padding + padding);
    // A partial copy of the same session in a backup tree that sorts first: the full copy counts.
    std::string backup = claudeRoot + "/backup/projects/-w-ProjA";
    std::filesystem::create_directories(backup);
    writeFixture(backup + "/sess-a1.jsonl", a1.substr(0, a1.find("\"requestId\":\"q2\"")) + "}\n");

    // Claude Code, machine B: a whole copied ~/.claude, whose history.jsonl names a session id but
    // is no transcript (padded so it would win a size tie-break).
    std::string dotClaude = claudeRoot + "/machineB/.claude";
    std::filesystem::create_directories(dotClaude + "/projects/-w-ProjB");
    writeFixture(dotClaude + "/history.jsonl",
                 "{\"display\":\"hi\",\"sessionId\":\"sess-b1\",\"timestamp\":1793700000000,\"project\":\"/w/ProjB\"}\n" + padding);
    writeFixture(dotClaude + "/projects/-w-ProjB/sess-b1.jsonl",
                 userText("sess-b1", "2026-11-03T08:00:00.000Z", "b0", "hello") +
                     turn("sess-b1", "2026-11-03T08:00:10.000Z", "b1", "claude-haiku-5", usage(1, 1, 0, 0), "[]"));

    // Copilot, one machine down: a typed skill (trigger user-invoked) beside an agent-invoked one,
    // a failed and a successful tool call, and per-request usage records on two days and models
    // (main agent and a subagent). A second session has only shutdown totals, which per-request
    // records cannot split.
    std::string copRoot = tmp + "copilot";
    auto copSession = [&](std::string_view id, std::string_view events) {
        std::string dir = copRoot + "/machineA/.copilot/session-state/" + std::string(id);
        std::filesystem::create_directories(dir);
        writeFixture(dir + "/events.jsonl",
                     "{\"type\":\"session.start\",\"timestamp\":\"2026-11-04T09:00:00.000Z\",\"data\":{\"sessionId\":\"" +
                         std::string(id) + "\",\"context\":{\"cwd\":\"/w/ProjC\"}}}\n" + std::string(events));
    };
    copSession("cop-n1",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-11-04T09:00:01.000Z\",\"data\":{\"content\":\"/review now\"}}\n"
               "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-11-04T09:00:02.000Z\",\"data\":{\"name\":\"review\",\"trigger\":\"user-invoked\",\"contentLength\":40}}\n"
               "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-11-04T09:00:03.000Z\",\"data\":{\"name\":\"lint\",\"trigger\":\"agent-invoked\",\"contentLength\":40}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-11-04T09:00:04.000Z\",\"data\":{\"toolCallId\":\"p1\",\"toolName\":\"powershell\",\"arguments\":{\"command\":\"make\"}}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-11-04T09:00:05.000Z\",\"data\":{\"toolCallId\":\"p1\",\"success\":false}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-11-04T09:00:06.000Z\",\"data\":{\"toolCallId\":\"p2\",\"toolName\":\"view\",\"arguments\":{}}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-11-04T09:00:07.000Z\",\"data\":{\"toolCallId\":\"p2\",\"success\":true}}\n"
               "{\"type\":\"session.usage_record\",\"timestamp\":\"2026-11-04T10:00:00.000Z\",\"data\":{\"usage\":{\"model\":\"m1\",\"inputTokens\":100,"
               "\"cacheReadTokens\":30,\"cacheWriteTokens\":10,\"outputTokens\":5,\"cost\":1}}}\n"
               "{\"type\":\"session.usage_record\",\"timestamp\":\"2026-11-05T10:00:00.000Z\",\"agentId\":\"sub1\",\"data\":{\"usage\":{\"model\":\"m2\","
               "\"inputTokens\":200,\"outputTokens\":7,\"cost\":0}}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-11-05T10:00:01.000Z\",\"data\":{\"apiCallId\":\"c1\",\"model\":\"m1\"}}\n");
    copSession("cop-n2",
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-11-04T09:00:01.000Z\",\"data\":{\"apiCallId\":\"c1\",\"model\":\"m1\"}}\n"
               "{\"type\":\"session.shutdown\",\"timestamp\":\"2026-11-04T09:00:02.000Z\",\"data\":{\"totalPremiumRequests\":1,\"totalNanoAiu\":7,"
               "\"agentMetrics\":{\"main\":{\"modelMetrics\":{\"m1\":{\"tokenDetails\":{\"input\":{\"tokenCount\":10},\"output\":{\"tokenCount\":1}}}}}}}}\n");

    // VS Code Chat, one level down: a typed /fix and a terminal call; VS Code records no cache
    // tokens and no failure flag.
    std::string vscRoot = tmp + "vscode";
    std::string ws = vscRoot + "/machineA/workspaceStorage/ws1";
    std::filesystem::create_directories(ws + "/chatSessions");
    writeFixture(ws + "/workspace.json", "{\"folder\":\"file:///w/ProjD\"}\n");
    writeFixture(ws + "/chatSessions/vsc-n1.jsonl",
                 "{\"kind\":0,\"v\":{\"sessionId\":\"vsc-n1\",\"creationDate\":1793966400000,\"requests\":[{\"requestId\":\"r0\","
                 "\"timestamp\":1793966400000,\"responseTimestamp\":1793966410000,\"modelId\":\"gpt-x\",\"message\":{\"text\":\"/fix it\"},"
                 "\"promptTokens\":1000,\"completionTokens\":50,\"result\":{\"metadata\":{\"toolCallRounds\":[{\"toolCalls\":[{\"id\":\"c1\","
                 "\"name\":\"run_in_terminal\",\"arguments\":" +
                     quote("{\"command\":\"make\"}") + "}]}]}}}]}}\n");

    auto run = [&](std::initializer_list<std::string_view> extra) {
        std::vector<std::string_view> args = { "retro", "--sessions", "--claude-projects-dir", claudeRoot,
                                               "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot };
        args.insert(args.end(), extra.begin(), extra.end());
        return runForge(args);
    };
    auto records = [](const Result& r) {
        std::vector<JsonValue> out;
        for (std::string_view line : splitLines(r.out)) {
            auto parsed = parseJson(line);
            CHECK(parsed && parsed->isObject());
            if (parsed)
                out.push_back(std::move(*parsed));
        }
        return out;
    };
    auto ids = [&](const Result& r) {
        std::vector<std::string> out;
        for (const auto& rec : records(r))
            out.push_back(rec.get("sessionId") ? rec.get("sessionId")->strVal : "?");
        return out;
    };
    // A value as text: numbers in %g, null as "null", objects and arrays as compact JSON with
    // unquoted keys and strings.
    std::function<std::string(const JsonValue*)> text = [&](const JsonValue* v) -> std::string {
        if (!v)
            return "missing";
        if (v->isNull())
            return "null";
        if (v->isString())
            return v->strVal;
        if (v->isNumber()) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%g", v->numVal);
            return buf;
        }
        if (v->isBool())
            return v->boolOr() ? "true" : "false";
        std::string out = v->isArray() ? "[" : "{";
        for (std::size_t i = 0; i < (v->isArray() ? v->arrVal.size() : v->objKeys.size()); ++i)
            out += (i ? "," : "") + (v->isArray() ? text(&v->arrVal[i]) : v->objKeys[i] + ":" + text(&v->objVals[i]));
        return out + (v->isArray() ? "]" : "}");
    };

    Result all = run({});
    CHECK(all.code == 0);
    // Sorted by start; the backup copy, history.jsonl and the subagent transcript add no session.
    CHECK(ids(all) == std::vector<std::string>({ "sess-a1", "sess-b1", "cop-n1", "cop-n2", "vsc-n1" }));
    auto rs = records(all);
    auto rec = [&](std::string_view id) -> const JsonValue* {
        for (const auto& r : rs)
            if (r.get("sessionId") && r.get("sessionId")->strVal == id)
                return &r;
        return nullptr;
    };
    auto at = [&](std::string_view id, std::string_view key) {
        const JsonValue* r = rec(id);
        return text(r ? r->get(key) : nullptr);
    };

    // Claude: main-agent tokens with cache read and write (input includes both), subagent tokens
    // apart, the split by UTC day and model covering both, typed skills apart from typed built-ins
    // and from Skill tool loads, and per-tool calls and failures including the subagent's.
    CHECK(at("sess-a1", "host") == "claude" && at("sess-a1", "source") == "claude-code");
    CHECK(at("sess-a1", "project") == "ProjA" && at("sess-a1", "projectPath") == "/w/ProjA");
    CHECK(at("sess-a1", "turns") == "3");
    CHECK(at("sess-a1", "inputTokens") == "178" && at("sess-a1", "cacheReadTokens") == "110" &&
          at("sess-a1", "cacheWriteTokens") == "52" && at("sess-a1", "outputTokens") == "28");
    CHECK(at("sess-a1", "subagentCount") == "1" && at("sess-a1", "subagentInputTokens") == "200" &&
          at("sess-a1", "subagentCacheReadTokens") == "70" && at("sess-a1", "subagentCacheWriteTokens") == "80" &&
          at("sess-a1", "subagentOutputTokens") == "60");
    CHECK(at("sess-a1", "byDayModel") ==
          "[{day:2026-11-01,model:claude-opus-5,inputTokens:150,cacheReadTokens:100,cacheWriteTokens:40,outputTokens:20},"
          "{day:2026-11-02,model:claude-opus-5,inputTokens:8,cacheReadTokens:3,cacheWriteTokens:4,outputTokens:2},"
          "{day:2026-11-02,model:claude-sonnet-5,inputTokens:220,cacheReadTokens:77,cacheWriteTokens:88,outputTokens:66}]");
    CHECK(at("sess-a1", "byDayModelGap") == "null");
    CHECK(at("sess-a1", "commands") == "{deploy:1,model:1}");
    CHECK(at("sess-a1", "skillCommands") == "{deploy:1}");
    CHECK(at("sess-a1", "tools") == "{Bash:{calls:2,errors:1},Grep:{calls:1,errors:1},Read:{calls:1,errors:0},Skill:{calls:1,errors:0}}");
    CHECK(at("sess-a1", "models") == "{claude-opus-5:2,claude-sonnet-5:1}");
    CHECK(at("sess-a1", "agents") == "{Explore:1}");
    CHECK(at("sess-a1", "costUsd") == "1.5" && at("sess-a1", "premiumRequests") == "null" && at("sess-a1", "nanoAiu") == "null");
    CHECK(rec("sess-a1") && rec("sess-a1")->get("skills") && rec("sess-a1")->get("skills")->arrVal.size() == 1 &&
          text(rec("sess-a1")->get("skills")->arrVal[0].get("name")) == "lint");
    CHECK(at("sess-b1", "turns") == "1" && at("sess-b1", "costUsd") == "null");

    // Copilot: records split by day and model; a typed skill counts, an agent-invoked one does not;
    // shutdown totals alone cannot be split, and the record says why instead of guessing.
    CHECK(at("cop-n1", "host") == "copilot" && at("cop-n1", "inputTokens") == "100" && at("cop-n1", "cacheWriteTokens") == "10");
    CHECK(at("cop-n1", "byDayModel") ==
          "[{day:2026-11-04,model:m1,inputTokens:100,cacheReadTokens:30,cacheWriteTokens:10,outputTokens:5},"
          "{day:2026-11-05,model:m2,inputTokens:200,cacheReadTokens:0,cacheWriteTokens:0,outputTokens:7}]");
    CHECK(at("cop-n1", "commands") == "{review:1}" && at("cop-n1", "skillCommands") == "{review:1}");
    CHECK(at("cop-n1", "tools") == "{powershell:{calls:1,errors:1},view:{calls:1,errors:0}}");
    CHECK(at("cop-n1", "premiumRequests") == "1" && at("cop-n1", "costUsd") == "null");
    CHECK(at("cop-n2", "inputTokens") == "10" && at("cop-n2", "byDayModel") == "null" && at("cop-n2", "byDayModelGap") != "null");

    // VS Code: no cache counts and no failure flag are recorded, so they are null, not zero; which
    // typed commands were skills is not recorded either.
    CHECK(at("vsc-n1", "host") == "vscode" && at("vsc-n1", "project") == "ProjD");
    CHECK(at("vsc-n1", "inputTokens") == "1000" && at("vsc-n1", "cacheReadTokens") == "null" &&
          at("vsc-n1", "cacheWriteTokens") == "null");
    CHECK(at("vsc-n1", "byDayModel") ==
          "[{day:2026-11-06,model:gpt-x,inputTokens:1000,cacheReadTokens:null,cacheWriteTokens:null,outputTokens:50}]");
    CHECK(at("vsc-n1", "commands") == "{fix:1}" && at("vsc-n1", "skillCommands") == "null");
    CHECK(at("vsc-n1", "tools") == "{run_in_terminal:{calls:1,errors:null}}");

    // Selection: the window keeps sessions whose last event is inside it; --source and --session
    // narrow; options that do not apply are named errors.
    CHECK(ids(run({ "--since", "2026-11-03" })) == std::vector<std::string>({ "sess-b1", "cop-n1", "cop-n2", "vsc-n1" }));
    CHECK(ids(run({ "--until", "2026-11-03" })) == std::vector<std::string>({ "sess-a1" }));
    CHECK(ids(run({ "--source", "copilot" })) == std::vector<std::string>({ "cop-n1", "cop-n2" }));
    CHECK(ids(run({ "--session", "vsc-n1" })) == std::vector<std::string>({ "vsc-n1" }));
    Result project = run({ "--project", tmp });
    CHECK(project.code == 2 && project.err == "forge retro: --sessions reads every project's sessions; --project, --all-projects, "
                                              "--summary, --no-commands and --top do not apply\n");
    Result mixed = runForge({ "retro", "--sessions", "--tools" });
    CHECK(mixed.code == 2 && mixed.err == "forge retro: --tools, --episodes and --sessions cannot be combined\n");
    Result report = runForge({ "retro", "--sessions", "--json" });
    CHECK(report.code == 2 && report.err == "forge retro: --sessions writes JSONL to stdout; --json, --stdout, --watch, --threshold and --live-path do not apply\n");

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// forge retro --episodes: compact failures (with streak & recovery), user corrections, and claims
// (verified/refuted/unverified) across Claude Code, Copilot CLI, and VS Code Chat, plus
// cross-session hypothesis/friction clustering under --summary.
void retroEpisodesExtractsClaimsFailuresCorrectionsAndClusters()
{
    auto quote = [](std::string_view s) {
        JsonWriter w;
        w.string(s);
        return w.text();
    };
    std::string tmp = makeTempDir();
    std::string repoDir = tmp + "EpProj";
    std::filesystem::create_directories(repoDir);

    // Claude Code: two failures of build.sh with an intervening Edit (streak 1 -> 2 -> recovered),
    // a refuted causal claim before failure, a verified claim after passing build, and a user
    // correction.
    std::string encoded;
    for (unsigned char c : repoDir)
        encoded.push_back(((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? static_cast<char>(c) : '-');
    std::string claudeRoot = tmp + "claude";
    std::string claudeProj = claudeRoot + "/" + encoded;
    std::filesystem::create_directories(claudeProj);
    auto ccLine = [&](std::string_view role, std::string_view ts, std::string_view content) {
        return "{\"type\":\"" + std::string(role) + "\",\"sessionId\":\"ep-cc1\",\"cwd\":" + quote(repoDir) +
               ",\"timestamp\":\"" + std::string(ts) + "\",\"message\":{\"role\":\"" + std::string(role) +
               "\",\"content\":" + std::string(content) + "}}\n";
    };
    auto ccUse = [&](std::string_view id, std::string_view name, std::string_view input) {
        return "{\"type\":\"tool_use\",\"id\":\"" + std::string(id) + "\",\"name\":\"" + std::string(name) +
               "\",\"input\":" + std::string(input) + "}";
    };
    auto ccRes = [&](std::string_view id, bool isError, std::string_view text) {
        return "[{\"tool_use_id\":\"" + std::string(id) + "\",\"type\":\"tool_result\",\"content\":" + quote(text) +
               ",\"is_error\":" + (isError ? "true" : "false") + "}]";
    };
    std::string cc;
    cc += ccLine("user", "2026-10-15T10:00:00.000Z", "\"fix retro build\"");
    cc += ccLine("assistant", "2026-10-15T10:00:01.000Z",
                 "[{\"type\":\"text\",\"text\":\"The linker fails because retro.cpp lacks the Windows socket library.\"}," +
                     ccUse("c1", "Edit", "{\"file_path\":\"toolkit/retro.cpp\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:02.000Z", ccRes("c1", false, "ok"));
    cc += ccLine("assistant", "2026-10-15T10:00:03.000Z",
                 "[" + ccUse("c2", "Bash", "{\"command\":\"bash toolkit/build.sh --seek\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:04.000Z", ccRes("c2", true, "Exit code 1\nundefined symbol ws2_32"));
    cc += ccLine("assistant", "2026-10-15T10:00:05.000Z",
                 "[{\"type\":\"text\",\"text\":\"Trying again after updating the header.\"}," +
                     ccUse("c3", "Edit", "{\"file_path\":\"toolkit/retro.cpp\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:06.000Z", ccRes("c3", false, "ok"));
    cc += ccLine("assistant", "2026-10-15T10:00:07.000Z",
                 "[" + ccUse("c4", "Bash", "{\"command\":\"bash toolkit/build.sh --seek\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:08.000Z", ccRes("c4", true, "Exit code 1\nundefined symbol ws2_32"));
    cc += ccLine("assistant", "2026-10-15T10:00:08.500Z",
                 "[{\"type\":\"text\",\"text\":\"Inspecting files because the log looks odd.\"}," +
                     ccUse("c4b", "Bash", "{\"command\":\"ls -la\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:08.600Z",
                 "[{\"tool_use_id\":\"c4b\",\"type\":\"tool_result\",\"content\":\"ok\"}]"); // omitted is_error = success, non-check command does NOT verify claim
    cc += ccLine("user", "2026-10-15T10:00:08.700Z", "\"I thought we actually had that already, go ahead.\""); // mid-clause "actually" is not a correction
    cc += ccLine("assistant", "2026-10-15T10:00:09.000Z",
                 "[{\"type\":\"text\",\"text\":\"I'll check the build because it failed earlier.\"}," +
                     ccUse("c5", "Bash", "{\"command\":\"bash --norc -- toolkit/build.sh --seek\"}") + "]"); // "I'll ..." future intent is not a factual claim
    cc += ccLine("user", "2026-10-15T10:00:10.000Z",
                 "[{\"tool_use_id\":\"c5\",\"type\":\"tool_result\",\"content\":\"ok\"}]"); // omitted is_error resets failStreak and recovers build.sh
    cc += ccLine("assistant", "2026-10-15T10:00:11.000Z",
                 "[{\"type\":\"text\",\"text\":\"All tests pass unless ASAN is enabled.\"}," +
                     ccUse("c6", "Bash", "{\"command\":\"(git )\"}") + "]"); // edge case: ')' after subcmd runner
    cc += ccLine("user", "2026-10-15T10:00:11.500Z", ccRes("c6", false, "ok"));
    cc += ccLine("user", "2026-10-15T10:00:12.000Z", "\"No, don't disable ASAN; keep sanitizers active.\"");
    cc += ccLine("assistant", "2026-10-15T10:00:13.000Z",
                 "[" + ccUse("c7", "Edit", "{\"file_path\":\"toolkit/retro.cpp\"}") +
                     ",{\"type\":\"text\",\"text\":\"This works only if clang-cl links ws2_32 directly.\"}]");
    writeFixture(claudeProj + "/ep-cc1.jsonl", cc);

    // Copilot CLI: hits the same build.sh + retro.cpp + socket hypothesis in a separate session so
    // --episodes --summary clusters them across sessions.
    std::string copRoot = tmp + "copilot";
    std::filesystem::create_directories(copRoot + "/session-state/ep-cop1");
    std::string cop;
    cop += "{\"type\":\"session.start\",\"timestamp\":\"2026-10-15T11:00:00.000Z\",\"data\":{\"sessionId\":\"ep-cop1\",\"context\":{\"cwd\":" + quote(repoDir) + "}}}\n";
    cop += "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T11:00:01.000Z\",\"data\":{\"content\":\"\"}}\n"; // synthetic memory event, ignored
    cop += "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T11:00:02.000Z\",\"data\":{\"content\":\"build retro\"}}\n";
    cop += "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T11:00:03.000Z\",\"data\":{\"content\":\"The linker fails because retro.cpp misses the Windows socket library.\"}}\n";
    cop += "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T11:00:04.000Z\",\"data\":{\"toolCallId\":\"e1\",\"toolName\":\"edit\",\"arguments\":{\"path\":\"toolkit/retro.cpp\"}}}\n";
    cop += "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T11:00:05.000Z\",\"data\":{\"toolCallId\":\"e1\",\"success\":true}}\n";
    cop += "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T11:00:06.000Z\",\"data\":{\"toolCallId\":\"e2\",\"toolName\":\"powershell\",\"arguments\":{\"command\":\"bash toolkit/build.sh --seek\"}}}\n";
    cop += "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T11:00:07.000Z\",\"data\":{\"toolCallId\":\"e2\",\"success\":false,\"shellExecution\":{\"exitCode\":1},\"result\":{\"content\":\"building forge.exe\\ncustomMarker: bad flag\\nundefined symbol ws2_32\\n<shellId: 2 completed with exit code 1>\"}}}\n";
    writeFixture(copRoot + "/session-state/ep-cop1/events.jsonl", cop);

    // VS Code Chat: markdown response claim + terminal failure.
    std::string vscRoot = tmp + "vscode";
    std::filesystem::create_directories(vscRoot + "/ws1/chatSessions");
    std::string uri = slashes((repoDir.starts_with("/") ? "file://" : "file:///") + repoDir);
    writeFixture(vscRoot + "/ws1/workspace.json", "{\"folder\":" + quote(uri) + "}\n");
    std::string vsc;
    vsc += "{\"kind\":0,\"v\":{\"sessionId\":\"ep-vsc1\",\"creationDate\":1792065600000,\"requests\":[]}}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"responseTimestamp\":1792065610000,\"message\":{\"text\":\"check build\"}}]}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\",0,\"response\"],\"v\":[{\"value\":\"Root cause is a stale object file.\"},"
           "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"v1\",\"toolId\":\"run_in_terminal\",\"toolSpecificData\":{\"kind\":\"terminal\",\"language\":\"bash\",\"commandLine\":{\"original\":\"bash toolkit/build.sh\"}}}]}\n";
    // Incremental update repeating the pre-tool markdown alongside the finished exit code must not
    // emit the pre-tool claim a second time after the tool call.
    vsc += "{\"kind\":2,\"k\":[\"requests\",0,\"response\"],\"v\":[{\"value\":\"Root cause is a stale object file.\"},"
           "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"v1\",\"toolId\":\"run_in_terminal\",\"toolSpecificData\":{\"kind\":\"terminal\",\"language\":\"bash\",\"commandLine\":{\"original\":\"bash toolkit/build.sh\"},\"terminalCommandState\":{\"exitCode\":2}}}]}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",0,\"result\"],\"v\":{\"metadata\":{\"toolCallRounds\":[{\"toolCalls\":[{\"id\":\"v1__vscode-1\",\"name\":\"run_in_terminal\",\"arguments\":\"{\\\"command\\\":\\\"bash toolkit/build.sh\\\"}\"}]}]}}}\n";
    writeFixture(vscRoot + "/ws1/chatSessions/ep-vsc1.jsonl", vsc);

    auto runEp = [&](std::initializer_list<std::string_view> extra) {
        std::vector<std::string_view> args = { "retro", "--episodes", "--project", repoDir,
                                               "--since", "2026-10-15T00:00:00", "--until", "2026-12-31",
                                               "--claude-projects-dir", claudeRoot, "--copilot-dir", copRoot,
                                               "--vscode-storage-dir", vscRoot };
        args.insert(args.end(), extra.begin(), extra.end());
        return runForge(args);
    };

    Result epRes = runEp({});
    CHECK(epRes.code == 0);
    std::vector<JsonValue> eps;
    for (std::string_view line : splitLines(epRes.out)) {
        CHECK(validateUtf8(line).has_value());
        auto parsed = parseJson(line);
        CHECK(parsed && parsed->isObject());
        if (parsed)
            eps.push_back(std::move(*parsed));
    }

    int ccFail1 = 0, ccFail2 = 0, ccCorrections = 0, ccVerified = 0, ccRefuted = 0, ccUnverified = 0;
    int copFails = 0, vscFails = 0, vscClaims = 0;
    for (const auto& e : eps) {
        std::string host = e.get("host")->strVal;
        std::string kind = e.get("kind")->strVal;
        std::string status = e.get("status")->isString() ? e.get("status")->strVal : "";
        if (host == "claude" && kind == "fail") {
            CHECK(e.get("target")->strVal == "build.sh");
            CHECK(status == "recovered");
            if (e.get("streak")->intOr() == 1) {
                ++ccFail1;
                CHECK(e.get("hypothesis")->strVal.find("socket library") != std::string::npos);
                CHECK(e.get("evidence")->strVal.find("ws2_32") != std::string::npos);
            } else if (e.get("streak")->intOr() == 2) {
                ++ccFail2;
            }
        } else if (host == "claude" && kind == "correction") {
            ++ccCorrections;
            CHECK(e.get("text")->strVal.find("don't disable ASAN") != std::string::npos);
            CHECK(e.get("hypothesis")->strVal.find("ASAN") != std::string::npos);
        } else if (host == "claude" && kind == "claim") {
            if (status == "verified") ++ccVerified;
            else if (status == "refuted") ++ccRefuted;
            else if (status == "unverified") ++ccUnverified;
        } else if (host == "copilot" && kind == "fail") {
            ++copFails;
            CHECK(e.get("target")->strVal == "build.sh");
            CHECK(status == "unrecovered");
            CHECK(e.get("streak")->intOr() == 1);
            // Default evidence skips leading progress banner & trailing shellId footer to surface
            // the error marker line.
            CHECK(e.get("evidence")->strVal.starts_with("undefined symbol ws2_32"));
            CHECK(e.get("evidence")->strVal.find("building forge.exe") == std::string::npos);
            CHECK(e.get("evidence")->strVal.find("<shellId:") == std::string::npos);
        } else if (host == "vscode" && kind == "fail") {
            ++vscFails;
            CHECK(e.get("target")->strVal == "build.sh");
            CHECK(e.get("exitCode")->intOr() == 2);
        } else if (host == "vscode" && kind == "claim") {
            ++vscClaims;
        }
    }
    CHECK(ccFail1 == 1 && ccFail2 == 1);
    CHECK(ccCorrections == 1);
    CHECK(ccVerified == 1 && ccRefuted == 1 && ccUnverified == 2); // ls-la claim + post-edit claim stay unverified
    CHECK(copFails == 1);
    CHECK(vscFails == 1 && vscClaims == 1);

    // --no-commands drops raw command text while keeping target and text/hypothesis.
    Result quiet = runEp({ "--no-commands" });
    CHECK(quiet.code == 0 && quiet.out.find("bash toolkit/build.sh") == std::string::npos);
    CHECK(quiet.out.find("\"target\":\"build.sh\"") != std::string::npos);

    // --episodes --summary clusters the repeated build.sh + retro.cpp + socket hypothesis across
    // Claude and Copilot sessions and reports failing targets.
    Result sum = runEp({ "--summary" });
    CHECK(sum.code == 0);
    CHECK(sum.out.find("4 failures (2 recovered, 2 unrecovered), 1 user corrections, 6 claims (1 verified, 3 refuted, 2 unverified)") != std::string::npos);
    CHECK(sum.out.find("build.sh") != std::string::npos);
    CHECK(sum.out.find("sessions,") != std::string::npos);
    CHECK(sum.out.find("hint: candidate for") != std::string::npos);

    // --evidence-match prioritizes user patterns (case-insensitive) and --evidence-chars caps
    // length; without --episodes they fail with exit 2.
    Result customEv = runEp({ "--evidence-match", "custommarker", "--evidence-chars", "28" });
    CHECK(customEv.code == 0);
    bool sawCustom = false;
    for (std::string_view line : splitLines(customEv.out)) {
        auto parsed = parseJson(line);
        if (parsed && parsed->get("host")->strVal == "copilot" && parsed->get("kind")->strVal == "fail") {
            std::string ev = parsed->get("evidence")->strVal;
            sawCustom = ev.starts_with("customMarker: bad flag") && ev.size() <= 28;
        }
    }
    CHECK(sawCustom);
    Result orphanEv = runForge({ "retro", "--evidence-chars", "220" });
    CHECK(orphanEv.code == 2 && orphanEv.err == "forge retro: --evidence-match and --evidence-chars need --episodes\n");

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}
