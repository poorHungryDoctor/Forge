// forge retro: deterministic retrospective & live AI workflow monitor across Claude Code, Copilot
// CLI / VS Code Agent Host, and VS Code Native Chat.
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/inotify.h>
#include <sys/select.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;

std::string retroUsage()
{
    return "usage: forge retro [options]\n"
           "       forge retro --tools [--summary] [--no-commands] [--all-projects]\n"
           "                   [selection options]\n"
           "       forge retro --episodes [--summary] [--no-commands] [--all-projects]\n"
           "                   [selection options]\n"
           "       forge retro --sessions [selection options]\n"
           "       forge retro --help | -h\n"
           "\n"
           "options:\n"
           "  --project <path>            repository root to analyze\n"
           "                              (default: current directory)\n"
           "  --since <date>              ISO date/timestamp or <n>d (n days ago) start of\n"
           "                              window (default: 7 days ago)\n"
           "  --until <date>              ISO date/timestamp end of window (default: now)\n"
           "  --branch <name>             scope to sessions and commits on this branch\n"
           "  --session <id>              scope to a single session id\n"
           "  --source <src>              all | claude | copilot | vscode (default: all)\n"
           "  --top <n>                   override top_n items per signal (default: 5)\n"
           "  --threshold <k=v>           override a threshold, e.g. hotspot_pct=0.5\n"
           "                              (repeatable)\n"
           "  --claude-projects-dir <p>   override Claude Code projects root\n"
           "                              (~/.claude/projects)\n"
           "  --copilot-dir <p>           override Copilot root (~/.copilot)\n"
           "  --vscode-storage-dir <p>    override VS Code workspaceStorage root\n"
           "  --stdout                    print Markdown report to stdout instead of\n"
           "                              writing to ~/.forge/retros/\n"
           "  --json                      print report or live snapshot as JSON to stdout\n"
           "  --watch                     keep live AI workflow snapshot updated as\n"
           "                              transcripts change\n"
           "  --watch-once                run one watch scan/snapshot update and exit\n"
           "  --live-path <p>             override live snapshot output path\n"
           "\n"
           "tool-call, episode and session records:\n"
           "  --tools                     print one JSON line per tool call in the selected\n"
           "                              sessions (no git, no report); --project/--since/\n"
           "                              --until/--branch/--session/--source and the\n"
           "                              directory overrides select\n"
           "  --episodes                  print one JSON line per extracted claim,\n"
           "                              failure, or user correction in the selected\n"
           "                              sessions (no git, no report)\n"
           "  --sessions                  print one JSON line per session of every\n"
           "                              project (no git, no report; window default:\n"
           "                              all history); --since/--until/--branch/\n"
           "                              --session/--source and the directory overrides\n"
           "                              select\n"
           "  --summary                   with --tools: calls by host/tool, command\n"
           "                              heads, targets, and word pairs searched as\n"
           "                              alternatives;\n"
           "                              with --episodes: counts, top failing targets,\n"
           "                              and cross-session repeated-hypothesis clusters\n"
           "                              (--top, default 15 / 10)\n"
           "  --no-commands               with --tools or --episodes: write command\n"
           "                              text (and --tools patterns) as null\n"
           "  --all-projects              with --tools or --episodes: every project's\n"
           "                              sessions\n"
           "  --evidence-match <substr>   with --episodes: prefer lines matching\n"
           "                              <substr> (case-insensitive, repeatable) when\n"
           "                              extracting tool failure evidence\n"
           "  --evidence-chars <n>        with --episodes: max evidence snippet length\n"
           "                              in bytes (default 220)\n"
           "\n"
           "  Records contain shell command text and search patterns by default, which can\n"
           "  include secrets; use --no-commands before sharing them. Nothing is sent\n"
           "  anywhere. Keys for --tools, always present (null when not applicable): host\n"
           "  (claude | copilot | vscode), sessionId, timestamp, project, projectPath,\n"
           "  tool, isSubagent, isShell, command, head (first of heads), heads, target\n"
           "  (first of targets, resolving script/subcommand targets such as build.sh or\n"
           "  git status), targets, patterns (the pattern argument of a text-search tool,\n"
           "  or of each grep, egrep, fgrep, rg, forge grep, findstr and Select-String in\n"
           "  the command; [] when it searches but none can be read, as from -f FILE or\n"
           "  $PAT), failStreak, exitCode, error (the host's own failure flag: Claude\n"
           "  is_error, Copilot !success; VS Code has none).\n"
           "  Word pairs (--tools --summary): a pattern that is a top-level alternation\n"
           "  (a|b, and a\\|b in a basic-regex grep or a PowerShell command) gives each\n"
           "  alternative that is one word of 3+ ASCII letters once ^ $ \\b and enclosing\n"
           "  parentheses are dropped; every two such words count once per distinct\n"
           "  pattern. Words searched together (class, struct) are evidence for a person\n"
           "  to curate, not synonyms.\n"
           "  Shell tools: Claude Bash and PowerShell, Copilot powershell and bash, VS Code\n"
           "  run_in_terminal. Heads are heuristic: a segment ends at an\n"
           "  unquoted | || && ; & or newline; each head is the segment's first word after\n"
           "  cd/Set-Location/exit segments, NAME=value and PowerShell $/@/[ expressions,\n"
           "  -operators, sudo/env/time/nohup/exec and shell keywords are dropped, without\n"
           "  its directory or .exe (rules: toolkit/README.md).\n"
           "  Example:\n"
           "    forge retro --tools --all-projects --since 30d |\n"
           "      forge table --group-by target --count\n"
           "  Keys for --sessions, always present: host, sessionId, source, project,\n"
           "  projectPath, branch, startedAt, endedAt, durationMs (wall clock), activeMs,\n"
           "  turns; for the main agent inputTokens (all input, the cache read and written\n"
           "  included), cacheReadTokens, cacheWriteTokens, outputTokens; subagentCount\n"
           "  and the same four subagent* counts; usageGap; byDayModel (per UTC day and\n"
           "  model, main agent and subagents: {day, model, the four counts}) or null,\n"
           "  with byDayModelGap saying why; premiumRequests, nanoAiu (Copilot),\n"
           "  copilotCredits (VS Code), costUsd, unknownModelCost (Claude); models (turns\n"
           "  per model); tools ({calls, errors} per tool, subagents included, errors as\n"
           "  --tools error); commands (typed slash commands); skillCommands (those that\n"
           "  loaded a skill; null for VS Code); agents; filesTouched; thinkingBlocks,\n"
           "  nonemptyThinkingBlocks, compactions; skills (spans); subagents. Counts\n"
           "  cover the whole session. A value the host did not record is null, never 0.\n"
           "  The --json report's sessions are the same objects.\n"
           "  Each root may hold its layout at any depth (say, a folder per machine):\n"
           "  Claude <dir>/<session>.jsonl outside subagents/, Copilot\n"
           "  session-state/<id>/events.jsonl, VS Code <dir>/workspace.json beside\n"
           "  chatSessions/; a session found twice is read once, the largest copy.\n"
           "\n"
           "retro correlates git history with Claude Code, Copilot CLI / Agent Host, and VS\n"
           "Code Chat transcripts to report token/credit cost, skill context footprint +\n"
           "active-span cost, and subagent fanout. Exit 0 on success, 2 on argument or\n"
           "runtime error.\n";
}

// --- Data Model ---

struct FileChurn {
    std::string path;
    std::int64_t insertions = 0;
    std::int64_t deletions = 0;
};

struct Commit {
    std::string sha;
    std::string ts;
    std::string author;
    std::string subject;
    bool isMerge = false;
    std::vector<FileChurn> files;
    std::int64_t insertions = 0;
    std::int64_t deletions = 0;
};

struct TokenUsage {
    std::int64_t inputTokens = 0;
    std::int64_t outputTokens = 0;
    std::int64_t cacheReadTokens = 0;
    std::int64_t cacheCreationTokens = 0;
    std::int64_t reasoningTokens = 0;

    std::int64_t totalInputTokens() const
    {
        return inputTokens + cacheReadTokens + cacheCreationTokens;
    }

    std::int64_t totalTokens() const
    {
        return totalInputTokens() + outputTokens;
    }

    void add(const TokenUsage& o)
    {
        inputTokens += o.inputTokens;
        outputTokens += o.outputTokens;
        cacheReadTokens += o.cacheReadTokens;
        cacheCreationTokens += o.cacheCreationTokens;
        reasoningTokens += o.reasoningTokens;
    }
};

// The usage of a Copilot usage object. input counts only the tokens not read from or written to the
// cache, since inputTokens in the log includes both. usage: an object with inputTokens,
// outputTokens, cacheReadTokens, cacheWriteTokens and reasoningTokens, each optional.
TokenUsage usageFromObject(JsonRef usage)
{
    auto field = [&](const char* key) -> std::int64_t {
        JsonRef value = usage.get(key);
        return value ? value->intOr() : 0;
    };
    std::int64_t cacheRead = field("cacheReadTokens");
    std::int64_t cacheWrite = field("cacheWriteTokens");
    return TokenUsage{ std::max<std::int64_t>(0, field("inputTokens") - cacheRead - cacheWrite), field("outputTokens"),
                       cacheRead, cacheWrite, field("reasoningTokens") };
}

// The usage of a Copilot tokenDetails object. tokenDetails: an object whose input, output,
// cache_read and cache_write members each hold a tokenCount. reasoningTokens: tokenDetails has no
// reasoning count, so the caller passes the one from the sibling usage object.
TokenUsage usageFromTokenDetails(JsonRef tokenDetails, std::int64_t reasoningTokens)
{
    auto count = [&](const char* key) -> std::int64_t {
        if (auto sub = tokenDetails.get(key); sub && sub->isObject())
            if (auto tokens = sub->get("tokenCount"))
                return tokens->intOr();
        return 0;
    };
    return TokenUsage{ count("input"), count("output"), count("cache_read"), count("cache_write"), reasoningTokens };
}

struct SkillSpan {
    std::string name;
    std::int64_t contentChars = 0;
    std::int64_t estContextTokens = 0;
    std::int64_t turns = 0;
    std::int64_t toolCalls = 0;
    std::int64_t subagents = 0;
    TokenUsage usage;
    double premiumRequests = 0.0;
    double copilotCredits = 0.0;
    std::int64_t nanoAiu = 0;
    std::optional<std::string> usageGap; // why `usage` is unknown (not zero); unset when recorded
};

struct SubagentRun {
    std::string agentId;
    std::string agentType;
    std::string model;
    int spawnDepth = 1;
    std::int64_t turns = 0;
    std::int64_t toolCalls = 0;
    std::optional<std::int64_t> durationMs;
    TokenUsage usage;
    std::int64_t nanoAiu = 0;
};

// A search pattern as a call gave it (`--tools` patterns). barAlternates: `\|` also separates
// alternatives, as in GNU grep's basic regex; set too for every pattern on a PowerShell command
// line, where the owner counts `a\|b` as meant alternatives although rg and Select-String read a
// literal bar there.
struct SearchPattern {
    std::string text;
    bool barAlternates = false;
};

// One tool call as its host recorded it (`--tools`).
struct ToolCall {
    std::string tool;
    std::string id;        // the host's call id, to pair the call with its result
    std::string timestamp; // ISO-8601; empty when the host wrote none
    bool isSubagent = false;
    bool isShell = false;    // a tool that runs a shell command line
    bool powershell = false; // the command line is PowerShell, not POSIX shell
    std::string command;     // shell tools only
    std::optional<std::int64_t> exitCode;
    std::optional<bool> error; // the host's own failure flag for the call
    // Dedicated text-search tools only (searchToolPatterns): the pattern argument, empty when the
    // call has none. A shell command's patterns come from extractHeadsAndTargets.
    std::optional<std::vector<SearchPattern>> patterns;
};

// One chronological timeline item within a single agent stream, collected only for `--episodes`.
struct TimelineEvent {
    enum class Kind : std::uint8_t { userPrompt,
                                     assistantText,
                                     toolCall };
    std::string ts;
    std::string text;
    std::string tool;
    std::string filePath;
    std::string command;
    std::string resultSnippet;
    std::optional<std::int64_t> exitCode;
    std::optional<bool> error;
    Kind kind = Kind::userPrompt;
    bool isSubagent = false;
    bool isShell = false;
    bool powershell = false;
};

// One compact conversational episode (`--episodes`): a tool failure, user correction, or claim.
struct Episode {
    std::string kind;      // "fail" | "correction" | "claim"
    std::string timestamp;
    std::string status;    // "verified" | "refuted" | "unverified" (claims); "recovered" | "unrecovered" (fail); "" (correction)
    std::string target;    // primary command target or tool name
    std::string command;   // shell command text when applicable
    std::optional<std::int64_t> exitCode;
    std::int64_t streak = 0; // consecutive failures on target in this stream
    bool isSubagent = false;
    std::vector<std::string> files; // recent file paths/basenames in context
    std::string hypothesis;         // preceding assistant sentence/reasoning
    std::string text;               // claim sentence or user correction text
    std::string evidence;           // error/result snippet
};

struct SessionFacts {
    std::string sessionId;
    std::string projectPath; // the directory the host tied the session to
    std::vector<ToolCall> toolCalls;
    std::vector<Episode> episodes;
    std::string startedAt;
    std::string endedAt;
    std::string branch;
    std::int64_t turns = 0;
    std::map<std::string, std::int64_t> toolCounts;
    std::map<std::string, std::int64_t> filesTouched;
    std::int64_t outputTokens = 0;
    std::optional<std::int64_t> durationMs; // wall clock, first event to last
    std::optional<std::int64_t> activeMs;   // summed per-prompt agent time; excludes idle gaps
    std::int64_t thinkingBlocks = 0;
    std::int64_t nonemptyThinkingBlocks = 0;
    std::map<std::string, std::int64_t> models;
    std::map<std::string, std::int64_t> skills;
    std::map<std::string, std::int64_t> agents;
    std::map<std::string, std::int64_t> commands;
    std::map<std::string, std::int64_t> skillCommands; // skills the user typed as a slash command
    std::string source = "claude-code";
    TokenUsage usage;
    TokenUsage subagentUsage;
    // usage + subagentUsage by (UTC day `YYYY-MM-DD`, model), "" where the host wrote none; emptied
    // with dayModelGap set when the host's per-request counts do not add up to those totals.
    std::map<std::pair<std::string, std::string>, TokenUsage> dayModelUsage;
    std::optional<std::string> dayModelGap;
    double premiumRequests = 0.0;
    double copilotCredits = 0.0;
    std::int64_t nanoAiu = 0;
    std::optional<std::string> usageGap; // why `usage` is unknown (not zero); unset when recorded
    std::optional<double> costUsd;       // Claude Code: last cumulative cost-state totalCostUSD
    bool unknownModelCost = false;       // that cost-state had hasUnknownModelCost
    std::int64_t compactions = 0;
    std::vector<SkillSpan> skillSpans;
    std::vector<SubagentRun> subagentRuns;
};

struct Signal {
    std::string kind;
    std::string severity;
    std::string title;
};

struct Thresholds {
    double hotspotPct = 0.30;
    double reworkRatio = 0.25;
    std::int64_t longSessionTurns = 60;
    std::int64_t longSessionMs = 2LL * 60 * 60 * 1000;
    std::size_t topN = 5;
    std::size_t reusableMinSessions = 3;
    double thinkingEmptyRatio = 0.50;
    double subagentTokenShare = 0.50;
    std::size_t highSubagentCount = 10;
};

struct RetroReport {
    std::string project;
    std::string unit;
    std::string since;
    std::string until;
    std::vector<Commit> commits;
    std::vector<SessionFacts> sessions;
    std::vector<Signal> signals;
    std::string generatedAt;
};

// --- String / Path / Time Helpers ---

fs::path fromUtf8(std::string_view s)
{
    return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string toUtf8(const fs::path& p)
{
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::int64_t utf8CodePointCount(std::string_view s)
{
    std::int64_t count = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80)
            ++count;
    return count;
}

std::string envVar(const char* name)
{
#ifdef _WIN32
    std::wstring wname = utf8ToUtf16(name);
    DWORD n = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
    if (n == 0)
        return {};
    std::wstring val(n - 1, L'\0');
    GetEnvironmentVariableW(wname.c_str(), val.data(), n);
    return utf16ToUtf8(val);
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

fs::path homeDir()
{
#ifdef _WIN32
    std::string up = envVar("USERPROFILE");
    if (!up.empty())
        return fromUtf8(up);
#endif
    std::string h = envVar("HOME");
    return h.empty() ? fs::current_path() : fromUtf8(h);
}

std::string encodedCwd(std::string_view projectPath)
{
    std::string out;
    out.reserve(projectPath.size());
    for (unsigned char c : projectPath) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            out.push_back(static_cast<char>(c));
        else
            out.push_back('-');
    }
    return out;
}

std::string normPathCompare(std::string_view p)
{
    std::string s = slashes(std::string(p));
    while (s.size() > 1 && s.back() == '/')
        s.pop_back();
    if (s.size() >= 3 && s[0] == '/' && s[2] == ':')
        s.erase(0, 1);
#ifdef _WIN32
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
#endif
    return s;
}

std::string uriToPath(std::string_view uri)
{
    std::string_view prefix = "file://";
    if (!uri.starts_with(prefix))
        return std::string(uri);
    std::string_view rest = uri.substr(prefix.size());
    std::string decoded;
    for (std::size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == '%' && i + 2 < rest.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = hex(rest[i + 1]);
            int lo = hex(rest[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(rest[i]);
    }
    while (decoded.size() >= 2 && decoded[0] == '/' && decoded[1] == '/')
        decoded.erase(0, 1);
    if (decoded.size() >= 3 && decoded[0] == '/' && decoded[2] == ':')
        decoded.erase(0, 1);
    return decoded;
}

std::string basenameOf(std::string_view p)
{
    std::string s(p);
    while (!s.empty() && (s.back() == '/' || s.back() == '\\'))
        s.pop_back();
    auto pos = s.find_last_of("/\\");
    return pos == std::string::npos ? s : s.substr(pos + 1);
}

// Parse ISO-8601 timestamp ("YYYY-MM-DDTHH:MM:SS[.fff][Z|+HH:MM]") to epoch milliseconds.
std::optional<std::int64_t> parseIsoMs(std::string_view s)
{
    if (s.size() < 10)
        return std::nullopt;
    auto num = [&](std::size_t off, std::size_t len, int& out) -> bool {
        if (off + len > s.size())
            return false;
        auto [p, ec] = std::from_chars(s.data() + off, s.data() + off + len, out);
        return ec == std::errc() && p == s.data() + off + len;
    };
    int year = 0, mon = 0, day = 0, hr = 0, min = 0, sec = 0;
    if (!num(0, 4, year) || s[4] != '-' || !num(5, 2, mon) || s[7] != '-' || !num(8, 2, day))
        return std::nullopt;
    std::size_t pos = 10;
    if (pos < s.size() && (s[pos] == 'T' || s[pos] == ' ')) {
        ++pos;
        if (!num(pos, 2, hr) || pos + 2 >= s.size() || s[pos + 2] != ':' ||
            !num(pos + 3, 2, min) || pos + 5 >= s.size() || s[pos + 5] != ':' ||
            !num(pos + 6, 2, sec))
            return std::nullopt;
        pos += 8;
    }
    int ms = 0;
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        int scale = 100;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            if (scale > 0) {
                ms += (s[pos] - '0') * scale;
                scale /= 10;
            }
            ++pos;
        }
    }
    int tzOffsetSec = 0;
    if (pos < s.size()) {
        if (s[pos] == 'Z' || s[pos] == 'z') {
            tzOffsetSec = 0;
        } else if ((s[pos] == '+' || s[pos] == '-') && pos + 3 <= s.size()) {
            int sign = (s[pos] == '-') ? -1 : 1;
            int tzH = 0, tzM = 0;
            if (!num(pos + 1, 2, tzH))
                return std::nullopt;
            if (pos + 6 <= s.size() && s[pos + 3] == ':')
                num(pos + 4, 2, tzM);
            else if (pos + 5 <= s.size())
                num(pos + 3, 2, tzM);
            tzOffsetSec = sign * (tzH * 3600 + tzM * 60);
        }
    }
    // Civil-from-days / days-from-civil calendar calculation
    int y = year - (mon <= 2 ? 1 : 0);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = static_cast<unsigned>(y - era * 400);
    unsigned doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    std::int64_t days = static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
    std::int64_t epochSec = days * 86400 + hr * 3600 + min * 60 + sec - tzOffsetSec;
    return epochSec * 1000 + ms;
}

std::optional<std::int64_t> spanMs(std::string_view started, std::string_view ended)
{
    auto a = parseIsoMs(started);
    auto b = parseIsoMs(ended);
    if (!a || !b || *b < *a)
        return std::nullopt;
    return *b - *a;
}

// Agent working time: for each user prompt, the span from the prompt to the last agent event before
// the next prompt, summed. Wall clock (first to last event) also counts the time a session sat open
// between prompts; measured on Copilot session a034f209 it was 7361 min for 62 s of work, because
// session.shutdown landed five days after the last turn.
// marks: (ISO timestamp, isPrompt) in event order; a non-prompt mark must be agent work (assistant
// output, tool completion), never a bookkeeping event. Returns nullopt when no timestamp parses.
std::optional<std::int64_t> activeMsOf(const std::vector<std::pair<std::string, bool>>& marks)
{
    std::int64_t total = 0;
    std::optional<std::int64_t> start, end;
    bool seen = false;
    for (const auto& [ts, isPrompt] : marks) {
        auto t = parseIsoMs(ts);
        if (!t)
            continue;
        seen = true;
        if (isPrompt) {
            if (start)
                total += *end - *start;
            start = end = t;
        } else if (!start) {
            start = end = t;
        } else if (*t > *end) {
            end = t;
        }
    }
    if (start)
        total += *end - *start;
    return seen ? std::optional<std::int64_t>(total) : std::nullopt;
}

std::string msToIso(std::int64_t epochMs)
{
    std::time_t sec = static_cast<std::time_t>(epochMs / 1000);
    int ms = static_cast<int>(epochMs % 1000);
    if (ms < 0) {
        ms += 1000;
        --sec;
    }
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &sec);
#else
    gmtime_r(&sec, &tm);
#endif
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
    return buf;
}

// A window bound as an ISO timestamp: a date gains T00:00:00, "<n>d" is n days before now, and any
// other value is used as given.
std::string normalizeWindowDate(std::string_view val)
{
    if (val.size() >= 2 && val.back() == 'd') {
        std::int64_t days = 0;
        auto [p, ec] = std::from_chars(val.data(), val.data() + val.size() - 1, days);
        if (ec == std::errc() && p == val.data() + val.size() - 1) {
            auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
            return msToIso(now - days * 86400000);
        }
    }
    if (val.size() == 10 && val[4] == '-' && val[7] == '-') {
        bool digits = true;
        for (std::size_t i : { 0u, 1u, 2u, 3u, 5u, 6u, 8u, 9u })
            if (val[i] < '0' || val[i] > '9')
                digits = false;
        if (digits)
            return std::string(val) + "T00:00:00";
    }
    return std::string(val);
}

std::string defaultSinceDate()
{
    auto now = std::chrono::system_clock::now() - std::chrono::hours(24 * 7);
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT00:00:00",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

std::string nowGeneratedStamp()
{
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

bool withinSpan(std::string_view commitTs, std::string_view started, std::string_view ended)
{
    auto c = parseIsoMs(commitTs);
    auto a = parseIsoMs(started);
    auto b = parseIsoMs(ended);
    return c && a && b && *a <= *c && *c <= *b;
}

// --- Command Segment & Episode Helpers ---

struct CommandSegments {
    std::vector<std::string> heads;
    std::vector<std::string> targets;
    // Set when a segment runs a search command (searchPatternsOf): every such command's patterns in
    // order, empty when none could be read.
    std::optional<std::vector<SearchPattern>> patterns;
};

// What the word splitter's unquoting hides about a word. computed: the shell builds part of it
// ($name, ${ }, $( ), `...`, PowerShell @( ), @{ }, @name, a ( ) expression or a here-string), so
// its text is not what the program receives. redirect: it holds an unquoted < or >. commas: the
// offsets of its unquoted commas (PowerShell array separators). closers: the offsets of its
// unquoted ) and }, which close a subshell, expression or block rather than belong to the word.
struct WordMarks {
    bool computed = false;
    bool redirect = false;
    std::vector<std::size_t> commas;
    std::vector<std::size_t> closers;
};

// How many words a redirection takes: 1 for one that carries its target (2>/dev/null, >out, 2>&1,
// 2>$null), 2 for a bare operator (>, 2>>, &>, <<<) whose target is the next word, 0 for a word
// that is no redirection.
std::size_t redirectionWords(std::string_view word, const WordMarks& marks)
{
    if (!marks.redirect)
        return 0;
    std::size_t i = word.find_first_not_of("0123456789*&");
    if (i == std::string_view::npos || (word[i] != '<' && word[i] != '>'))
        return 0;
    return word.find_first_not_of("<>", i) == std::string_view::npos ? 2 : 1;
}

// The patterns of the search command a pipeline segment runs, or nullopt when it runs none of grep,
// egrep, fgrep, rg, forge grep, findstr, Select-String and its alias sls. Empty when the command
// searches but no pattern can be read: patterns from a file (-f, --file, /G:), a word the shell
// computes at or before the pattern, a Select-String parameter that is unknown or ambiguous, or no
// pattern at all. head: the segment's program as extractHeadsAndTargets cleans it; words, marks:
// the segment's words; first: the index of the first word after the head; powershell: PowerShell
// syntax.
std::optional<std::vector<SearchPattern>> searchPatternsOf(std::string_view head, const std::vector<std::string>& words,
                                                           const std::vector<WordMarks>& marks, std::size_t first,
                                                           bool powershell)
{
    std::string tool = lowered(head);
    if (tool == "forge") {
        if (first >= words.size() || words[first] != "grep")
            return std::nullopt;
        tool = "forge grep";
        ++first;
    }
    // Options that take a value, so that value is never read as the pattern: from GNU grep 3.x
    // `grep --help`, `rg --help` of `rg` 14.1 (its -E is --encoding) and `forge grep --help`. Long
    // options are matched whole (abbreviations such as `--incl` are not), a value attached with =
    // or after a short option in its cluster (-A3, -epat) included.
    static const std::set<std::string, std::less<>> grepLong = {
        "--regexp", "--file", "--max-count", "--label", "--binary-files", "--directories", "--devices", "--include",
        "--exclude", "--exclude-from", "--exclude-dir", "--before-context", "--after-context", "--context",
        "--group-separator"
    };
    static const std::set<std::string, std::less<>> rgLong = {
        "--regexp", "--file", "--pre", "--pre-glob", "--dfa-size-limit", "--encoding", "--engine", "--max-count",
        "--regex-size-limit", "--threads", "--glob", "--iglob", "--ignore-file", "--max-depth", "--max-filesize",
        "--type", "--type-not", "--type-add", "--type-clear", "--after-context", "--before-context", "--color",
        "--colors", "--context", "--context-separator", "--field-context-separator", "--field-match-separator",
        "--hostname-bin", "--hyperlink-format", "--max-columns", "--path-separator", "--replace", "--sort", "--sortr",
        "--generate"
    };
    // `--limit` and `--threads` are the names `--top` and `--jobs` had; transcripts hold both.
    static const std::set<std::string, std::less<>> forgeLong = {
        "--glob", "--type", "--context", "--top", "--limit", "--max-per-file", "--jobs", "--threads", "--replace",
        "--when", "--unless", "--when-file", "--unless-file", "--lines"
    };
    std::vector<std::pair<std::size_t, std::string>> found; // (word index, pattern)
    std::optional<std::size_t> positional;                   // the first word that is no option
    std::optional<std::size_t> firstComputed;
    bool fromFile = false;
    bool basic = false; // GNU grep's basic regex, where \| is alternation
    // Word k without the unquoted ) and } that end it, which close a subshell, expression or block
    // around the command, as in (cd x && grep a) or (Get-Content f | sls a).
    auto text = [&](std::size_t k) {
        std::string_view w = words[k];
        const auto& closers = marks[k].closers;
        while (!w.empty() && std::find(closers.begin(), closers.end(), w.size() - 1) != closers.end())
            w.remove_suffix(1);
        return w;
    };
    auto positionalPattern = [&] {
        if (found.empty() && !fromFile && positional)
            found.emplace_back(*positional, text(*positional));
    };

    if (tool == "grep" || tool == "egrep" || tool == "fgrep" || tool == "rg" || tool == "forge grep") {
        const bool rg = tool == "rg";
        const bool forge = tool == "forge grep";
        const std::string_view shortValues = rg ? "efEmjgdtTABCMr" : forge ? "eABCmj"
                                                                           : "efmdDABC";
        const auto& longValues = rg ? rgLong : forge ? forgeLong
                                                     : grepLong;
        basic = tool == "grep";
        bool optionsDone = false;
        for (std::size_t k = first; k < words.size(); ++k) {
            std::string_view w = text(k);
            if (std::size_t skip = redirectionWords(w, marks[k])) {
                k += skip - 1;
                continue;
            }
            if (marks[k].computed && !firstComputed)
                firstComputed = k;
            if (optionsDone || w.size() < 2 || w[0] != '-') {
                if (!positional)
                    positional = k;
            } else if (w == "--") {
                optionsDone = true;
            } else if (w.starts_with("--")) {
                std::size_t eq = w.find('=');
                std::string_view name = w.substr(0, eq);
                bool next = eq == std::string_view::npos && longValues.count(name) && k + 1 < words.size();
                if (name == "--regexp" && (next || eq != std::string_view::npos))
                    found.emplace_back(next ? k + 1 : k, next ? text(k + 1) : w.substr(eq + 1));
                fromFile = fromFile || name == "--file";
                basic = basic && name != "--extended-regexp" && name != "--perl-regexp" && name != "--fixed-strings";
                k += next ? 1 : 0;
            } else {
                for (std::size_t j = 1; j < w.size(); ++j) {
                    if (shortValues.find(w[j]) == std::string_view::npos) {
                        basic = basic && w[j] != 'E' && w[j] != 'P' && w[j] != 'F';
                        continue;
                    }
                    std::size_t at = j + 1 < w.size() ? k : k + 1;
                    if (w[j] == 'e' && at < words.size())
                        found.emplace_back(at, at == k ? w.substr(j + 1) : text(at));
                    fromFile = fromFile || w[j] == 'f';
                    k = at;
                    break;
                }
            }
        }
        positionalPattern();
    } else if (tool == "findstr") {
        // Options start with / (or -) and carry their value after a colon: /C:string is a search
        // string, /G:file reads them from a file, and without /C: the first other word is the
        // pattern (its spaces separate alternatives).
        for (std::size_t k = first; k < words.size(); ++k) {
            std::string_view w = text(k);
            if (std::size_t skip = redirectionWords(w, marks[k])) {
                k += skip - 1;
                continue;
            }
            if (marks[k].computed && !firstComputed)
                firstComputed = k;
            if (w.size() >= 2 && (w[0] == '/' || w[0] == '-')) {
                std::string option = lowered(w.substr(1, 2));
                if (option == "c:")
                    found.emplace_back(k, w.substr(3));
                fromFile = fromFile || option == "g:";
            } else if (!positional) {
                positional = k;
            }
        }
        positionalPattern();
    } else if (tool == "select-string" || tool == "sls") {
        // Parameters of PowerShell 7.4's Select-String and the common parameters, with their
        // aliases; a name may be any prefix that picks out one of them. Pattern is position 0.
        struct Parameter {
            std::string_view name;
            bool takesValue;
        };
        static const Parameter parameters[] = {
            { "pattern", true }, { "path", true }, { "literalpath", true }, { "pspath", true }, { "lp", true }, { "inputobject", true }, { "include", true }, { "exclude", true }, { "encoding", true }, { "context", true }, { "culture", true }, { "simplematch", false }, { "casesensitive", false }, { "quiet", false }, { "list", false }, { "noemphasis", false }, { "notmatch", false }, { "allmatches", false }, { "raw", false }, { "erroraction", true }, { "ea", true }, { "errorvariable", true }, { "ev", true }, { "informationaction", true }, { "infa", true }, { "informationvariable", true }, { "iv", true }, { "outvariable", true }, { "ov", true }, { "outbuffer", true }, { "ob", true }, { "pipelinevariable", true }, { "pv", true }, { "progressaction", true }, { "proga", true }, { "warningaction", true }, { "wa", true }, { "warningvariable", true }, { "wv", true }, { "verbose", false }, { "vb", false }, { "debug", false }, { "db", false }
        };
        auto resolve = [](std::string_view name) -> const Parameter* {
            const Parameter* hit = nullptr;
            int prefixed = 0;
            for (const Parameter& p : parameters) {
                if (p.name == name)
                    return &p;
                if (p.name.starts_with(name)) {
                    hit = &p;
                    ++prefixed;
                }
            }
            return prefixed == 1 ? hit : nullptr;
        };
        // The elements of the array argument at word k from byte offset on: an unquoted comma
        // separates them, and one that ends a word continues the array into the next word. k ends
        // at the last word read.
        auto elements = [&](std::size_t& k, std::size_t offset) {
            std::vector<std::pair<std::size_t, std::string>> out;
            for (;;) {
                std::string_view w = text(k);
                std::size_t start = offset;
                for (std::size_t comma : marks[k].commas)
                    if (comma >= offset && comma < w.size()) {
                        out.emplace_back(k, w.substr(start, comma - start));
                        start = comma + 1;
                    }
                if (start == w.size() && start > offset && k + 1 < words.size()) {
                    ++k;
                    offset = 0;
                    continue;
                }
                out.emplace_back(k, w.substr(start));
                return out;
            }
        };
        bool named = false;
        std::vector<std::pair<std::size_t, std::string>> firstPositional;
        for (std::size_t k = first; k < words.size(); ++k) {
            std::string_view w = text(k);
            if (std::size_t skip = redirectionWords(w, marks[k])) {
                k += skip - 1;
                continue;
            }
            if (w.starts_with('@') && marks[k].computed)
                return std::vector<SearchPattern>{}; // splatted parameters
            bool parameter = w.size() >= 2 && w[0] == '-' && ((w[1] >= 'a' && w[1] <= 'z') || (w[1] >= 'A' && w[1] <= 'Z'));
            if (!parameter) {
                auto values = elements(k, 0);
                if (!positional) {
                    positional = values.front().first;
                    firstPositional = std::move(values);
                }
                continue;
            }
            std::size_t colon = w.find(':');
            const Parameter* p = resolve(lowered(w.substr(1, colon == std::string_view::npos ? std::string_view::npos : colon - 1)));
            if (!p)
                return std::vector<SearchPattern>{};
            if (!p->takesValue)
                continue;
            if (colon == std::string_view::npos && ++k >= words.size())
                return std::vector<SearchPattern>{};
            auto values = elements(k, colon == std::string_view::npos ? 0 : colon + 1);
            if (p->name == "pattern") {
                named = true;
                found.insert(found.end(), values.begin(), values.end());
            }
        }
        if (!named)
            found = std::move(firstPositional);
        for (const auto& [k, text] : found)
            if (marks[k].computed)
                return std::vector<SearchPattern>{};
    } else {
        return std::nullopt;
    }

    std::size_t last = 0;
    for (const auto& [k, text] : found)
        last = std::max(last, k);
    if (firstComputed && *firstComputed <= last)
        return std::vector<SearchPattern>{};
    std::vector<SearchPattern> out;
    for (auto& [k, text] : found)
        out.push_back({ std::move(text), powershell || basic });
    return out;
}

// The program each segment of a shell command line starts, in order, together with its resolved
// script or subcommand target and the patterns of its search commands: a heuristic word splitter,
// not a shell parser, so counts are directional. Rules:
// - Segments end at an unquoted |, ||, &&, ;, a newline, or a & that is not a redirection or
//   PowerShell's leading call operator. Quotes ('...', "..."), escapes (\ in POSIX, ` in
//   PowerShell), $( ... ), PowerShell @( ... ) and @{ ... }, and POSIX `...` keep their contents
//   in one word, so quoted pipes do not split. POSIX here-document bodies and PowerShell
//   here-strings are skipped; # starts a comment.
// - In each segment, leading ( and { are dropped and these words are skipped: NAME=value
//   assignments (POSIX), words starting with - (PowerShell operators such as -not), the wrappers
//   sudo, env, nice (with their -options), time, nohup, exec, command and builtin, and the
//   keywords !, if, elif, elseif, then, else, do, while, until, switch, try, catch and finally,
//   also when glued to a ( or { as in if($x).
// - A segment whose first remaining word starts with $, @ or [ in PowerShell (an assignment,
//   literal or .NET expression) has no head, nor one that changes directory (cd, pushd, popd,
//   chdir, Set-Location, sl), opens or closes a loop (for, foreach, done, fi, esac, case), or is
//   control flow or a definition (exit, return, break, continue, throw, function, export).
// - The head is that word without trailing ) or }, directories, or a .exe suffix (any case).
// - The target resolves script runners (bash/sh/pwsh/python/node/uv/...) to their script or
//   module name (build.sh, pytest) and subcommand runners (git/forge/npm/cargo/...) to "<head>
//   <sub>"; other commands use their head.
// - A segment whose head is a search command adds its patterns (searchPatternsOf), read from the
//   words as the program receives them, with WordMarks for what unquoting hides; so do the search
//   commands inside its $( ), PowerShell @( ) and POSIX `...`, before it. Heads and targets do not
//   look inside those.
// command: the command line. powershell: PowerShell syntax rather than POSIX shell.
CommandSegments extractHeadsAndTargets(std::string_view command, bool powershell)
{
    std::vector<std::vector<std::string>> segments(1);
    std::vector<std::vector<WordMarks>> marks(1); // the marks of each segment's words
    // Each segment's patterns from search commands inside its $( ), @( ) and `...`.
    std::vector<std::optional<std::vector<SearchPattern>>> inside(1);
    std::string word;
    WordMarks mark;
    bool inWord = false; // true once a word has started, even an empty quoted one
    std::vector<std::string> heredocs;
    const std::size_t n = command.size();
    auto endWord = [&] {
        if (inWord) {
            segments.back().push_back(std::move(word));
            marks.back().push_back(std::move(mark));
        }
        word.clear();
        mark = {};
        inWord = false;
    };
    auto endSegment = [&] {
        endWord();
        if (!segments.back().empty()) {
            segments.emplace_back();
            marks.emplace_back();
            inside.emplace_back();
        }
    };
    // Adds the patterns of the search commands in a substitution's body to the current segment.
    auto searchInside = [&](std::string_view body) {
        if (auto found = extractHeadsAndTargets(body, powershell).patterns) {
            if (!inside.back())
                inside.back().emplace();
            std::move(found->begin(), found->end(), std::back_inserter(*inside.back()));
        }
    };
    auto lineEnd = [&](std::size_t from) { return std::min(command.find('\n', from), n); };
    // Whether the $ at i expands ($name, ${, $(, $1, $?, ...) rather than stand for itself, as the
    // regex anchor in "a$|b" does.
    auto expands = [&](std::size_t i) {
        char next = i + 1 < n ? command[i + 1] : '\0';
        return (next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || (next >= '0' && next <= '9') ||
               (next != '\0' && std::string_view("_{(?!#*@$").find(next) != std::string_view::npos);
    };
    const char escape = powershell ? '`' : '\\';
    std::size_t i = 0;
    while (i < n) {
        char c = command[i];
        if (c == ' ' || c == '\t' || c == '\r') {
            endWord();
            ++i;
        } else if (c == '\n') {
            endSegment();
            ++i;
            for (const auto& delimiter : heredocs) {
                while (i < n) {
                    std::size_t end = lineEnd(i);
                    std::string_view line = trim(command.substr(i, end - i));
                    i = std::min(end + 1, n);
                    if (line == delimiter)
                        break;
                }
            }
            heredocs.clear();
        } else if (c == '#' && !inWord) {
            i = lineEnd(i);
        } else if (c == '\'') {
            inWord = true;
            for (++i; i < n; ++i) {
                if (command[i] == '\'') {
                    if (powershell && i + 1 < n && command[i + 1] == '\'') {
                        word += '\'';
                        ++i;
                        continue;
                    }
                    ++i;
                    break;
                }
                word += command[i];
            }
        } else if (c == '"') {
            inWord = true;
            for (++i; i < n && command[i] != '"'; ++i) {
                // POSIX keeps a backslash before anything but $ ` " \ and newline.
                if (command[i] == escape && i + 1 < n &&
                    (powershell || std::string_view("$`\"\\\n").find(command[i + 1]) != std::string_view::npos))
                    ++i;
                else if (command[i] == '$' && expands(i))
                    mark.computed = true;
                word += command[i];
            }
            ++i;
        } else if (c == escape) {
            if (i + 1 < n && command[i + 1] != '\n') {
                word += command[i + 1];
                inWord = true;
            }
            i += 2;
        } else if (i + 1 < n && ((c == '$' && command[i + 1] == '(') ||
                                 (powershell && c == '@' && (command[i + 1] == '(' || command[i + 1] == '{')))) {
            // $( ), and PowerShell's @( ) and @{ } literals, whose ; separate elements, not
            // commands.
            char open = command[i + 1];
            char close = open == '(' ? ')' : '}';
            inWord = true;
            mark.computed = true;
            word += command.substr(i, 2);
            i += 2;
            const std::size_t body = i;
            int depth = 1;
            for (; i < n && depth > 0; ++i) {
                depth += command[i] == open ? 1 : command[i] == close ? -1
                                                                      : 0;
                word += command[i];
            }
            if (open == '(')
                searchInside(command.substr(body, (depth == 0 ? i - 1 : n) - body));
        } else if (c == '`') { // POSIX command substitution (PowerShell's ` is the escape above)
            std::size_t end = std::min(command.find('`', i + 1), n);
            word.append(command.substr(i, end + 1 - i));
            inWord = true;
            mark.computed = true;
            searchInside(command.substr(i + 1, end - i - 1));
            i = end + 1;
        } else if (powershell && c == '@' && !inWord && i + 1 < n && (command[i + 1] == '\'' || command[i + 1] == '"')) {
            std::string close = std::string("\n") + command[i + 1] + "@";
            std::size_t end = command.find(close, i + 2);
            i = end == std::string_view::npos ? n : end + close.size();
            word += '@';
            inWord = true;
            mark.computed = true;
        } else if (c == '|') {
            endSegment();
            i += (i + 1 < n && (command[i + 1] == '|' || command[i + 1] == '&')) ? 2 : 1;
        } else if (c == ';') {
            endSegment();
            ++i;
        } else if (c == '&') {
            if (i + 1 < n && command[i + 1] == '&') {
                endSegment();
                i += 2;
            } else if ((i + 1 < n && command[i + 1] == '>') || (!word.empty() && (word.back() == '>' || word.back() == '<'))) {
                word += c; // &> and 2>&1 are redirections
                inWord = true;
                mark.redirect = true;
                ++i;
            } else {
                if (inWord || !segments.back().empty())
                    endSegment(); // POSIX background; a leading & is PowerShell's call operator
                ++i;
            }
        } else if (!powershell && c == '<' && i + 1 < n && command[i + 1] == '<') {
            if (i + 2 < n && command[i + 2] == '<') { // here-string: its word is an argument
                word += "<<<";
                inWord = true;
                mark.redirect = true;
                i += 3;
                continue;
            }
            endWord();
            i += 2;
            if (i < n && command[i] == '-')
                ++i;
            while (i < n && (command[i] == ' ' || command[i] == '\t'))
                ++i;
            std::string delimiter;
            for (; i < n && std::string_view(" \t\r\n;|&<>()").find(command[i]) == std::string_view::npos; ++i)
                if (command[i] != '\'' && command[i] != '"' && command[i] != '\\')
                    delimiter += command[i];
            if (!delimiter.empty())
                heredocs.push_back(std::move(delimiter));
        } else {
            if (c == '<' || c == '>')
                mark.redirect = true;
            else if (c == '$' && expands(i))
                mark.computed = true;
            else if (powershell && (c == '(' || c == '@') && !inWord)
                mark.computed = true; // an expression, or a splatted @name
            else if (powershell && c == ',')
                mark.commas.push_back(word.size());
            else if (c == ')' || c == '}')
                mark.closers.push_back(word.size());
            word += c;
            inWord = true;
            ++i;
        }
    }
    endWord();

    auto lower = [](std::string_view s) {
        std::string out(s);
        for (char& ch : out)
            if (ch >= 'A' && ch <= 'Z')
                ch = static_cast<char>(ch - 'A' + 'a');
        return out;
    };
    auto cleanWord = [&](std::string_view w) {
        while (!w.empty() && (w.back() == ')' || w.back() == '}'))
            w.remove_suffix(1);
        if (auto slash = w.find_last_of("/\\"); slash != std::string_view::npos)
            w.remove_prefix(slash + 1);
        if (w.size() > 4 && lower(w.substr(w.size() - 4)) == ".exe")
            w.remove_suffix(4);
        return w;
    };
    static const std::set<std::string, std::less<>> skipped = {
        "sudo", "env", "nice", "time", "nohup", "exec", "command", "builtin", "!", "if", "elif", "elseif",
        "then", "else", "do", "while", "until", "switch", "try", "catch", "finally"
    };
    static const std::set<std::string, std::less<>> noHead = {
        "cd", "pushd", "popd", "chdir", "set-location", "sl", "for", "foreach", "done", "fi", "esac", "case",
        "exit", "return", "break", "continue", "throw", "function", "export"
    };
    static const std::set<std::string, std::less<>> scriptRunners = {
        "bash", "sh", "zsh", "dash", "ash", "ksh", "pwsh", "powershell", "cmd",
        "python", "python3", "py", "node", "deno", "bun", "ruby", "perl", "uv", "npx", "tsx"
    };
    static const std::set<std::string, std::less<>> subcmdRunners = {
        "git", "forge", "npm", "pnpm", "yarn", "cargo", "go", "dotnet", "gh", "docker", "kubectl", "pip", "pip3"
    };

    auto resolveTarget = [&](std::string_view head, const std::vector<std::string>& words, std::size_t headIdx) -> std::string {
        std::string curHead(head);
        std::string h = lower(curHead);
        std::size_t k = headIdx + 1;

        if (scriptRunners.count(h)) {
            for (int hop = 0; hop < 2 && scriptRunners.count(h); ++hop) {
                bool resolved = false;
                for (; k < words.size(); ++k) {
                    std::string_view w = words[k];
                    if (w.empty())
                        continue;
                    std::string lw = lower(w);
                    if (h == "uv" && (lw == "run" || lw == "tool"))
                        continue;
                    if (h == "bash" || h == "sh" || h == "zsh" || h == "dash" || h == "ash" || h == "ksh") {
                        if (w == "--")
                            continue;
                        if (w.starts_with('-')) {
                            if (!w.starts_with("--") && w.find('c') != std::string_view::npos)
                                return curHead; // inline -c / -lc script
                            if (!w.starts_with("--") && w.back() == 'o' && k + 1 < words.size())
                                ++k; // e.g. `-o pipefail`
                            continue;
                        }
                    } else if (h == "pwsh" || h == "powershell") {
                        if (w.starts_with('-')) {
                            if (lw == "-c" || lw == "-command" || lw == "-encodedcommand" || lw == "-enc")
                                return curHead;
                            if ((lw == "-executionpolicy" || lw == "-ep") && k + 1 < words.size())
                                ++k;
                            continue; // -NoProfile, -File, etc.
                        }
                    } else if (h == "cmd") {
                        if (lw == "/c" || lw == "/k")
                            continue;
                        if (w.starts_with('/'))
                            continue;
                    } else if (h == "python" || h == "python3" || h == "py") {
                        if (w.starts_with('-')) {
                            if (lw == "-c")
                                return curHead;
                            if (lw == "-m" && k + 1 < words.size()) {
                                std::string_view mod = cleanWord(words[k + 1]);
                                return mod.empty() ? curHead : std::string(mod);
                            }
                            continue;
                        }
                    } else {
                        if (w.starts_with('-')) {
                            if (lw == "-e" || lw == "--eval" || lw == "-p")
                                return curHead;
                            continue;
                        }
                    }
                    if (std::string_view("$@[({").find(w.front()) != std::string_view::npos)
                        return curHead;
                    if (w.find_first_of("\r\n;") != std::string_view::npos)
                        return curHead;
                    std::string_view cleaned = cleanWord(w);
                    if (cleaned.empty() || cleaned.size() > 64 || cleaned.find_first_of(" \t<>(){}") != std::string_view::npos)
                        return curHead;
                    std::string lc = lower(cleaned);
                    if ((h == "uv" || h == "npx") && scriptRunners.count(lc)) {
                        curHead = std::string(cleaned);
                        h = lc;
                        ++k;
                        resolved = true;
                        break;
                    }
                    return std::string(cleaned);
                }
                if (!resolved)
                    return curHead;
            }
            return curHead;
        }

        if (subcmdRunners.count(h)) {
            for (; k < words.size(); ++k) {
                std::string_view w = words[k];
                if (w.empty())
                    continue;
                if (w.starts_with('-')) {
                    std::string lw = lower(w);
                    if (h == "git" && (w == "-C" || lw == "-c" || lw == "--git-dir" || lw == "--work-tree") && k + 1 < words.size())
                        ++k;
                    continue;
                }
                while (!w.empty() && (w.back() == ')' || w.back() == '}'))
                    w.remove_suffix(1);
                if (w.empty())
                    continue;
                unsigned char c0 = static_cast<unsigned char>(w.front());
                if (((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z')) &&
                    w.find_first_of("/\\") == std::string_view::npos)
                    return curHead + " " + std::string(w);
                break;
            }
        }
        return curHead;
    };

    CommandSegments out;
    auto addPatterns = [&](std::vector<SearchPattern>& found) {
        if (!out.patterns)
            out.patterns.emplace();
        std::move(found.begin(), found.end(), std::back_inserter(*out.patterns));
    };
    for (std::size_t s = 0; s < segments.size(); ++s) {
        if (inside[s])
            addPatterns(*inside[s]);
        const std::vector<std::string>& words = segments[s];
        std::string_view head;
        std::size_t headIdx = 0;
        for (std::size_t k = 0; k < words.size(); ++k) {
            std::string_view w = words[k];
            // A keyword glued to its condition or block, as in if( or foreach(.
            if (auto glue = w.find_first_of("({"); glue != std::string_view::npos && glue > 0) {
                std::string keyword = lower(w.substr(0, glue));
                if (noHead.count(keyword)) {
                    head = w.substr(0, glue);
                    headIdx = k;
                    break;
                }
                if (skipped.count(keyword))
                    w.remove_prefix(glue);
            }
            while (!w.empty() && (w.front() == '(' || w.front() == '{'))
                w.remove_prefix(1);
            if (w.empty() || w.front() == '-') // a PowerShell operator such as -not, or an option
                continue;
            std::size_t eq = w.find('=');
            bool assignment = !powershell && eq != std::string_view::npos && eq > 0 &&
                              w.substr(0, eq).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_+") ==
                                  std::string_view::npos;
            if (assignment)
                continue;
            if (std::string l = lower(w); skipped.count(l)) {
                if (l == "sudo" || l == "env" || l == "nice")
                    while (k + 1 < words.size() && words[k + 1].starts_with('-'))
                        ++k;
                continue;
            }
            head = w;
            headIdx = k;
            break;
        }
        if (head.empty() || (powershell && std::string_view("$@[").find(head.front()) != std::string_view::npos))
            continue; // a PowerShell assignment, literal or .NET type expression
        head = cleanWord(head);
        if (!head.empty() && !noHead.count(lower(head))) {
            out.targets.push_back(resolveTarget(head, words, headIdx));
            out.heads.emplace_back(head);
            if (auto found = searchPatternsOf(head, words, marks[s], headIdx + 1, powershell))
                addPatterns(*found);
        }
    }
    return out;
}

// The argument that holds a dedicated text-search tool's pattern; empty for any other tool. tool:
// the tool's name as the `--tools` record shows it.
std::string_view searchToolArgument(std::string_view tool)
{
    // Names and argument keys as this machine's transcripts hold them (2026-12-08): Claude Code
    // Grep; Copilot grep, rg, grep_search, lexical_code_search and GitHub code search; VS Code
    // grep_search, recorded under its response part's toolId copilot_findTextInFiles, and
    // github_text_search (copilot_githubTextSearch). Not text searches: Glob and file_search (file
    // names), semantic_search and search_code_subagent (questions in prose), tool and web searches.
    static const std::map<std::string, std::string_view, std::less<>> argument = {
        { "Grep", "pattern" },
        { "grep", "pattern" },
        { "rg", "pattern" },
        { "grep_search", "query" },
        { "lexical_code_search", "query" },
        { "github-mcp-server-search_code", "query" },
        { "copilot_findTextInFiles", "query" },
        { "github_text_search", "query" },
        { "copilot_githubTextSearch", "query" }
    };
    auto it = argument.find(tool);
    return it == argument.end() ? std::string_view() : it->second;
}

// The pattern of a dedicated text-search tool call, or nullopt for any other tool; empty when the
// call has no pattern argument. tool: as for searchToolArgument; args: the call's arguments object
// (a JsonRef or a JsonValue pointer), none when the host kept none.
template <class Args>
std::optional<std::vector<SearchPattern>> searchToolPatterns(std::string_view tool, const Args& args)
{
    std::string_view key = searchToolArgument(tool);
    if (key.empty())
        return std::nullopt;
    std::vector<SearchPattern> out;
    if (args)
        if (auto value = args->get(key); value && value->isString())
            out.push_back({ std::string(value->strOr()), false });
    return out;
}

// Collapses ASCII whitespace to single spaces, trims, sanitizes invalid UTF-8, and truncates on a
// UTF-8 code-point boundary so extracted snippets never corrupt JSONL output.
std::string truncateUtf8Snippet(std::string_view text, std::size_t maxBytes)
{
    std::string clean = sanitizeUtf8(text);
    std::string flat;
    flat.reserve(std::min<std::size_t>(clean.size(), maxBytes + 8));
    bool prevSpace = true;
    for (unsigned char c : clean) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!prevSpace) {
                flat.push_back(' ');
                prevSpace = true;
            }
        } else {
            flat.push_back(static_cast<char>(c));
            prevSpace = false;
        }
    }
    while (!flat.empty() && flat.back() == ' ')
        flat.pop_back();
    if (flat.size() <= maxBytes)
        return flat;
    std::size_t cut = maxBytes > 3 ? maxBytes - 3 : 0;
    while (cut > 0 && (static_cast<unsigned char>(flat[cut]) & 0xC0) == 0x80)
        --cut;
    flat.resize(cut);
    while (!flat.empty() && flat.back() == ' ')
        flat.pop_back();
    flat += "...";
    return flat;
}

std::string lowerAscii(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return out;
}

// Episode extraction options (`--episodes`).
struct EvidenceOptions {
    bool enabled = false;
    std::vector<std::string> matchPatterns; // lowercase user-provided substrings (--evidence-match)
    std::size_t maxChars = 220;             // --evidence-chars
};

// Extracts the most informative error snippet from a failed tool output: user `--evidence-match`
// patterns first, then common compiler/test/runtime failure markers, else the tail of the output
// (where build/test runners write their summary).
std::string extractEvidenceSnippet(std::string_view raw, const EvidenceOptions& opts)
{
    std::vector<std::string_view> lines;
    for (std::string_view line : splitLines(raw)) {
        line = trim(line);
        if (!line.empty())
            lines.push_back(line);
    }
    if (lines.empty())
        return {};
    auto isShellFooter = [](std::string_view l) {
        return l.starts_with("<shellId:") && l.find("completed with exit code") != std::string_view::npos;
    };
    while (lines.size() > 1 && isShellFooter(lines.back()))
        lines.pop_back();
    if (lines.size() > 1 && lines.front().starts_with("Exit code "))
        lines.erase(lines.begin());

    auto joinFrom = [&](std::size_t start) {
        std::string joined;
        for (std::size_t i = start; i < lines.size(); ++i) {
            if (!joined.empty())
                joined.push_back(' ');
            joined.append(lines[i]);
            if (joined.size() >= opts.maxChars + 32)
                break;
        }
        return truncateUtf8Snippet(joined, opts.maxChars);
    };

    if (!opts.matchPatterns.empty()) {
        for (std::size_t i = 0; i < lines.size(); ++i) {
            std::string low = lowerAscii(lines[i]);
            for (const auto& pat : opts.matchPatterns)
                if (!pat.empty() && low.find(pat) != std::string::npos)
                    return joinFrom(i);
        }
    }

    static constexpr std::string_view markers[] = {
        "error:", "fatal error:", "check failed:", "failed:", "assertion",
        "undefined symbol", "lld-link:", "traceback", "exception:", "panic:",
        "segfault", "cannot open", "not found", "multiple matches found",
        "invalid enum", "exit=-"
    };
    for (std::size_t i = 0; i < lines.size(); ++i) {
        std::string low = lowerAscii(lines[i]);
        for (std::string_view m : markers)
            if (low.find(m) != std::string::npos)
                return joinFrom(i);
    }

    // Fallback: take the tail lines up to maxChars so progress banners at the top are skipped.
    std::size_t total = 0;
    std::size_t start = lines.size() - 1;
    total = lines[start].size();
    while (start > 0 && total + 1 + lines[start - 1].size() <= opts.maxChars) {
        --start;
        total += 1 + lines[start].size();
    }
    return joinFrom(start);
}

// Strips fenced ```...``` blocks so code examples are not mistaken for prose claims/hypotheses.
std::string stripCodeFences(std::string_view text)
{
    std::string out;
    bool inFence = false;
    for (std::string_view line : splitLines(text)) {
        std::string_view t = trim(line);
        if (t.starts_with("```")) {
            inFence = !inFence;
            continue;
        }
        if (!inFence) {
            out.append(line);
            out.push_back('\n');
        }
    }
    return out;
}

// Last prose sentence or clause from assistant output (truncated to maxBytes).
std::string lastProseSentence(std::string_view text, std::size_t maxBytes = 220)
{
    std::string prose = stripCodeFences(text);
    std::string best;
    std::string cur;
    for (std::size_t i = 0; i < prose.size(); ++i) {
        char c = prose[i];
        cur.push_back(c);
        bool endSent = (c == '.' || c == '!' || c == '?') && (i + 1 >= prose.size() || prose[i + 1] == ' ' || prose[i + 1] == '\n' || prose[i + 1] == '\r');
        bool blankBreak = (c == '\n' && i + 1 < prose.size() && prose[i + 1] == '\n');
        if (endSent || blankBreak) {
            std::string s = truncateUtf8Snippet(cur, maxBytes);
            if (s.size() >= 12)
                best = std::move(s);
            cur.clear();
        }
    }
    std::string tail = truncateUtf8Snippet(cur, maxBytes);
    if (tail.size() >= 12)
        best = std::move(tail);
    if (best.empty())
        best = truncateUtf8Snippet(prose, maxBytes);
    return best;
}

bool containsWordBoundaryPhrase(std::string_view lowerText, std::string_view phrase)
{
    auto isWord = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '\'';
    };
    std::size_t pos = 0;
    while ((pos = lowerText.find(phrase, pos)) != std::string_view::npos) {
        bool leftOk = pos == 0 || !isWord(static_cast<unsigned char>(lowerText[pos - 1]));
        std::size_t end = pos + phrase.size();
        bool rightOk = end >= lowerText.size() || !isWord(static_cast<unsigned char>(lowerText[end]));
        if (leftOk && rightOk)
            return true;
        ++pos;
    }
    return false;
}

// Heuristic check for user corrections/redirects (short turns pushing back on the agent).
bool isUserCorrection(std::string_view text)
{
    std::string_view trimmed = trim(text);
    if (trimmed.empty() || trimmed.size() > 600 || trimmed.starts_with('/'))
        return false;
    std::string head = lowerAscii(truncateUtf8Snippet(trimmed, 180));
    if (head.starts_with("no problem") || head.starts_with("no worries"))
        return false;
    if (head == "no" || head.starts_with("no,") || head.starts_with("no.") || head.starts_with("no ") ||
        head.starts_with("nope") || head.starts_with("wait,") || head.starts_with("wait ") ||
        head.starts_with("stop"))
        return true;
    auto clauseStartPhrase = [&](std::string_view phrase) {
        if (head.starts_with(phrase)) {
            std::size_t end = phrase.size();
            return end >= head.size() || head[end] == ' ' || head[end] == ',';
        }
        for (std::string_view sep : { ", ", "; ", ". " }) {
            std::string needle = std::string(sep) + std::string(phrase);
            std::size_t pos = head.find(needle);
            if (pos != std::string::npos) {
                std::size_t end = pos + needle.size();
                if (end >= head.size() || head[end] == ' ' || head[end] == ',')
                    return true;
            }
        }
        return false;
    };
    if (clauseStartPhrase("actually") || clauseStartPhrase("instead"))
        return true;
    for (std::string_view cue : { "don't", "do not", "that's wrong", "that is wrong",
                                  "you forgot", "why did you", "not what i", "not right", "revert" }) {
        if (containsWordBoundaryPhrase(head, cue))
            return true;
    }
    return false;
}

// Extracts up to 2 verifiable/conditional claims from assistant prose (outside code fences).
std::vector<std::string> extractClaimsFromProse(std::string_view text)
{
    std::string prose = stripCodeFences(text);
    std::vector<std::string> sentences;
    std::string cur;
    for (std::size_t i = 0; i < prose.size(); ++i) {
        char c = prose[i];
        cur.push_back(c);
        bool endSent = (c == '.' || c == '!' || c == '?') && (i + 1 >= prose.size() || prose[i + 1] == ' ' || prose[i + 1] == '\n' || prose[i + 1] == '\r');
        bool lineBreak = (c == '\n');
        if (endSent || lineBreak) {
            std::string s = truncateUtf8Snippet(cur, 220);
            if (s.size() >= 20)
                sentences.push_back(std::move(s));
            cur.clear();
        }
    }
    std::string tail = truncateUtf8Snippet(cur, 220);
    if (tail.size() >= 20)
        sentences.push_back(std::move(tail));

    std::vector<std::string> claims;
    for (const auto& s : sentences) {
        if (s.ends_with('?'))
            continue;
        std::string ls = lowerAscii(s);
        // Skip future-intent announcements ("I'll check...", "Let me...") rather than factual
        // claims.
        if (ls.starts_with("i'll ") || ls.starts_with("i\xe2\x80\x99ll ") || ls.starts_with("i will ") ||
            ls.starts_with("let's ") || ls.starts_with("let\xe2\x80\x99s ") || ls.starts_with("let me ") ||
            ls.starts_with("we'll ") || ls.starts_with("we\xe2\x80\x99ll ") || ls.starts_with("we will "))
            continue;
        bool match = false;
        for (std::string_view cue : { "if and only if", "only if", "unless", "because", "root cause",
                                      "caused by", "this fixes", "that fixes", "fixed the",
                                      "all tests pass", "tests pass", "verified", "therefore", "so the issue is" }) {
            if (containsWordBoundaryPhrase(ls, cue)) {
                match = true;
                break;
            }
        }
        if (!match && ls.starts_with("if "))
            match = true;
        if (match) {
            claims.push_back(s);
            if (claims.size() >= 2)
                break;
        }
    }
    return claims;
}

bool isCheckTarget(std::string_view target)
{
    std::string lt = lowerAscii(target);
    return lt.find("build") != std::string::npos || lt.find("test") != std::string::npos ||
           lt.find("pytest") != std::string::npos || lt.find("ctest") != std::string::npos ||
           lt.find("lint") != std::string::npos || lt.find("check") != std::string::npos ||
           lt.find("cargo") != std::string::npos || lt.find("make") != std::string::npos ||
           lt.find("cmake") != std::string::npos || lt.find("forge") != std::string::npos ||
           lt.find("vitest") != std::string::npos || lt.find("jest") != std::string::npos ||
           lt.find("ninja") != std::string::npos || lt.find("msbuild") != std::string::npos;
}

bool isEditTool(std::string_view tool)
{
    return tool == "Edit" || tool == "Write" || tool == "MultiEdit" || tool == "edit" ||
           tool == "create" || tool == "apply_patch" || tool == "insert_edit_into_file" ||
           tool == "replace_string_in_file" || tool == "multi_replace_string_in_file" ||
           tool == "create_file";
}

// Turns one stream's chronological timeline into compact fail, correction, and claim episodes.
std::vector<Episode> extractEpisodesFromTimeline(const std::vector<TimelineEvent>& timeline)
{
    std::vector<Episode> out;
    std::deque<std::string> recentFiles;
    auto pushFile = [&](std::string_view fp) {
        if (fp.empty())
            return;
        std::string b = basenameOf(fp);
        if (b.empty())
            b = std::string(fp);
        if (b.find("-copilot-tool-output-") != std::string::npos)
            return;
        for (auto it = recentFiles.begin(); it != recentFiles.end(); ++it) {
            if (*it == b) {
                recentFiles.erase(it);
                break;
            }
        }
        recentFiles.push_back(std::move(b));
        if (recentFiles.size() > 5)
            recentFiles.pop_front();
    };
    auto snapshotFiles = [&] {
        return std::vector<std::string>(recentFiles.begin(), recentFiles.end());
    };

    std::unordered_map<std::string, std::int64_t> targetStreak;
    std::unordered_map<std::string, std::vector<std::size_t>> unrecoveredFails;
    std::vector<std::size_t> pendingTurnClaims;
    std::string lastAssistantHyp;
    std::string lastTurnPassTarget;
    bool seenAgentActivity = false;

    for (const auto& ev : timeline) {
        if (ev.kind == TimelineEvent::Kind::userPrompt) {
            if (seenAgentActivity && isUserCorrection(ev.text)) {
                for (std::size_t idx : pendingTurnClaims)
                    out[idx].status = "refuted";
                Episode ep;
                ep.kind = "correction";
                ep.timestamp = ev.ts;
                ep.text = truncateUtf8Snippet(ev.text, 220);
                ep.hypothesis = lastAssistantHyp;
                ep.files = snapshotFiles();
                out.push_back(std::move(ep));
            }
            pendingTurnClaims.clear();
            lastAssistantHyp.clear();
            lastTurnPassTarget.clear();
            seenAgentActivity = false;
        } else if (ev.kind == TimelineEvent::Kind::assistantText) {
            seenAgentActivity = true;
            std::string hyp = lastProseSentence(ev.text);
            if (!hyp.empty())
                lastAssistantHyp = hyp;
            for (const auto& cl : extractClaimsFromProse(ev.text)) {
                Episode ep;
                ep.kind = "claim";
                ep.timestamp = ev.ts;
                if (!lastTurnPassTarget.empty()) {
                    ep.status = "verified";
                    ep.target = lastTurnPassTarget;
                } else {
                    ep.status = "unverified";
                    pendingTurnClaims.push_back(out.size());
                }
                ep.text = cl;
                ep.files = snapshotFiles();
                out.push_back(std::move(ep));
            }
        } else if (ev.kind == TimelineEvent::Kind::toolCall) {
            seenAgentActivity = true;
            pushFile(ev.filePath);
            std::string target = ev.tool;
            if (ev.isShell) {
                auto seg = extractHeadsAndTargets(ev.command, ev.powershell);
                if (!seg.targets.empty())
                    target = seg.targets.front();
            }
            bool failed = ev.error.value_or(false) || (ev.exitCode && *ev.exitCode != 0);
            bool passed = !failed && ((ev.exitCode && *ev.exitCode == 0) || (ev.error && !*ev.error));
            if (failed) {
                lastTurnPassTarget.clear();
                std::int64_t streak = ++targetStreak[target];
                for (std::size_t idx : pendingTurnClaims) {
                    out[idx].status = "refuted";
                    if (out[idx].target.empty())
                        out[idx].target = target;
                }
                pendingTurnClaims.clear();
                Episode ep;
                ep.kind = "fail";
                ep.timestamp = ev.ts;
                ep.status = "unrecovered";
                ep.target = target;
                if (ev.isShell)
                    ep.command = ev.command;
                ep.exitCode = ev.exitCode;
                ep.streak = streak;
                ep.isSubagent = ev.isSubagent;
                ep.files = snapshotFiles();
                ep.hypothesis = lastAssistantHyp;
                ep.evidence = ev.resultSnippet;
                unrecoveredFails[target].push_back(out.size());
                out.push_back(std::move(ep));
            } else if (passed) {
                targetStreak[target] = 0;
                if (auto it = unrecoveredFails.find(target); it != unrecoveredFails.end()) {
                    for (std::size_t idx : it->second)
                        out[idx].status = "recovered";
                    it->second.clear();
                }
                if (isEditTool(ev.tool)) {
                    lastTurnPassTarget.clear();
                } else if (isCheckTarget(target)) {
                    lastTurnPassTarget = target;
                    for (std::size_t idx : pendingTurnClaims) {
                        if (out[idx].status == "unverified") {
                            out[idx].status = "verified";
                            if (out[idx].target.empty())
                                out[idx].target = target;
                        }
                    }
                    pendingTurnClaims.clear();
                }
            }
        }
    }
    return out;
}

// --- Git Collector ---

std::vector<Commit> parseGitLog(std::string_view text)
{
    std::vector<Commit> commits;
    std::size_t pos = 0;
    while (pos < text.size()) {
        auto nextRec = text.find('\x1e', pos);
        std::string_view rec = (nextRec == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nextRec - pos);
        pos = (nextRec == std::string_view::npos) ? text.size() : nextRec + 1;
        while (!rec.empty() && (rec.front() == '\n' || rec.front() == '\r'))
            rec.remove_prefix(1);
        while (!rec.empty() && (rec.back() == '\n' || rec.back() == '\r'))
            rec.remove_suffix(1);
        if (rec.empty())
            continue;

        auto firstNl = rec.find('\n');
        std::string_view header = (firstNl == std::string_view::npos) ? rec : rec.substr(0, firstNl);
        if (!header.empty() && header.back() == '\r')
            header.remove_suffix(1);

        std::vector<std::string_view> hparts;
        std::size_t hp = 0;
        while (true) {
            auto sep = header.find('\x1f', hp);
            if (sep == std::string_view::npos) {
                hparts.push_back(header.substr(hp));
                break;
            }
            hparts.push_back(header.substr(hp, sep - hp));
            hp = sep + 1;
        }
        if (hparts.size() < 5)
            continue;

        Commit c;
        c.sha = std::string(hparts[0]);
        c.ts = std::string(hparts[1]);
        c.author = std::string(hparts[2]);
        std::string_view parents = trim(hparts[3]);
        c.isMerge = parents.find(' ') != std::string_view::npos;
        c.subject = std::string(hparts[4]);

        if (firstNl != std::string_view::npos) {
            std::string_view rest = rec.substr(firstNl + 1);
            for (std::string_view line : splitLines(rest)) {
                line = trim(line);
                if (line.empty())
                    continue;
                auto t1 = line.find('\t');
                if (t1 == std::string_view::npos)
                    continue;
                auto t2 = line.find('\t', t1 + 1);
                if (t2 == std::string_view::npos)
                    continue;
                std::string_view insS = line.substr(0, t1);
                std::string_view delS = line.substr(t1 + 1, t2 - (t1 + 1));
                std::string_view fpath = line.substr(t2 + 1);
                std::int64_t ins = 0, dele = 0;
                if (insS != "-")
                    std::from_chars(insS.data(), insS.data() + insS.size(), ins);
                if (delS != "-")
                    std::from_chars(delS.data(), delS.data() + delS.size(), dele);
                c.files.push_back(FileChurn{ std::string(fpath), ins, dele });
                c.insertions += ins;
                c.deletions += dele;
            }
        }
        commits.push_back(std::move(c));
    }
    return commits;
}

std::expected<std::vector<Commit>, std::string> collectCommits(
    std::string_view repo, std::string_view since, std::string_view until, std::string_view branch)
{
    std::vector<std::string> args = {
        "-C", std::string(repo), "log", "--no-color", "--numstat",
        "--date=iso-strict", "--pretty=format:\x1e%H\x1f%ad\x1f%an\x1f%P\x1f%s"
    };
    if (!since.empty()) {
        args.push_back("--since");
        args.push_back(std::string(since));
    }
    if (!until.empty()) {
        args.push_back("--until");
        args.push_back(std::string(until));
    }
    if (!branch.empty())
        args.push_back(std::string(branch));

    auto res = runProcess("git", args, "");
    if (!res)
        return std::unexpected(res.error());
    if (res->exitCode != 0)
        return std::unexpected(std::string(trim(res->err)));
    return parseGitLog(res->out);
}

// --- Adapter 1: Claude Code ---

struct ClaudeEvent {
    enum class Type {
        userMsg,
        assistantText,
        skillPrompt,
        thinking,
        toolCall,
        toolResult,
        turnMeta
    };
    Type type;
    std::string text;
    std::string id;
    std::string messageId;
    std::string name;
    std::string filePath;
    std::string skillName;
    std::string subagentType;
    std::string commandName;
    std::string model;
    std::int64_t durationMs = 0;
    TokenUsage usage;
    std::string ts;
    std::string command;                  // toolCall: input.command
    std::optional<std::vector<SearchPattern>> patterns; // toolCall: searchToolPatterns
    std::optional<bool> isError;          // toolResult: is_error
    std::optional<std::int64_t> exitCode; // toolResult: the "Exit code N" an error result starts with
};

struct ParsedClaudeStream {
    std::string sessionId;
    std::string project;
    std::string cwd;
    std::string branch;
    std::string firstTs;
    std::string lastTs;
    std::optional<double> costUsd; // last cost-state; they are cumulative and sometimes repeated
    bool unknownModelCost = false;
    bool namedBySession = false; // the file name (without .jsonl) is a sessionId some line records
    std::vector<ClaudeEvent> events;
};

std::string flattenToolResultContent(JsonRef content)
{
    if (!content)
        return {};
    if (content->isString())
        return std::string(content->str());
    if (!content->isArray())
        return {};
    std::string out;
    for (JsonRef block : content->items()) {
        if (block.isString())
            out += block.str();
        else if (block.isObject()) {
            if (auto t = block.get("text"); t && t->isString())
                out += t->str();
            else if (auto c = block.get("content"); c && c->isString())
                out += c->str();
        }
    }
    return out;
}

// Calls onObject(object, line) for each line of a JSON-lines text that parses to an object; blank
// lines, unparseable lines and non-object lines are skipped. object is valid only during the call
// (one document is reused for every line, so reading allocates nothing per value); line, a view
// into text, outlives it.
template <typename F>
void forEachJsonObject(std::string_view text, F&& onObject)
{
    // Finding line ends first is a second pass over the text, but parsing each line in place
    // instead (newline-terminated whitespace, resync on a bad line) measured 862 -> 865 ms on all
    // history: the search's samples were the first touch of each mapped page, which then moved into
    // the parser, so it was dropped.
    JsonDocument doc;
    for (std::string_view line : splitLines(text)) {
        line = trim(line);
        if (line.empty())
            continue;
        auto parsed = doc.parse(line);
        if (parsed && parsed->isObject())
            onObject(*parsed, line);
    }
}

ParsedClaudeStream parseClaudeJsonlFile(const fs::path& jsonlPath, const EvidenceOptions& episodeOpts = {})
{
    ParsedClaudeStream out;
    auto bytes = mapFile(toUtf8(jsonlPath)); // mapped: readFile's zero-fill and copy were 10% of forge retro
    if (!bytes)
        return out;

    std::unordered_map<std::string, std::size_t> reqTurnIdx;
    const std::string stem = toUtf8(jsonlPath.stem());
    std::string_view text = bytes->bytes();
    forEachJsonObject(text, [&](JsonRef obj, std::string_view) {
        if (auto sid = obj.get("sessionId"); sid && sid->isString() && !sid->str().empty()) {
            if (out.sessionId.empty())
                out.sessionId = sid->str();
            out.namedBySession = out.namedBySession || sid->str() == stem;
        }
        if (out.cwd.empty())
            if (auto c = obj.get("cwd"); c && c->isString() && !c->str().empty()) {
                out.cwd = c->str();
                out.project = basenameOf(out.cwd);
            }
        if (out.branch.empty())
            if (auto b = obj.get("gitBranch"); b && b->isString() && !b->str().empty())
                out.branch = b->str();

        std::string_view ltype = obj.get("type") ? obj.get("type")->strOr() : "";
        if (ltype == "cost-state") {
            // Cumulative running totals (measured: 2.0508, 2.0508, 15.7737, 15.7737 in one
            // transcript), so the last line is the session total; adding them would double count.
            if (auto c = obj.get("totalCostUSD"); c && c->isNumber()) {
                out.costUsd = c->doubleOr();
                out.unknownModelCost = obj.get("hasUnknownModelCost") && obj.get("hasUnknownModelCost")->boolOr(false);
            }
            return;
        }
        if (ltype != "user" && ltype != "assistant")
            return;
        if (auto isMeta = obj.get("isMeta"); isMeta && isMeta->boolOr(false)) {
            // Claude records the injected prompt separately from the Skill tool acknowledgement.
            JsonRef message = obj.get("message");
            std::string prompt = flattenToolResultContent(message ? message->get("content") : JsonRef{});
            if (ltype == "user" && prompt.starts_with("Base directory for this skill:")) {
                ClaudeEvent ev{};
                ev.type = ClaudeEvent::Type::skillPrompt;
                ev.text = std::move(prompt);
                if (auto id = obj.get("sourceToolUseID"))
                    ev.id = id->strOr();
                if (auto parent = obj.get("parentUuid"))
                    ev.messageId = parent->strOr();
                out.events.push_back(std::move(ev));
            }
            return;
        }

        std::string lineTs;
        if (auto tsV = obj.get("timestamp"); tsV && tsV->isString() && !tsV->str().empty()) {
            if (out.firstTs.empty())
                out.firstTs = tsV->str();
            out.lastTs = tsV->str();
            lineTs = tsV->str();
        }

        std::string commandName;
        if (auto tur = obj.get("toolUseResult"); tur && tur->isObject())
            if (auto cn = tur->get("commandName"); cn && cn->isString())
                commandName = cn->str();

        JsonRef message = obj.get("message");
        std::string_view role = ltype;
        if (message && message->isObject())
            if (auto r = message->get("role"); r && r->isString())
                role = r->str();

        JsonRef content = (message && message->isObject()) ? message->get("content") : JsonRef{};
        if (content && content->isString()) {
            if (!content->str().empty()) {
                auto tagStart = content->str().find("<command-name>/");
                auto tagEnd = content->str().find("</command-name>");
                if (role == "user" && tagStart != std::string::npos && tagEnd != std::string::npos && tagEnd > tagStart + 15) {
                    ClaudeEvent ev{};
                    ev.ts = lineTs;
                    ev.type = ClaudeEvent::Type::toolResult;
                    ev.commandName = std::string(trim(std::string_view(content->str()).substr(tagStart + 15, tagEnd - (tagStart + 15))));
                    if (auto id = obj.get("uuid"))
                        ev.messageId = id->strOr(); // a typed skill's prompt names it as parentUuid
                    out.events.push_back(std::move(ev));
                } else if (role == "user") {
                    ClaudeEvent ev{};
                    ev.ts = lineTs;
                    ev.type = ClaudeEvent::Type::userMsg;
                    ev.text = content->str();
                    out.events.push_back(std::move(ev));
                }
            }
            return;
        }
        if (!content || !content->isArray())
            return;

        for (JsonRef block : content->items()) {
            if (!block.isObject())
                continue;
            std::string_view btype = block.get("type") ? block.get("type")->strOr() : "";
            if (btype == "text" && role == "user") {
                ClaudeEvent ev{};
                ev.ts = lineTs;
                ev.type = ClaudeEvent::Type::userMsg;
                if (auto t = block.get("text"); t && t->isString())
                    ev.text = t->str();
                out.events.push_back(std::move(ev));
            } else if (episodeOpts.enabled && btype == "text" && role == "assistant") {
                if (auto t = block.get("text"); t && t->isString() && !trim(t->str()).empty()) {
                    ClaudeEvent ev{};
                    ev.ts = lineTs;
                    ev.type = ClaudeEvent::Type::assistantText;
                    ev.text = t->str();
                    out.events.push_back(std::move(ev));
                }
            } else if (btype == "thinking") {
                ClaudeEvent ev{};
                ev.ts = lineTs;
                ev.type = ClaudeEvent::Type::thinking;
                if (auto t = block.get("thinking"); t && t->isString())
                    ev.text = t->str();
                out.events.push_back(std::move(ev));
            } else if (btype == "tool_use") {
                ClaudeEvent ev{};
                ev.ts = lineTs;
                ev.type = ClaudeEvent::Type::toolCall;
                if (auto idV = block.get("id"); idV && idV->isString())
                    ev.id = idV->str();
                if (auto nV = block.get("name"); nV && nV->isString())
                    ev.name = nV->str();
                if (auto inp = block.get("input"); inp && inp->isObject()) {
                    if (auto fp = inp->get("file_path"); fp && fp->isString())
                        ev.filePath = fp->str();
                    if (auto sk = inp->get("skill"); sk && sk->isString())
                        ev.skillName = sk->str();
                    if (auto ag = inp->get("subagent_type"); ag && ag->isString())
                        ev.subagentType = ag->str();
                    if (auto cmd = inp->get("command"); cmd && cmd->isString())
                        ev.command = cmd->str();
                }
                ev.patterns = searchToolPatterns(ev.name, block.get("input"));
                out.events.push_back(std::move(ev));
            } else if (btype == "tool_result") {
                ClaudeEvent ev{};
                ev.ts = lineTs;
                ev.type = ClaudeEvent::Type::toolResult;
                if (auto tid = block.get("tool_use_id"); tid && tid->isString())
                    ev.id = tid->str();
                if (auto id = obj.get("uuid"))
                    ev.messageId = id->strOr();
                ev.commandName = commandName;
                // Bash and PowerShell report a non-zero exit as an error whose text starts "Exit
                // code N" (measured: every such result in this machine's transcripts); success
                // states no code.
                if (auto e = block.get("is_error"); e && e->isBool()) {
                    ev.isError = e->boolOr();
                    std::string text = e->boolOr() ? flattenToolResultContent(block.get("content")) : std::string();
                    std::int64_t code = 0;
                    if (std::string_view t = text; t.starts_with("Exit code ")) {
                        t.remove_prefix(10);
                        auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), code);
                        if (ec == std::errc())
                            ev.exitCode = code;
                    }
                    if (episodeOpts.enabled && e->boolOr() && !text.empty())
                        ev.text = extractEvidenceSnippet(text, episodeOpts);
                } else {
                    ev.isError = false; // Anthropic omits is_error on normal tool_result success
                }
                out.events.push_back(std::move(ev));
            }
        }

        if (role == "assistant" && message && message->isObject()) {
            JsonRef usage = message->get("usage");
            JsonRef modelV = message->get("model");
            JsonRef stopV = message->get("stop_reason");
            JsonRef durV = obj.get("durationMs");
            if (modelV || usage || durV || stopV) {
                ClaudeEvent meta{};
                meta.ts = lineTs;
                meta.type = ClaudeEvent::Type::turnMeta;
                if (modelV && modelV->isString())
                    meta.model = modelV->str();
                if (durV && durV->isNumber())
                    meta.durationMs = durV->intOr();
                if (usage && usage->isObject()) {
                    if (auto v = usage->get("input_tokens")) meta.usage.inputTokens = v->intOr();
                    if (auto v = usage->get("output_tokens")) meta.usage.outputTokens = v->intOr();
                    if (auto v = usage->get("cache_read_input_tokens")) meta.usage.cacheReadTokens = v->intOr();
                    if (auto v = usage->get("cache_creation_input_tokens")) meta.usage.cacheCreationTokens = v->intOr();
                }

                std::string reqId;
                if (auto r = obj.get("requestId"); r && r->isString())
                    reqId = r->str();
                else if (auto mid = message->get("id"); mid && mid->isString())
                    reqId = mid->str();

                if (!reqId.empty()) {
                    auto it = reqTurnIdx.find(reqId);
                    if (it != reqTurnIdx.end()) {
                        ClaudeEvent prev = out.events[it->second];
                        if (!meta.model.empty())
                            prev.model = meta.model;
                        if (meta.durationMs > 0)
                            prev.durationMs = meta.durationMs;
                        prev.usage = meta.usage;
                        prev.ts = meta.ts;
                        out.events.erase(out.events.begin() + static_cast<std::ptrdiff_t>(it->second));
                        for (auto& kv : reqTurnIdx)
                            if (kv.second > it->second)
                                --kv.second;
                        reqTurnIdx[reqId] = out.events.size();
                        out.events.push_back(std::move(prev));
                    } else {
                        reqTurnIdx[reqId] = out.events.size();
                        out.events.push_back(std::move(meta));
                    }
                } else {
                    out.events.push_back(std::move(meta));
                }
            }
        }
    });
    return out;
}

// Appends stream's tool calls to calls in transcript order, each with its result's error flag and
// exit code. Bash (Git Bash on Windows) and PowerShell are the shell tools. isSubagent: stream is a
// subagent transcript.
void appendClaudeToolCalls(const ParsedClaudeStream& stream, bool isSubagent, std::vector<ToolCall>& calls)
{
    std::unordered_map<std::string, std::size_t> byId;
    for (const auto& ev : stream.events) {
        if (ev.type == ClaudeEvent::Type::toolCall) {
            ToolCall call;
            call.tool = ev.name;
            call.id = ev.id;
            call.timestamp = ev.ts;
            call.isSubagent = isSubagent;
            call.isShell = ev.name == "Bash" || ev.name == "PowerShell";
            call.powershell = ev.name == "PowerShell";
            if (call.isShell)
                call.command = ev.command;
            call.patterns = ev.patterns;
            if (!ev.id.empty())
                byId[ev.id] = calls.size();
            calls.push_back(std::move(call));
        } else if (ev.type == ClaudeEvent::Type::toolResult && !ev.id.empty()) {
            if (auto it = byId.find(ev.id); it != byId.end()) {
                calls[it->second].error = ev.isError;
                calls[it->second].exitCode = ev.exitCode;
            }
        }
    }
}

void appendClaudeEpisodes(const ParsedClaudeStream& stream, bool isSubagent, std::vector<Episode>& episodes)
{
    std::vector<TimelineEvent> timeline;
    std::unordered_map<std::string, std::size_t> callById;
    for (const auto& ev : stream.events) {
        if (ev.type == ClaudeEvent::Type::userMsg && !trim(ev.text).empty()) {
            TimelineEvent te;
            te.kind = TimelineEvent::Kind::userPrompt;
            te.ts = ev.ts;
            te.text = ev.text;
            timeline.push_back(std::move(te));
        } else if (ev.type == ClaudeEvent::Type::assistantText && !trim(ev.text).empty()) {
            TimelineEvent te;
            te.kind = TimelineEvent::Kind::assistantText;
            te.ts = ev.ts;
            te.text = ev.text;
            timeline.push_back(std::move(te));
        } else if (ev.type == ClaudeEvent::Type::toolCall) {
            TimelineEvent te;
            te.kind = TimelineEvent::Kind::toolCall;
            te.ts = ev.ts;
            te.tool = ev.name;
            te.filePath = ev.filePath;
            te.isSubagent = isSubagent;
            te.isShell = ev.name == "Bash" || ev.name == "PowerShell";
            te.powershell = ev.name == "PowerShell";
            if (te.isShell)
                te.command = ev.command;
            if (!ev.id.empty())
                callById[ev.id] = timeline.size();
            timeline.push_back(std::move(te));
        } else if (ev.type == ClaudeEvent::Type::toolResult && !ev.id.empty()) {
            if (auto it = callById.find(ev.id); it != callById.end()) {
                timeline[it->second].error = ev.isError;
                timeline[it->second].exitCode = ev.exitCode;
                if (!ev.text.empty())
                    timeline[it->second].resultSnippet = ev.text;
            }
        }
    }
    auto eps = extractEpisodesFromTimeline(timeline);
    episodes.insert(episodes.end(), std::make_move_iterator(eps.begin()), std::make_move_iterator(eps.end()));
}

SessionFacts parseClaudeSession(const fs::path& jsonlPath, const EvidenceOptions& episodeOpts = {})
{
    ParsedClaudeStream stream = parseClaudeJsonlFile(jsonlPath, episodeOpts);
    SessionFacts sf;
    // Claude Code names a transcript after its session (all 23 on this machine, 2026-12-08); a file
    // named after none of the ids it records (history.jsonl in a copied ~/.claude, a subagent
    // transcript) is no session, and an empty id makes the caller drop it.
    sf.sessionId = stream.namedBySession ? stream.sessionId : std::string();
    sf.projectPath = stream.cwd;
    appendClaudeToolCalls(stream, false, sf.toolCalls);
    if (episodeOpts.enabled)
        appendClaudeEpisodes(stream, false, sf.episodes);
    sf.startedAt = stream.firstTs;
    sf.endedAt = stream.lastTs;
    sf.branch = stream.branch;
    sf.source = "claude-code";

    std::int64_t turnmetaMs = 0;
    std::size_t activeSpanIdx = std::numeric_limits<std::size_t>::max();
    std::unordered_map<std::string, std::size_t> skillCallSpanIdx;
    std::unordered_map<std::string, std::size_t> skillResultSpanIdx;
    std::unordered_map<std::string, std::string> commandByUuid; // typed slash commands
    // A prompt is a user text message or a slash command (a tool result with no tool_use_id);
    // every other timestamped event is agent work.
    std::vector<std::pair<std::string, bool>> marks;

    for (const auto& ev : stream.events) {
        if (!ev.ts.empty())
            marks.emplace_back(ev.ts, ev.type == ClaudeEvent::Type::userMsg || (ev.type == ClaudeEvent::Type::toolResult && ev.id.empty()));
        if (ev.type == ClaudeEvent::Type::userMsg) {
            activeSpanIdx = std::numeric_limits<std::size_t>::max();
        } else if (ev.type == ClaudeEvent::Type::toolCall) {
            sf.toolCounts[ev.name]++;
            if ((ev.name == "Edit" || ev.name == "Write") && !ev.filePath.empty())
                sf.filesTouched[ev.filePath]++;
            if (ev.name == "Skill") {
                std::string sk = ev.skillName.empty() ? "?" : ev.skillName;
                sf.skills[sk]++;
                activeSpanIdx = sf.skillSpans.size();
                SkillSpan sp;
                sp.name = sk;
                sf.skillSpans.push_back(std::move(sp));
                if (!ev.id.empty())
                    skillCallSpanIdx[ev.id] = activeSpanIdx;
            } else {
                if (activeSpanIdx < sf.skillSpans.size())
                    sf.skillSpans[activeSpanIdx].toolCalls++;
                if (ev.name == "Agent" || ev.name == "Task") {
                    std::string ag = ev.subagentType.empty() ? "?" : ev.subagentType;
                    sf.agents[ag]++;
                    if (activeSpanIdx < sf.skillSpans.size())
                        sf.skillSpans[activeSpanIdx].subagents++;
                }
            }
        } else if (ev.type == ClaudeEvent::Type::thinking) {
            sf.thinkingBlocks++;
            if (!trim(ev.text).empty())
                sf.nonemptyThinkingBlocks++;
        } else if (ev.type == ClaudeEvent::Type::toolResult) {
            if (!ev.commandName.empty())
                sf.commands[ev.commandName]++;
            if (ev.id.empty() && !ev.commandName.empty() && !ev.messageId.empty())
                commandByUuid[ev.messageId] = ev.commandName;
            if (!ev.id.empty() && !ev.messageId.empty()) {
                auto it = skillCallSpanIdx.find(ev.id);
                if (it != skillCallSpanIdx.end())
                    skillResultSpanIdx[ev.messageId] = it->second;
            }
        } else if (ev.type == ClaudeEvent::Type::skillPrompt) {
            // A skill typed as /name: its prompt follows the command message and names it as
            // parentUuid, with no sourceToolUseID (measured: the one typed skill on this machine,
            // 2026-12-08); a built-in command such as /model writes no skill prompt.
            if (auto cmd = commandByUuid.find(ev.messageId); ev.id.empty() && cmd != commandByUuid.end())
                sf.skillCommands[cmd->second]++;
            std::size_t spanIdx = sf.skillSpans.size();
            if (auto call = skillCallSpanIdx.find(ev.id); call != skillCallSpanIdx.end())
                spanIdx = call->second;
            else if (auto result = skillResultSpanIdx.find(ev.messageId); result != skillResultSpanIdx.end())
                spanIdx = result->second;
            if (spanIdx < sf.skillSpans.size()) {
                auto& sp = sf.skillSpans[spanIdx];
                sp.contentChars = utf8CodePointCount(ev.text);
                sp.estContextTokens = sp.contentChars / 4;
            }
        } else if (ev.type == ClaudeEvent::Type::turnMeta) {
            sf.turns++;
            sf.usage.add(ev.usage);
            sf.dayModelUsage[{ ev.ts.substr(0, 10), ev.model }].add(ev.usage);
            if (activeSpanIdx < sf.skillSpans.size()) {
                sf.skillSpans[activeSpanIdx].turns++;
                sf.skillSpans[activeSpanIdx].usage.add(ev.usage);
            }
            if (!ev.model.empty())
                sf.models[ev.model]++;
            if (ev.durationMs > 0)
                turnmetaMs += ev.durationMs;
        }
    }

    // Parse subagents directory if present
    fs::path subDir = jsonlPath.parent_path() / jsonlPath.stem() / "subagents";
    std::error_code ec;
    if (fs::is_directory(subDir, ec)) {
        std::vector<fs::path> subFiles;
        for (const auto& entry : fs::directory_iterator(subDir, ec))
            if (entry.is_regular_file() && entry.path().extension() == ".jsonl")
                subFiles.push_back(entry.path());
        std::sort(subFiles.begin(), subFiles.end());

        std::map<std::string, std::int64_t> sidechainCounts;
        for (const auto& spath : subFiles) {
            fs::path metaPath = spath;
            metaPath.replace_extension(".meta.json");
            std::string agentType = "general-purpose";
            std::string model;
            int spawnDepth = 1;
            if (fs::is_regular_file(metaPath, ec)) {
                if (auto mbytes = readFile(toUtf8(metaPath))) {
                    if (auto mobj = parseJson(*mbytes); mobj && mobj->isObject()) {
                        if (auto* at = mobj->get("agentType"); at && at->isString() && !at->strVal.empty())
                            agentType = at->strVal;
                        if (auto* m = mobj->get("model"); m && m->isString())
                            model = m->strVal;
                        if (auto* sd = mobj->get("spawnDepth"))
                            spawnDepth = static_cast<int>(sd->intOr(1));
                    }
                }
            }
            ParsedClaudeStream subStream = parseClaudeJsonlFile(spath, episodeOpts);
            appendClaudeToolCalls(subStream, true, sf.toolCalls);
            if (episodeOpts.enabled)
                appendClaudeEpisodes(subStream, true, sf.episodes);
            SubagentRun sr;
            std::string stem = toUtf8(spath.stem());
            sr.agentId = stem.starts_with("agent-") ? stem.substr(6) : stem;
            sr.agentType = agentType;
            sr.model = model;
            sr.spawnDepth = spawnDepth;
            for (const auto& sev : subStream.events) {
                if (sev.type == ClaudeEvent::Type::toolCall)
                    sr.toolCalls++;
                else if (sev.type == ClaudeEvent::Type::turnMeta) {
                    sr.turns++;
                    sr.usage.add(sev.usage);
                    sf.dayModelUsage[{ sev.ts.substr(0, 10), sev.model }].add(sev.usage);
                    if (!sev.model.empty() && sev.model != "<synthetic>")
                        sr.model = sev.model;
                }
            }
            sf.subagentUsage.add(sr.usage);
            sidechainCounts[sr.agentType]++;
            sf.subagentRuns.push_back(std::move(sr));
        }
        for (const auto& [k, v] : sidechainCounts)
            sf.agents[k] = std::max(sf.agents[k], v);
    }

    sf.outputTokens = sf.usage.outputTokens;
    sf.durationMs = spanMs(sf.startedAt, sf.endedAt);
    if (!sf.durationMs && turnmetaMs > 0)
        sf.durationMs = turnmetaMs;
    sf.activeMs = activeMsOf(marks);
    sf.costUsd = stream.costUsd;
    sf.unknownModelCost = stream.unknownModelCost;
    return sf;
}

// --- Adapter 2: Copilot CLI & VS Code Agent Host ---

// Events that mark the agent doing work. Checkpoints, hooks, permission prompts and
// session.shutdown are bookkeeping and can land days later: Copilot session a034f209 had 62 s of
// work and a shutdown five days after, wall clock 7361 min.
bool isCopilotAgentWork(std::string_view etype)
{
    return etype == "assistant.message" || etype == "assistant.turn_end" ||
           etype == "tool.execution_complete" || etype == "subagent.completed";
}

std::pair<std::string, std::optional<SessionFacts>> parseCopilotSession(const fs::path& eventsPath, const EvidenceOptions& episodeOpts = {})
{
    const bool collectEpisodes = episodeOpts.enabled;
    auto bytes = mapFile(toUtf8(eventsPath)); // mapped: readFile's zero-fill and copy were 10% of forge retro
    if (!bytes)
        return { "", std::nullopt };

    SessionFacts sf;
    sf.sessionId = toUtf8(eventsPath.parent_path().filename());
    sf.source = "copilot-cli";
    std::string cwd;
    std::string selectedModel;

    struct UsageRec {
        std::string agentId; // empty: the main agent
        TokenUsage usage;
        double premiumReq = 0.0;
        std::string day;   // UTC `YYYY-MM-DD` of the record's timestamp
        std::string model; // usage.model, present on all 8586 records on this machine (2026-12-08)
    };
    std::vector<UsageRec> usageRecs;
    std::string_view shutdownLine; // the last session.shutdown event, reparsed after the scan
    // A resumed session appends to the same events.jsonl after its session.shutdown. Shutdown
    // totals are cumulative over the runs before it (measured: a second shutdown's modelMetrics was
    // the first's 43986702 tokens plus the 154291505 recorded between them) and checkpoints stay
    // cumulative after a resume, so what follows the last shutdown adds to it or supersedes it.
    std::size_t recsBeforeShutdown = 0;
    bool checkpointAfterShutdown = false;
    std::int64_t lastCheckpointNano = 0;
    double lastCheckpointReq = 0.0;
    // One model call can write several assistant.message events, one per output item, all with its
    // apiCallId, while the call has one usage record (measured: 137 messages in one second for a
    // call that ran server tools); a message without an apiCallId is written by the harness, not a
    // model (measured on Copilot 1.0.67 to 1.0.114).
    std::unordered_set<std::string> modelCalls;
    std::map<std::string, std::int64_t> completedTokens; // subagent.completed totalTokens by agent

    std::size_t activeSpanIdx = std::numeric_limits<std::size_t>::max();
    std::int64_t spanStartNano = 0;
    double spanStartReq = 0.0;

    std::map<std::string, SubagentRun> subById;
    std::map<std::string, std::string> callToAgentId;
    std::unordered_map<std::string, std::size_t> callIdx; // toolCallId -> index in sf.toolCalls
    std::vector<std::pair<std::string, bool>> marks;      // (timestamp, isPrompt) for activeMs
    std::map<std::string, std::vector<TimelineEvent>> timelines; // "" = main, agentId = subagent
    std::unordered_map<std::string, std::pair<std::string, std::size_t>> epCallIdx;

    std::string_view text = bytes->bytes();
    forEachJsonObject(text, [&](JsonRef obj, std::string_view line) {
        std::string_view etype = obj.get("type") ? obj.get("type")->strOr() : "";
        JsonRef data = obj.get("data");
        if (!data || !data->isObject())
            return;

        if (auto tsV = obj.get("timestamp"); tsV && tsV->isString() && !tsV->str().empty()) {
            if (sf.startedAt.empty())
                sf.startedAt = tsV->str();
            sf.endedAt = tsV->str();
            if (etype == "user.message")
                marks.emplace_back(tsV->str(), true);
            else if (isCopilotAgentWork(etype))
                marks.emplace_back(tsV->str(), false);
        }

        if (etype == "session.start") {
            if (auto sid = data->get("sessionId"); sid && sid->isString() && !sid->str().empty())
                sf.sessionId = sid->str();
            if (sf.startedAt.empty())
                if (auto st = data->get("startTime"); st && st->isString())
                    sf.startedAt = st->str();
            if (auto sm = data->get("selectedModel"); sm && sm->isString())
                selectedModel = sm->str();
            if (auto ctx = data->get("context"); ctx && ctx->isObject()) {
                if (auto gr = ctx->get("gitRoot"); gr && gr->isString() && !gr->str().empty())
                    cwd = gr->str();
                else if (auto c = ctx->get("cwd"); c && c->isString() && !c->str().empty())
                    cwd = c->str();
                if (auto br = ctx->get("branch"); br && br->isString() && !br->str().empty())
                    sf.branch = br->str();
            }
            if (data->get("githubMcpToolConfig"))
                sf.source = "vscode-agent";
        } else if (etype == "user.message") {
            if (activeSpanIdx < sf.skillSpans.size()) {
                auto& sp = sf.skillSpans[activeSpanIdx];
                sp.nanoAiu = std::max<std::int64_t>(0, lastCheckpointNano - spanStartNano);
                sp.premiumRequests = std::max(sp.premiumRequests, std::max(0.0, lastCheckpointReq - spanStartReq));
                activeSpanIdx = std::numeric_limits<std::size_t>::max();
            }
            std::string_view utext = data->get("content") ? trim(data->get("content")->strOr()) : "";
            if (utext.starts_with("/")) {
                auto sp = utext.find_first_of(" \t\r\n");
                std::string_view cmd = utext.substr(1, sp == std::string_view::npos ? utext.size() - 1 : sp - 1);
                if (!cmd.empty())
                    sf.commands[std::string(cmd)]++;
            } else if (collectEpisodes && !utext.empty()) {
                TimelineEvent te;
                te.kind = TimelineEvent::Kind::userPrompt;
                te.ts = obj.get("timestamp") ? std::string(obj.get("timestamp")->strOr()) : std::string();
                te.text = std::string(utext);
                timelines[std::string()].push_back(std::move(te));
            }
        } else if (etype == "assistant.message") {
            std::string_view apiCallId = data->get("apiCallId") ? data->get("apiCallId")->strOr() : "";
            bool newCall = !apiCallId.empty() && modelCalls.emplace(apiCallId).second;
            if (newCall)
                sf.turns++;
            if (collectEpisodes) {
                if (auto c = data->get("content"); c && c->isString() && !trim(c->str()).empty()) {
                    std::string aid = obj.get("agentId") ? std::string(obj.get("agentId")->strOr()) : std::string();
                    TimelineEvent te;
                    te.kind = TimelineEvent::Kind::assistantText;
                    te.ts = obj.get("timestamp") ? std::string(obj.get("timestamp")->strOr()) : std::string();
                    te.text = c->str();
                    timelines[aid].push_back(std::move(te));
                }
            }
            std::string m = data->get("model") ? std::string(data->get("model")->strOr()) : selectedModel;
            if (newCall && !m.empty())
                sf.models[m]++;
            JsonRef rblocks = data->get("reasoningBlocks");
            JsonRef bList;
            if (rblocks && rblocks->isObject())
                bList = rblocks->get("blocks");
            else if (rblocks && rblocks->isArray())
                bList = rblocks;
            if (bList && bList->isArray() && bList->size() > 0) {
                for (JsonRef rb : bList->items()) {
                    sf.thinkingBlocks++;
                    if (rb.isObject()) {
                        bool hasText = false;
                        if (auto t = rb.get("text"); t && t->isString() && !trim(t->str()).empty())
                            hasText = true;
                        if (auto ec = rb.get("encrypted_content"); ec && ec->isString() && !trim(ec->str()).empty())
                            hasText = true;
                        if (auto c = rb.get("content")) {
                            if (c->isString() && !trim(c->str()).empty())
                                hasText = true;
                            else if (c->isArray() && c->size() > 0)
                                hasText = true;
                        }
                        if (hasText)
                            sf.nonemptyThinkingBlocks++;
                    }
                }
            } else if ((data->get("reasoningOpaque") && !data->get("reasoningOpaque")->strOr().empty()) ||
                       (data->get("encryptedContent") && !data->get("encryptedContent")->strOr().empty())) {
                sf.thinkingBlocks++;
                sf.nonemptyThinkingBlocks++;
            }
            if (newCall && activeSpanIdx < sf.skillSpans.size())
                sf.skillSpans[activeSpanIdx].turns++;
        } else if (etype == "tool.execution_start") {
            std::string tname = data->get("toolName") ? std::string(data->get("toolName")->strOr()) : (data->get("name") ? std::string(data->get("name")->strOr()) : "?");
            if (tname.empty())
                tname = "?";
            sf.toolCounts[tname]++;
            JsonRef args = data->get("arguments");
            // A subagent's calls carry a top-level agentId (measured); powershell is the shell tool
            // on Windows, bash its POSIX counterpart.
            ToolCall call;
            call.tool = tname;
            call.id = data->get("toolCallId") ? std::string(data->get("toolCallId")->strOr()) : std::string();
            call.timestamp = obj.get("timestamp") ? std::string(obj.get("timestamp")->strOr()) : std::string();
            call.isSubagent = obj.get("agentId") && !obj.get("agentId")->strOr().empty();
            call.isShell = tname == "powershell" || tname == "bash";
            call.powershell = tname == "powershell";
            if (call.isShell && args && args->isObject())
                if (auto c = args->get("command"); c && c->isString())
                    call.command = c->str();
            call.patterns = searchToolPatterns(tname, args);
            if (!call.id.empty())
                callIdx[call.id] = sf.toolCalls.size();
            if (collectEpisodes) {
                std::string aid = obj.get("agentId") ? std::string(obj.get("agentId")->strOr()) : std::string();
                TimelineEvent te;
                te.kind = TimelineEvent::Kind::toolCall;
                te.ts = call.timestamp;
                te.tool = call.tool;
                te.isSubagent = call.isSubagent;
                te.isShell = call.isShell;
                te.powershell = call.powershell;
                te.command = call.command;
                if (args && args->isObject()) {
                    std::string_view fp = args->get("path") ? args->get("path")->strOr() : (args->get("file_path") ? args->get("file_path")->strOr() : "");
                    if (!fp.empty())
                        te.filePath = std::string(fp);
                }
                auto& streamTl = timelines[aid];
                if (!call.id.empty())
                    epCallIdx[call.id] = { aid, streamTl.size() };
                streamTl.push_back(std::move(te));
            }
            sf.toolCalls.push_back(std::move(call));
            if ((tname == "edit" || tname == "create" || tname == "apply_patch") && args && args->isObject()) {
                std::string_view fp = args->get("path") ? args->get("path")->strOr() : (args->get("file_path") ? args->get("file_path")->strOr() : "");
                if (!fp.empty())
                    sf.filesTouched[std::string(fp)]++;
            }
            if (activeSpanIdx < sf.skillSpans.size() && tname != "skill")
                sf.skillSpans[activeSpanIdx].toolCalls++;
            if (tname == "task" && args && args->isObject()) {
                std::string_view ag = args->get("agent_type") ? args->get("agent_type")->strOr() : (args->get("subagent_type") ? args->get("subagent_type")->strOr() : "?");
                sf.agents[std::string(ag.empty() ? "?" : ag)]++;
                if (activeSpanIdx < sf.skillSpans.size())
                    sf.skillSpans[activeSpanIdx].subagents++;
            }
        } else if (etype == "tool.execution_complete") {
            // success is the tool's own outcome, not the exit status: 40 of this machine's sessions
            // held at least 217 non-zero shellExecution.exitCode values but 82 success=false
            // events, so the two are reported separately.
            std::string id = data->get("toolCallId") ? std::string(data->get("toolCallId")->strOr()) : std::string();
            if (auto it = callIdx.find(id); it != callIdx.end()) {
                ToolCall& call = sf.toolCalls[it->second];
                if (auto s = data->get("success"); s && s->isBool())
                    call.error = !s->boolOr();
                if (auto se = data->get("shellExecution"); se && se->isObject())
                    if (auto code = se->get("exitCode"); code && code->isNumber())
                        call.exitCode = code->intOr();
            }
            if (collectEpisodes) {
                if (auto it = epCallIdx.find(id); it != epCallIdx.end()) {
                    TimelineEvent& te = timelines[it->second.first][it->second.second];
                    if (auto s = data->get("success"); s && s->isBool())
                        te.error = !s->boolOr();
                    if (auto se = data->get("shellExecution"); se && se->isObject())
                        if (auto code = se->get("exitCode"); code && code->isNumber())
                            te.exitCode = code->intOr();
                    bool failed = te.error.value_or(false) || (te.exitCode && *te.exitCode != 0);
                    if (failed) {
                        if (auto eobj = data->get("error"); eobj && eobj->isObject()) {
                            if (auto msg = eobj->get("message"); msg && msg->isString())
                                te.resultSnippet = extractEvidenceSnippet(msg->str(), episodeOpts);
                        }
                        if (te.resultSnippet.empty()) {
                            if (auto res = data->get("result"); res && res->isObject())
                                if (auto c = res->get("content"); c && c->isString())
                                    te.resultSnippet = extractEvidenceSnippet(c->str(), episodeOpts);
                        }
                    }
                }
            }
        } else if (etype == "skill.invoked" || etype == "skill.invoked_ref") {
            std::string sname = data->get("name") ? std::string(data->get("name")->strOr("?")) : "?";
            std::int64_t chars = 0;
            if (auto cl = data->get("contentLength"); cl && cl->isNumber())
                chars = cl->intOr();
            else if (auto c = data->get("content"); c && c->isString())
                chars = utf8CodePointCount(c->str());
            sf.skills[sname]++;
            // trigger: user-invoked (a slash command or UI action), agent-invoked or context-load,
            // per SkillInvokedTrigger in Copilot 1.0.114's schemas/session-events.schema.json; this
            // machine's 33 skill events (2026-12-08) were all agent-invoked.
            if (auto trigger = data->get("trigger"); trigger && trigger->strOr() == "user-invoked")
                sf.skillCommands[sname]++;
            if (activeSpanIdx < sf.skillSpans.size()) {
                auto& prev = sf.skillSpans[activeSpanIdx];
                prev.nanoAiu = std::max<std::int64_t>(0, lastCheckpointNano - spanStartNano);
                prev.premiumRequests = std::max(prev.premiumRequests, std::max(0.0, lastCheckpointReq - spanStartReq));
            }
            activeSpanIdx = sf.skillSpans.size();
            SkillSpan sp;
            sp.name = sname;
            sp.contentChars = chars;
            sp.estContextTokens = chars / 4;
            sf.skillSpans.push_back(std::move(sp));
            spanStartNano = lastCheckpointNano;
            spanStartReq = lastCheckpointReq;
        } else if (etype == "subagent.started") {
            std::string aid = obj.get("agentId") ? std::string(obj.get("agentId")->strOr()) : "";
            std::string tcid = data->get("toolCallId") ? std::string(data->get("toolCallId")->strOr()) : "";
            if (aid.empty())
                aid = tcid.empty() ? ("sub-" + std::to_string(subById.size())) : tcid;
            std::string atype = data->get("agentType") ? std::string(data->get("agentType")->strOr()) : (data->get("agentName") ? std::string(data->get("agentName")->strOr()) : "general-purpose");
            if (sf.toolCounts.find("task") == sf.toolCounts.end()) {
                sf.agents[atype]++;
                if (activeSpanIdx < sf.skillSpans.size())
                    sf.skillSpans[activeSpanIdx].subagents++;
            }
            SubagentRun sr;
            sr.agentId = aid;
            sr.agentType = atype;
            if (auto m = data->get("model"); m && m->isString())
                sr.model = m->str();
            subById[aid] = std::move(sr);
            if (!tcid.empty())
                callToAgentId[tcid] = aid;
        } else if (etype == "subagent.completed") {
            std::string aid = obj.get("agentId") ? std::string(obj.get("agentId")->strOr()) : "";
            std::string tcid = data->get("toolCallId") ? std::string(data->get("toolCallId")->strOr()) : "";
            if (aid.empty() && !tcid.empty() && callToAgentId.count(tcid))
                aid = callToAgentId[tcid];
            if (aid.empty())
                aid = tcid.empty() ? "sub" : tcid;
            auto& sr = subById[aid];
            if (sr.agentId.empty()) {
                sr.agentId = aid;
                sr.agentType = data->get("agentName") ? std::string(data->get("agentName")->strOr("general-purpose")) : "general-purpose";
            }
            if (auto m = data->get("model"); m && m->isString())
                sr.model = m->str();
            if (auto tc = data->get("totalToolCalls"); tc && tc->isNumber())
                sr.toolCalls = tc->intOr();
            if (auto d = data->get("durationMs"); d && d->isNumber())
                sr.durationMs = d->intOr();
            if (auto tt = data->get("totalTokens"); tt && tt->isNumber())
                completedTokens[aid] = tt->intOr();
        } else if (etype == "session.usage_record") {
            if (auto u = data->get("usage"); u && u->isObject()) {
                double cost = u->get("cost") ? u->get("cost")->doubleOr() : 0.0;
                TokenUsage tu = usageFromObject(u);
                usageRecs.push_back(UsageRec{
                    obj.get("agentId") ? std::string(obj.get("agentId")->strOr()) : std::string(),
                    tu,
                    cost,
                    obj.get("timestamp") ? std::string(obj.get("timestamp")->strOr().substr(0, 10)) : std::string(),
                    u->get("model") ? std::string(u->get("model")->strOr()) : std::string() });
                if (activeSpanIdx < sf.skillSpans.size()) {
                    sf.skillSpans[activeSpanIdx].usage.add(tu);
                    sf.skillSpans[activeSpanIdx].premiumRequests += cost;
                }
            }
        } else if (etype == "session.usage_checkpoint") {
            if (auto n = data->get("totalNanoAiu"); n && n->isNumber())
                lastCheckpointNano = n->intOr();
            if (auto p = data->get("totalPremiumRequests"); p && p->isNumber())
                lastCheckpointReq = p->doubleOr();
            checkpointAfterShutdown = !shutdownLine.empty();
        } else if (etype == "session.compaction_complete") {
            if (!data->get("success") || data->get("success")->boolOr(true))
                sf.compactions++;
        } else if (etype == "session.shutdown") {
            shutdownLine = line;
            recsBeforeShutdown = usageRecs.size();
            checkpointAfterShutdown = false;
        }
    });
    JsonDocument shutdownDoc;
    JsonRef shutdownData;
    if (!shutdownLine.empty())
        if (auto root = shutdownDoc.parse(shutdownLine))
            shutdownData = root->get("data");

    if (activeSpanIdx < sf.skillSpans.size()) {
        auto& sp = sf.skillSpans[activeSpanIdx];
        sp.nanoAiu = std::max<std::int64_t>(0, lastCheckpointNano - spanStartNano);
        sp.premiumRequests = std::max(sp.premiumRequests, std::max(0.0, lastCheckpointReq - spanStartReq));
    }

    sf.premiumRequests = lastCheckpointReq;
    sf.nanoAiu = lastCheckpointNano;

    // Span tokens come only from per-request usage_record events, so without any the span's tokens
    // are unknown, not zero.
    if (usageRecs.empty())
        for (auto& sp : sf.skillSpans)
            sp.usageGap = "Copilot wrote no per-request session.usage_record events, so tokens cannot be attributed to this skill's span";
    // session-store.db (assistant_usage_events) is not read: on 2026-10-20 all 8 sessions with rows
    // there also had a session.shutdown carrying the same totals, so it added no data.
    if (!shutdownData && usageRecs.empty())
        sf.usageGap = "Copilot wrote no session.shutdown or session.usage_record events for this session (typically one that was never closed); only nano-AIU checkpoints exist";

    if (shutdownData) {
        if (!checkpointAfterShutdown) {
            if (auto p = shutdownData->get("totalPremiumRequests"); p && p->isNumber())
                sf.premiumRequests = p->doubleOr();
            if (auto n = shutdownData->get("totalNanoAiu"); n && n->isNumber())
                sf.nanoAiu = n->intOr();
        }
        if (auto am = shutdownData->get("agentMetrics"); am && am->isObject() && am->size() > 0) {
            for (auto [agentKey, aVal] : am->members()) {
                if (!aVal.isObject())
                    continue;
                TokenUsage aUsage;
                std::int64_t aTurns = 0;
                std::int64_t aNano = 0;
                std::string aModel;
                if (auto mm = aVal.get("modelMetrics"); mm && mm->isObject()) {
                    for (auto [mName, mData] : mm->members()) {
                        aModel = mName;
                        // Per-agent nano-AIU lives here. shutdown.accountingSnapshot (newer Copilot
                        // versions) was checked and carries the same totals as the top-level fields
                        // in every session on this machine (2026-10-20), so it is not read.
                        if (auto n = mData.get("totalNanoAiu"); n && n->isNumber())
                            aNano += n->intOr();
                        if (auto reqs = mData.get("requests"); reqs && reqs->isObject())
                            if (auto c = reqs->get("count"); c && c->isNumber())
                                aTurns += c->intOr();
                        JsonRef td = mData.get("tokenDetails");
                        JsonRef u = mData.get("usage");
                        TokenUsage fromUsage = (u && u->isObject()) ? usageFromObject(u) : TokenUsage{};
                        if (td && td->isObject()) {
                            aUsage.add(usageFromTokenDetails(td, fromUsage.reasoningTokens));
                        } else if (u && u->isObject()) {
                            aUsage.add(fromUsage);
                        }
                    }
                }
                if (agentKey == "main") {
                    sf.usage.add(aUsage);
                } else {
                    auto& sr = subById[std::string(agentKey)];
                    if (sr.agentId.empty()) {
                        sr.agentId = agentKey;
                        sr.agentType = aVal.get("agentName") ? std::string(aVal.get("agentName")->strOr("general-purpose")) : "general-purpose";
                    }
                    if (aTurns > 0)
                        sr.turns = aTurns;
                    if (!aModel.empty())
                        sr.model = aModel;
                    if (auto d = aVal.get("totalApiDurationMs"); d && d->isNumber())
                        sr.durationMs = d->intOr();
                    sr.usage = aUsage;
                    sr.nanoAiu = aNano;
                }
            }
        } else if (auto td = shutdownData->get("tokenDetails"); td && td->isObject()) {
            sf.usage = usageFromTokenDetails(td, 0);
        }
    } else if (!usageRecs.empty()) {
        sf.premiumRequests = 0.0;
        for (const auto& r : usageRecs)
            sf.premiumRequests += r.premiumReq;
    }
    // Records the shutdown does not cover: all of them without one, else those after it.
    for (std::size_t i = shutdownData ? recsBeforeShutdown : 0; i < usageRecs.size(); ++i) {
        const UsageRec& r = usageRecs[i];
        if (r.agentId.empty()) {
            sf.usage.add(r.usage);
            continue;
        }
        auto& sr = subById[r.agentId];
        if (sr.agentId.empty()) {
            sr.agentId = r.agentId;
            sr.agentType = "general-purpose";
        }
        sr.usage.add(r.usage);
    }

    // subagent.completed's totalTokens is the fallback for a subagent with neither metrics nor
    // records: it is one number, kept as input.
    for (auto& [aid, sr] : subById) {
        if (sr.usage.totalTokens() == 0)
            if (auto it = completedTokens.find(aid); it != completedTokens.end())
                sr.usage.inputTokens = it->second;
        sf.subagentUsage.add(sr.usage);
        sf.subagentRuns.push_back(sr);
    }
    // Only per-request records carry a time and model; settleDayModelSplit drops the split when
    // they do not cover the shutdown's totals.
    for (const auto& r : usageRecs)
        sf.dayModelUsage[{ r.day, r.model }].add(r.usage);

    sf.outputTokens = sf.usage.outputTokens + sf.subagentUsage.outputTokens;
    sf.durationMs = spanMs(sf.startedAt, sf.endedAt);
    if (!sf.durationMs && shutdownData)
        if (auto d = shutdownData->get("totalApiDurationMs"); d && d->isNumber())
            sf.durationMs = d->intOr();
    sf.activeMs = activeMsOf(marks);
    sf.projectPath = cwd;
    if (collectEpisodes) {
        for (const auto& [aid, tl] : timelines) {
            auto eps = extractEpisodesFromTimeline(tl);
            sf.episodes.insert(sf.episodes.end(), std::make_move_iterator(eps.begin()), std::make_move_iterator(eps.end()));
        }
        std::sort(sf.episodes.begin(), sf.episodes.end(), [](const Episode& a, const Episode& b) {
            return a.timestamp < b.timestamp;
        });
    }

    return { cwd, std::move(sf) };
}

// --- Adapter 3: VS Code Native Chat ---

std::optional<std::string> skillNameFromPath(std::string_view fp)
{
    std::string norm = slashes(std::string(fp));
    if (!norm.ends_with("/SKILL.md") && norm != "SKILL.md")
        return std::nullopt;
    auto slash = norm.rfind('/');
    if (slash == std::string::npos || slash == 0)
        return std::string("SKILL");
    auto prev = norm.rfind('/', slash - 1);
    return prev == std::string::npos ? norm.substr(0, slash) : norm.substr(prev + 1, slash - prev - 1);
}

// Applies one entry of a VS Code chat session log (chatSessions/*.jsonl) to doc as VS Code's own
// reader does (`read`, `_applySet` and `_applyPush` in workbench.desktop.main.js, November 2026
// build): kind 0 makes v the document; 1 sets the value at path k to v; 2 truncates the array at k
// to length i when i is present, then appends v's items; 3 deletes the value at k. k: object keys
// and array indices from the root. Returns false for an entry that VS Code's writer never produces
// and its reader cannot apply (an unknown kind, a path through a missing value, an index past the
// end), after which the log is unreadable.
bool applyChatLogEntry(JsonValue& doc, JsonRef entry)
{
    std::int64_t kind = entry.get("kind") ? entry.get("kind")->intOr(-1) : -1;
    JsonRef v = entry.get("v");
    if (kind == 0) {
        doc = v ? v.toValue() : JsonValue{};
        return true;
    }
    JsonRef k = entry.get("k");
    if (kind < 1 || kind > 3 || !k || !k->isArray())
        return false;
    if (k->size() == 0)
        return kind == 1; // VS Code ignores a set at the root
    // node's member or element named by key, or null when there is none.
    auto child = [](JsonValue& node, JsonRef key) -> JsonValue* {
        if (key.isString())
            return node.getMut(key.str());
        if (key.isNumber() && node.isArray() && key.intOr(-1) >= 0 &&
            static_cast<std::uint64_t>(key.intOr()) < node.arrVal.size())
            return &node.arrVal[static_cast<std::size_t>(key.intOr())];
        return nullptr;
    };
    JsonValue* parent = &doc;
    for (std::size_t i = 0; i + 1 < k->size(); ++i)
        if (!(parent = child(*parent, k->at(i))))
            return false;
    JsonRef last = k->at(k->size() - 1);

    if (kind == 3) {
        if (last.isString() && parent->isObject()) {
            for (std::size_t i = 0; i < parent->objKeys.size(); ++i)
                if (parent->objKeys[i] == last.str()) {
                    parent->objKeys.erase(parent->objKeys.begin() + static_cast<std::ptrdiff_t>(i));
                    parent->objVals.erase(parent->objVals.begin() + static_cast<std::ptrdiff_t>(i));
                    break;
                }
        } else if (JsonValue* slot = child(*parent, last)) {
            *slot = JsonValue{}; // an array element set to undefined, written as null
        }
        return true;
    }
    JsonValue* slot = child(*parent, last);
    if (!slot) {
        if (last.isString() && parent->isObject())
            parent->setKey(std::string(last.str()), JsonValue{});
        else if (last.isNumber() && parent->isArray() && last.intOr(-1) == static_cast<std::int64_t>(parent->arrVal.size()))
            parent->arrVal.emplace_back();
        else
            return false;
        slot = child(*parent, last);
    }
    if (kind == 1) {
        *slot = v ? v.toValue() : JsonValue{};
        return true;
    }
    if (slot->isNull())
        slot->kind = JsonValue::Kind::array;
    if (!slot->isArray())
        return false;
    if (JsonRef len = entry.get("i")) {
        if (!len->isNumber() || len->intOr(-1) < 0 || static_cast<std::uint64_t>(len->intOr()) > slot->arrVal.size())
            return false;
        slot->arrVal.resize(static_cast<std::size_t>(len->intOr()));
    }
    if (v && v->isArray())
        for (JsonRef item : v->items())
            slot->arrVal.push_back(item.toValue());
    return true;
}

std::optional<SessionFacts> parseVscodeChatSession(const fs::path& jsonlPath, const EvidenceOptions& episodeOpts = {})
{
    const bool collectEpisodes = episodeOpts.enabled;
    auto bytes = mapFile(toUtf8(jsonlPath)); // mapped: readFile's zero-fill and copy were 10% of forge retro
    if (!bytes)
        return std::nullopt;

    std::string sessionId = toUtf8(jsonlPath.stem());
    std::optional<std::int64_t> creationMs;
    std::map<int, JsonValue> reqs;

    // Tool invocations among the requests' response parts, by toolCallId. Only these hold a
    // terminal command's exit code and a subagent's own calls (subAgentInvocationId).
    struct ResponsePart {
        std::string toolId;
        bool subagent = false;
        bool terminal = false;
        bool powershell = false;
        std::string command;
        std::optional<std::int64_t> exitCode;
    };
    std::unordered_map<std::string, ResponsePart> parts;
    std::map<int, std::vector<std::string>> partOrder; // request index -> toolCallIds, first seen first
    std::map<int, std::string> preToolText;
    std::map<int, std::string> postToolText;
    auto scanParts = [&](int reqIdx, const JsonValue* response) {
        if (!response || !response->isArray())
            return;
        bool sawTool = false;
        std::set<std::string> seenPre, seenPost; // a text part repeated in one response is kept once
        for (const JsonValue& part : response->arrVal) {
            const JsonValue* idV = part.get("toolCallId");
            if (!idV || !idV->isString() || idV->strVal.empty()) {
                if (collectEpisodes && part.isObject()) {
                    std::string_view kind = part.get("kind") ? part.get("kind")->strOr() : "";
                    if (kind.empty() || kind == "markdownContent") {
                        std::string_view val;
                        if (const JsonValue* v = part.get("value")) {
                            if (v->isString())
                                val = v->strVal;
                            else if (const JsonValue* inner = v->get("value"); inner && inner->isString())
                                val = inner->strVal;
                        }
                        if (!trim(val).empty()) {
                            std::string s(val);
                            if (!sawTool || !seenPre.count(s)) {
                                if ((sawTool ? seenPost : seenPre).insert(s).second) {
                                    auto& acc = sawTool ? postToolText[reqIdx] : preToolText[reqIdx];
                                    if (!acc.empty())
                                        acc.push_back('\n');
                                    acc.append(s);
                                }
                            }
                        }
                    }
                }
                continue;
            }
            if (collectEpisodes)
                sawTool = true;
            auto [it, inserted] = parts.try_emplace(idV->strVal);
            if (inserted)
                partOrder[reqIdx].push_back(idV->strVal);
            ResponsePart& p = it->second;
            if (const JsonValue* t = part.get("toolId"); t && t->isString())
                p.toolId = t->strVal;
            if (const JsonValue* s = part.get("subAgentInvocationId"); s && s->isString() && !s->strVal.empty())
                p.subagent = true;
            const JsonValue* tsd = part.get("toolSpecificData");
            if (!tsd || !tsd->get("kind") || tsd->get("kind")->strOr() != "terminal")
                continue;
            p.terminal = true;
            if (const JsonValue* lang = tsd->get("language"); lang && lang->isString())
                p.powershell = lang->strVal == "pwsh" || lang->strVal == "powershell";
            if (const JsonValue* cl = tsd->get("commandLine"))
                if (const JsonValue* o = cl->get("original"); o && o->isString())
                    p.command = o->strVal;
            if (const JsonValue* st = tsd->get("terminalCommandState"))
                if (const JsonValue* code = st->get("exitCode"); code && code->isNumber())
                    p.exitCode = code->intOr();
        }
    };

    // The log is replayed whole and only its final state read: reading its entries one by one
    // without the truncation (i) VS Code applies counted a replaced request twice and shifted every
    // later request's updates onto its neighbour (measured on this machine's 46 chat logs: 3 had
    // such entries, 249 requests read instead of 246).
    JsonValue doc;
    bool readable = true;
    forEachJsonObject(bytes->bytes(), [&](JsonRef obj, std::string_view) {
        readable = readable && applyChatLogEntry(doc, obj);
    });
    if (!readable)
        return std::nullopt;
    if (const JsonValue* sid = doc.get("sessionId"); sid && sid->isString() && !sid->strVal.empty())
        sessionId = sid->strVal;
    if (const JsonValue* cd = doc.get("creationDate"); cd && cd->isNumber())
        creationMs = cd->intOr();
    if (JsonValue* rlist = doc.getMut("requests"); rlist && rlist->isArray())
        for (std::size_t i = 0; i < rlist->arrVal.size(); ++i)
            if (rlist->arrVal[i].isObject()) {
                scanParts(static_cast<int>(i), rlist->arrVal[i].get("response"));
                reqs[static_cast<int>(i)] = std::move(rlist->arrVal[i]);
            }

    if (reqs.empty())
        return std::nullopt;

    SessionFacts sf;
    sf.sessionId = sessionId;
    sf.source = "vscode-chat";
    std::optional<std::int64_t> firstMs = creationMs;
    std::optional<std::int64_t> lastMs = creationMs;
    std::int64_t elapsedTotalMs = 0;
    std::int64_t activeTotalMs = 0; // each request is one prompt's agent time, resulted or not
    std::vector<TimelineEvent> timeline;

    for (const auto& [idx, r] : reqs) {
        if (!r.isObject())
            continue;
        std::int64_t tsMs = r.get("timestamp") ? r.get("timestamp")->intOr() : 0;
        std::int64_t respMs = r.get("responseTimestamp") ? r.get("responseTimestamp")->intOr() : 0;
        std::int64_t elapsedMs = r.get("elapsedMs") ? r.get("elapsedMs")->intOr() : 0;
        if (tsMs > 0) {
            if (!firstMs || tsMs < *firstMs)
                firstMs = tsMs;
            std::int64_t endCand = respMs > 0 ? respMs : (tsMs + elapsedMs);
            if (!lastMs || endCand > *lastMs)
                lastMs = endCand;
            activeTotalMs += std::max<std::int64_t>(0, endCand - tsMs);
        } else {
            activeTotalMs += elapsedMs;
        }
        elapsedTotalMs += elapsedMs;

        if (auto* msg = r.get("message"); msg && msg->isObject()) {
            std::string_view mtext = msg->get("text") ? trim(msg->get("text")->strOr()) : "";
            if (mtext.starts_with("/")) {
                auto sp = mtext.find_first_of(" \t\r\n");
                std::string_view cmd = mtext.substr(1, sp == std::string_view::npos ? mtext.size() - 1 : sp - 1);
                if (!cmd.empty())
                    sf.commands[std::string(cmd)]++;
            } else if (collectEpisodes && !mtext.empty()) {
                TimelineEvent te;
                te.kind = TimelineEvent::Kind::userPrompt;
                te.ts = tsMs > 0 ? msToIso(tsMs) : std::string();
                te.text = std::string(mtext);
                timeline.push_back(std::move(te));
            }
        }

        const JsonValue* res = r.get("result");
        const JsonValue* meta = (res && res->isObject()) ? res->get("metadata") : nullptr;

        std::int64_t pTok = r.get("promptTokens") ? r.get("promptTokens")->intOr() : ((meta && meta->isObject() && meta->get("promptTokens")) ? meta->get("promptTokens")->intOr() : 0);
        std::int64_t cTok = r.get("completionTokens") ? r.get("completionTokens")->intOr() : ((meta && meta->isObject() && meta->get("outputTokens")) ? meta->get("outputTokens")->intOr() : 0);
        double cred = r.get("copilotCredits") ? r.get("copilotCredits")->doubleOr() : 0.0;

        const JsonValue* tcr = (meta && meta->isObject()) ? meta->get("toolCallRounds") : nullptr;
        bool hasTcr = tcr && tcr->isArray() && !tcr->arrVal.empty();
        bool hasRes = res && res->isObject() && !res->objKeys.empty();

        // Tool calls: each in toolCallRounds (its id is a response part's toolCallId plus
        // "__vscode-<n>", measured), then each response part no round lists. A call with a part is
        // named by the part's toolId, so one tool keeps one name whichever lists it.
        std::string reqTs = tsMs > 0 ? msToIso(tsMs) : std::string();
        if (collectEpisodes) {
            if (auto it = preToolText.find(idx); it != preToolText.end() && !it->second.empty()) {
                TimelineEvent te;
                te.kind = TimelineEvent::Kind::assistantText;
                te.ts = reqTs;
                te.text = it->second;
                timeline.push_back(std::move(te));
            }
        }
        std::set<std::string> listed;
        auto applyPart = [](ToolCall& call, const ResponsePart& part) {
            if (!part.toolId.empty())
                call.tool = part.toolId;
            call.isSubagent = part.subagent;
            if (part.terminal) {
                call.isShell = true;
                call.powershell = part.powershell;
                if (!part.command.empty())
                    call.command = part.command;
                call.exitCode = part.exitCode;
            }
        };
        if (hasTcr)
            for (const auto& rnd : tcr->arrVal)
                if (const JsonValue* tcalls = rnd.get("toolCalls"); tcalls && tcalls->isArray())
                    for (const auto& tc : tcalls->arrVal) {
                        if (!tc.isObject())
                            continue;
                        ToolCall call;
                        call.tool = tc.get("name") ? std::string(tc.get("name")->strOr("?")) : "?";
                        call.id = tc.get("id") ? std::string(tc.get("id")->strOr()) : std::string();
                        call.timestamp = reqTs;
                        if (call.tool == "run_in_terminal") {
                            call.isShell = true;
                            if (auto* a = tc.get("arguments"); a && a->isString())
                                if (auto args = parseJson(a->strVal); args && args->get("command"))
                                    call.command = args->get("command")->strOr();
                        }
                        std::string key = call.id.substr(0, call.id.find("__vscode-"));
                        if (auto it = parts.find(key); !key.empty() && it != parts.end()) {
                            listed.insert(key);
                            applyPart(call, it->second);
                        }
                        if (!searchToolArgument(call.tool).empty()) {
                            std::optional<JsonValue> args;
                            if (auto* a = tc.get("arguments"); a && a->isString())
                                args = parseJson(a->strVal);
                            call.patterns = searchToolPatterns(call.tool, args ? &*args : nullptr);
                        }
                        if (collectEpisodes) {
                            TimelineEvent te;
                            te.kind = TimelineEvent::Kind::toolCall;
                            te.ts = call.timestamp;
                            te.tool = call.tool;
                            te.isSubagent = call.isSubagent;
                            te.isShell = call.isShell;
                            te.powershell = call.powershell;
                            te.command = call.command;
                            te.exitCode = call.exitCode;
                            if (auto* a = tc.get("arguments"); a && a->isString() && !a->strVal.empty()) {
                                if (auto args = parseJson(a->strVal); args && args->isObject()) {
                                    std::string_view fp = args->get("filePath") ? args->get("filePath")->strOr() : (args->get("path") ? args->get("path")->strOr() : "");
                                    if (!fp.empty())
                                        te.filePath = std::string(fp);
                                }
                            }
                            timeline.push_back(std::move(te));
                        }
                        sf.toolCalls.push_back(std::move(call));
                    }
        if (auto order = partOrder.find(idx); order != partOrder.end())
            for (const auto& key : order->second)
                if (!listed.count(key)) {
                    ToolCall call;
                    call.id = key;
                    call.timestamp = reqTs;
                    applyPart(call, parts[key]);
                    if (call.tool.empty())
                        call.tool = "?";
                    call.patterns = searchToolPatterns(call.tool, static_cast<const JsonValue*>(nullptr)); // no arguments kept
                    if (collectEpisodes) {
                        TimelineEvent te;
                        te.kind = TimelineEvent::Kind::toolCall;
                        te.ts = call.timestamp;
                        te.tool = call.tool;
                        te.isSubagent = call.isSubagent;
                        te.isShell = call.isShell;
                        te.powershell = call.powershell;
                        te.command = call.command;
                        te.exitCode = call.exitCode;
                        timeline.push_back(std::move(te));
                    }
                    sf.toolCalls.push_back(std::move(call));
                }
        if (collectEpisodes) {
            if (auto it = postToolText.find(idx); it != postToolText.end() && !it->second.empty()) {
                TimelineEvent te;
                te.kind = TimelineEvent::Kind::assistantText;
                te.ts = respMs > 0 ? msToIso(respMs) : reqTs;
                te.text = it->second;
                timeline.push_back(std::move(te));
            }
        }

        if (pTok == 0 && cTok == 0 && !hasTcr && !hasRes)
            continue;

        sf.turns++;
        sf.usage.inputTokens += pTok;
        sf.usage.outputTokens += cTok;
        sf.copilotCredits += cred;

        std::string model = (meta && meta->isObject() && meta->get("resolvedModel"))
                                ? std::string(meta->get("resolvedModel")->strOr())
                                : (r.get("modelId") ? std::string(r.get("modelId")->strOr()) : "");
        if (!model.empty())
            sf.models[model]++;
        sf.dayModelUsage[{ reqTs.substr(0, 10), model }].add(TokenUsage{ pTok, cTok, 0, 0, 0 });

        std::vector<std::string> turnSkills;
        std::int64_t turnToolCalls = 0;
        std::int64_t turnSubagents = 0;

        if (hasTcr) {
            for (const auto& rnd : tcr->arrVal) {
                if (!rnd.isObject())
                    continue;
                if (auto* th = rnd.get("thinking")) {
                    sf.thinkingBlocks++;
                    std::string thText;
                    if (th->isString())
                        thText = th->strVal;
                    else if (th->isArray()) {
                        for (const auto& item : th->arrVal)
                            if (item.isString())
                                thText += item.strVal;
                    } else if (th->isObject()) {
                        if (auto* tv = th->get("text"); tv && tv->isString())
                            thText = tv->strVal;
                    }
                    if (!trim(thText).empty())
                        sf.nonemptyThinkingBlocks++;
                }
                const JsonValue* tcalls = rnd.get("toolCalls");
                if (!tcalls || !tcalls->isArray())
                    continue;
                for (const auto& tc : tcalls->arrVal) {
                    if (!tc.isObject())
                        continue;
                    std::string tname = tc.get("name") ? std::string(tc.get("name")->strOr("?")) : "?";
                    sf.toolCounts[tname]++;
                    turnToolCalls++;

                    std::optional<JsonValue> parsedArgs;
                    const JsonValue* argsObj = tc.get("arguments");
                    if (argsObj && argsObj->isString() && !argsObj->strVal.empty()) {
                        parsedArgs = parseJson(argsObj->strVal);
                        argsObj = parsedArgs ? &*parsedArgs : nullptr;
                    }
                    if (argsObj && !argsObj->isObject())
                        argsObj = nullptr;

                    if ((tname == "apply_patch" || tname == "insert_edit_into_file" ||
                         tname == "replace_string_in_file" || tname == "multi_replace_string_in_file" ||
                         tname == "create_file") &&
                        argsObj) {
                        std::string_view fp = argsObj->get("filePath") ? argsObj->get("filePath")->strOr() : (argsObj->get("path") ? argsObj->get("path")->strOr() : "");
                        if (!fp.empty())
                            sf.filesTouched[std::string(fp)]++;
                    } else if (tname == "read_file" && argsObj) {
                        std::string_view fp = argsObj->get("filePath") ? argsObj->get("filePath")->strOr() : "";
                        if (auto sk = skillNameFromPath(fp)) {
                            sf.skills[*sk]++;
                            turnSkills.push_back(*sk);
                        }
                    } else if (tname == "runSubagent" || tname == "execution_subagent" || tname == "explore_subagent") {
                        std::string ag = tname;
                        if (argsObj) {
                            if (auto* an = argsObj->get("agentName"); an && an->isString() && !an->strVal.empty())
                                ag = an->strVal;
                            else if (auto* st = argsObj->get("subagent_type"); st && st->isString() && !st->strVal.empty())
                                ag = st->strVal;
                        }
                        sf.agents[ag]++;
                        turnSubagents++;
                        SubagentRun sr;
                        sr.agentId = tc.get("id") ? std::string(tc.get("id")->strOr()) : ("sub-" + std::to_string(sf.subagentRuns.size()));
                        sr.agentType = ag;
                        sr.model = model;
                        sr.turns = 1;
                        sf.subagentRuns.push_back(std::move(sr));
                    }
                }
            }
        }

        if (!turnSkills.empty()) {
            std::int64_t nSk = static_cast<std::int64_t>(turnSkills.size());
            for (const auto& sk : turnSkills) {
                SkillSpan sp;
                sp.name = sk;
                sp.turns = 1;
                sp.toolCalls = turnToolCalls / nSk;
                sp.subagents = turnSubagents / nSk;
                sp.usage.inputTokens = pTok / nSk;
                sp.usage.outputTokens = cTok / nSk;
                sp.copilotCredits = cred / static_cast<double>(nSk);
                sf.skillSpans.push_back(std::move(sp));
            }
        }
    }

    if (sf.turns == 0)
        return std::nullopt;

    if (firstMs)
        sf.startedAt = msToIso(*firstMs);
    if (lastMs)
        sf.endedAt = msToIso(*lastMs);
    if (firstMs && lastMs && *lastMs >= *firstMs)
        sf.durationMs = *lastMs - *firstMs;
    else if (elapsedTotalMs > 0)
        sf.durationMs = elapsedTotalMs;
    if (activeTotalMs > 0)
        sf.activeMs = activeTotalMs;
    sf.outputTokens = sf.usage.outputTokens;
    sf.copilotCredits = std::round(sf.copilotCredits * 10000.0) / 10000.0;
    if (collectEpisodes)
        sf.episodes = extractEpisodesFromTimeline(timeline);
    return sf;
}

// --- Multi-Store Session Collector ---

// Whether file was last written before since (an ISO timestamp; empty: never). No event in a
// transcript is newer than the file's last write, so such a file holds no session inside the window
// and need not be read: most of the Copilot history is older than a --since week.
bool lastWrittenBefore(const fs::path& file, std::string_view since)
{
    if (since.empty())
        return false;
    std::error_code ec;
    auto written = fs::last_write_time(file, ec);
    if (ec)
        return false;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::clock_cast<std::chrono::system_clock>(written).time_since_epoch())
                  .count();
    return msToIso(ms) < since;
}

// Calls onDirectory(dir) for each directory below root, which returns false to skip what lies below
// dir, and onFile(file) for each regular file. Links to directories are not followed, so a link
// cannot loop the walk; an unreadable directory is skipped.
template <typename D, typename F>
void walkTree(const fs::path& root, D&& onDirectory, F&& onFile)
{
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_directory(ec)) {
            if (!onDirectory(it->path()))
                it.disable_recursion_pending();
        } else if (it->is_regular_file(ec)) {
            onFile(it->path());
        }
    }
}

// The --tools and --sessions host name for a session's source.
std::string_view toolHost(std::string_view source)
{
    if (source == "claude-code")
        return "claude";
    if (source == "vscode-chat")
        return "vscode";
    return "copilot"; // copilot-cli and vscode-agent, both written by Copilot to ~/.copilot
}

// Keeps sf's split of tokens by day and model only when it adds up to the session's tokens, main
// agent and subagents; otherwise empties it and says why. Claude Code and VS Code Chat add each
// turn to both, so only Copilot can differ: its totals come from session.shutdown, its split from
// per-request session.usage_record events, and of this machine's 49 sessions with a shutdown
// (2026-12-08) 14 had no record before it and 6 had records 0.3-2.7% short of it.
void settleDayModelSplit(SessionFacts& sf)
{
    TokenUsage split;
    for (const auto& [key, usage] : sf.dayModelUsage)
        split.add(usage);
    TokenUsage total = sf.usage;
    total.add(sf.subagentUsage);
    if (split.inputTokens == total.inputTokens && split.cacheReadTokens == total.cacheReadTokens &&
        split.cacheCreationTokens == total.cacheCreationTokens && split.outputTokens == total.outputTokens)
        return;
    sf.dayModelUsage.clear();
    sf.dayModelGap = "the per-request token counts (Copilot session.usage_record events) do not add up to the "
                     "session's totals (session.shutdown), so tokens cannot be split by day and model";
}

std::vector<SessionFacts> collectAllSessions(
    std::string_view projectPath,
    std::string_view projectName,
    std::string_view since,
    std::string_view until,
    std::string_view claudeProjectsDir,
    std::string_view copilotDir,
    std::string_view vscodeStorageDir,
    std::string_view sourceFilter,
    bool allProjects = false,
    const EvidenceOptions& episodeOpts = {})
{
    // Transcripts are listed in a fixed order and parsed on all cores, each worker writing only its
    // own slot; sessions are kept in list order, so the result does not depend on scheduling.
    enum class Host { claude,
                      copilot,
                      vscode };
    struct Transcript {
        Host host;
        fs::path path;
        std::string folderUri; // vscode: the workspace's folder, which the transcript does not name
    };
    std::vector<Transcript> transcripts;
    std::error_code ec;
    // Each root may hold its host's layout at any depth (copied trees, a folder per machine): the
    // walks below find the layout wherever it sits, and a session found twice is read once.
    auto addSorted = [&](Host host, std::vector<std::pair<fs::path, std::string>> found) {
        std::sort(found.begin(), found.end());
        for (auto& [path, folderUri] : found)
            transcripts.push_back({ host, std::move(path), std::move(folderUri) });
    };

    if (sourceFilter == "all" || sourceFilter == "claude") {
        // <project dir>/<session>.jsonl, the project dir named encodedCwd of the project unless
        // allProjects. `subagents` directories are skipped: parseClaudeSession attaches them to
        // their session.
        fs::path cRoot = claudeProjectsDir.empty() ? (homeDir() / ".claude" / "projects") : fromUtf8(claudeProjectsDir);
        const fs::path projectDir = fromUtf8(encodedCwd(projectPath));
        std::vector<std::pair<fs::path, std::string>> found;
        walkTree(
            cRoot, [](const fs::path& dir) { return dir.filename() != "subagents"; },
            [&](const fs::path& file) {
                if (file.extension() == ".jsonl" && (allProjects || file.parent_path().filename() == projectDir) &&
                    !lastWrittenBefore(file, since))
                    found.emplace_back(file, std::string());
            });
        addSorted(Host::claude, std::move(found));
    }

    if (sourceFilter == "all" || sourceFilter == "copilot") {
        // session-state/<session>/events.jsonl
        fs::path copRoot = copilotDir.empty() ? (homeDir() / ".copilot") : fromUtf8(copilotDir);
        std::vector<std::pair<fs::path, std::string>> found;
        walkTree(
            copRoot,
            [&](const fs::path& dir) {
                if (dir.filename() != "session-state")
                    return true;
                for (const auto& entry : fs::directory_iterator(dir, ec))
                    if (fs::path ef = entry.path() / "events.jsonl";
                        entry.is_directory() && !toUtf8(entry.path().filename()).starts_with(".") &&
                        fs::is_regular_file(ef, ec) && !lastWrittenBefore(ef, since))
                        found.emplace_back(std::move(ef), std::string());
                return false;
            },
            [](const fs::path&) {});
        addSorted(Host::copilot, std::move(found));
    }

    const std::string targetNorm = normPathCompare(projectPath);
    if (sourceFilter == "all" || sourceFilter == "vscode") {
        fs::path vscRoot;
        if (!vscodeStorageDir.empty())
            vscRoot = fromUtf8(vscodeStorageDir);
        else {
#ifdef _WIN32
            std::string appdata = envVar("APPDATA");
            fs::path base = appdata.empty() ? (homeDir() / "AppData" / "Roaming") : fromUtf8(appdata);
            vscRoot = base / "Code" / "User" / "workspaceStorage";
#else
            vscRoot = homeDir() / ".config" / "Code" / "User" / "workspaceStorage";
#endif
        }
        // <workspace>/workspace.json beside <workspace>/chatSessions/*.jsonl; nothing below a
        // workspace is walked.
        std::vector<std::pair<fs::path, std::string>> found;
        walkTree(
            vscRoot,
            [&](const fs::path& wd) {
                fs::path wj = wd / "workspace.json";
                if (!fs::is_regular_file(wj, ec))
                    return true;
                fs::path cs = wd / "chatSessions";
                if (!fs::is_directory(cs, ec))
                    return false;
                auto wbytes = readFile(toUtf8(wj));
                auto wobj = wbytes ? parseJson(*wbytes) : std::nullopt;
                if (!wobj || !wobj->isObject())
                    return false;
                std::string_view folderUri = wobj->get("folder") ? wobj->get("folder")->strOr() : "";
                if (!allProjects && (folderUri.empty() || normPathCompare(uriToPath(folderUri)) != targetNorm))
                    return false;
                for (const auto& ce : fs::directory_iterator(cs, ec))
                    if (ce.is_regular_file() && ce.path().extension() == ".jsonl" && !lastWrittenBefore(ce.path(), since))
                        found.emplace_back(ce.path(), std::string(folderUri));
                return false;
            },
            [](const fs::path&) {});
        addSorted(Host::vscode, std::move(found));
    }

    auto inWindow = [&](const SessionFacts& s) -> bool {
        std::string_view ref = !s.endedAt.empty() ? std::string_view(s.endedAt) : std::string_view(s.startedAt);
        if (!ref.empty() && !since.empty() && ref < since)
            return false;
        if (!ref.empty() && !until.empty() && ref > until)
            return false;
        return true;
    };
    auto parse = [&](const Transcript& t) -> std::optional<SessionFacts> {
        switch (t.host) {
        case Host::claude: {
            SessionFacts sf = parseClaudeSession(t.path, episodeOpts);
            if (sf.sessionId.empty() || !inWindow(sf))
                return std::nullopt;
            std::string project = basenameOf(sf.projectPath);
            if (!allProjects && !projectName.empty() && !project.empty() && project != projectName)
                return std::nullopt;
            return sf;
        }
        case Host::copilot: {
            auto [cwd, sfOpt] = parseCopilotSession(t.path, episodeOpts);
            if (!sfOpt || (!allProjects && (cwd.empty() || normPathCompare(cwd) != targetNorm)) || !inWindow(*sfOpt))
                return std::nullopt;
            return std::move(sfOpt);
        }
        case Host::vscode: {
            auto sfOpt = parseVscodeChatSession(t.path, episodeOpts);
            if (!sfOpt || !inWindow(*sfOpt))
                return std::nullopt;
            sfOpt->projectPath = t.folderUri.empty() ? std::string() : uriToPath(t.folderUri);
            return sfOpt;
        }
        }
        return std::nullopt;
    };
    // Largest first, so the biggest transcript is not the last one started: one 242 MB Copilot
    // transcript took 355-376 ms alone, about the whole run's CPU time divided among the cores.
    // Reading it differently did not help (all history, warm, interleaved medians on this laptop):
    // PrefetchVirtualMemory on the mapping 887 -> 908 ms, ReadFile into a reused buffer 898 -> 959
    // ms.
    std::vector<std::uintmax_t> sizes(transcripts.size());
    for (std::size_t i = 0; i < transcripts.size(); ++i) {
        sizes[i] = fs::file_size(transcripts[i].path, ec);
        if (ec)
            sizes[i] = 0;
    }
    std::vector<std::size_t> order(transcripts.size());
    for (std::size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return sizes[a] > sizes[b]; });
    std::vector<std::optional<SessionFacts>> parsed(transcripts.size());
    forEachIndex(order.size(), std::max(1u, std::thread::hardware_concurrency()), [&](std::size_t k) {
        if ((parsed[order[k]] = parse(transcripts[order[k]])))
            settleDayModelSplit(*parsed[order[k]]);
    });
    // A session found more than once (a copy under another folder of the root) is the largest copy:
    // each host only appends to a transcript, so the largest holds the others.
    std::map<std::pair<std::string_view, std::string>, std::size_t> copyOf;
    for (std::size_t i = 0; i < parsed.size(); ++i)
        if (parsed[i])
            if (auto [it, fresh] = copyOf.try_emplace({ toolHost(parsed[i]->source), parsed[i]->sessionId }, i);
                !fresh && sizes[i] > sizes[it->second])
                it->second = i;
    std::vector<SessionFacts> out;
    for (const auto& [key, i] : copyOf)
        out.push_back(std::move(*parsed[i]));

    std::sort(out.begin(), out.end(), [](const SessionFacts& a, const SessionFacts& b) {
        if (a.startedAt != b.startedAt)
            return a.startedAt < b.startedAt;
        return a.sessionId < b.sessionId;
    });
    return out;
}

// --- Tool-call records (`--tools`) ---

// Whether ts lies in the window; a call without a timestamp is kept (its session already is).
bool callInWindow(std::string_view ts, std::string_view since, std::string_view until)
{
    return ts.empty() || ((since.empty() || ts >= since) && (until.empty() || ts <= until));
}

// One JSON line per tool call, keys always present (null when not applicable) so the records group
// and filter as flat rows. Invalid UTF-8 in transcripts becomes U+FFFD. withCommands: false writes
// null instead of command text and search patterns (heads and targets are kept).
void writeToolRecords(Sink out, const std::vector<SessionFacts>& sessions, std::string_view since,
                      std::string_view until, bool withCommands)
{
    std::string buffer;
    for (const auto& s : sessions) {
        std::string project = basenameOf(s.projectPath);
        std::unordered_map<std::string, std::int64_t> targetStreak;
        for (const auto& call : s.toolCalls) {
            CommandSegments seg = call.isShell ? extractHeadsAndTargets(call.command, call.powershell) : CommandSegments{};
            std::optional<std::int64_t> streak;
            if (call.isShell && !seg.targets.empty()) {
                const std::string& primary = seg.targets.front();
                bool failed = call.error.value_or(false) || (call.exitCode && *call.exitCode != 0);
                bool passed = !failed && ((call.exitCode && *call.exitCode == 0) || (call.error && !*call.error));
                if (failed)
                    streak = ++targetStreak[primary];
                else if (passed) {
                    targetStreak[primary] = 0;
                    streak = 0;
                } else {
                    streak = 0;
                }
            }
            if (!callInWindow(call.timestamp, since, until))
                continue;
            JsonWriter json;
            json.beginObject();
            json.key("host").string(toolHost(s.source));
            json.key("sessionId").string(s.sessionId);
            json.key("timestamp");
            call.timestamp.empty() ? json.null() : json.string(call.timestamp);
            json.key("project");
            project.empty() ? json.null() : json.string(project);
            json.key("projectPath");
            s.projectPath.empty() ? json.null() : json.string(s.projectPath);
            json.key("tool").string(call.tool);
            json.key("isSubagent").boolean(call.isSubagent);
            json.key("isShell").boolean(call.isShell);
            json.key("command");
            call.isShell&& withCommands ? json.string(call.command) : json.null();
            json.key("head");
            call.isShell && !seg.heads.empty() ? json.string(seg.heads.front()) : json.null();
            json.key("heads");
            if (call.isShell) {
                json.beginArray();
                for (const auto& h : seg.heads)
                    json.string(h);
                json.endArray();
            } else {
                json.null();
            }
            json.key("target");
            call.isShell && !seg.targets.empty() ? json.string(seg.targets.front()) : json.null();
            json.key("targets");
            if (call.isShell) {
                json.beginArray();
                for (const auto& t : seg.targets)
                    json.string(t);
                json.endArray();
            } else {
                json.null();
            }
            json.key("patterns");
            if (const auto& patterns = call.isShell ? seg.patterns : call.patterns; patterns && withCommands) {
                json.beginArray();
                for (const auto& p : *patterns)
                    json.string(p.text);
                json.endArray();
            } else {
                json.null();
            }
            json.key("failStreak");
            streak ? json.integer(*streak) : json.null();
            json.key("exitCode");
            call.exitCode ? json.integer(*call.exitCode) : json.null();
            json.key("error");
            call.error ? json.boolean(*call.error) : json.null();
            json.endObject();
            buffer += sanitizeUtf8(json.text());
            buffer += '\n';
            if (buffer.size() >= 65536) {
                say(out, buffer);
                buffer.clear();
            }
        }
    }
    say(out, buffer);
}

// The distinct one-word alternatives of a pattern that is a top-level alternation, lowercased. The
// pattern splits at each | outside [ ] and ( ), and also at \| when barAlternates (where \( \) then
// group too, as in a basic regex); each alternative loses ^ and $ anchors, \b \< \> word boundaries
// and one pair of enclosing parentheses, and counts when what is left is 3 or more ASCII letters.
// Empty when the pattern has no top-level alternation.
std::set<std::string> alternativeWords(std::string_view pattern, bool barAlternates)
{
    std::vector<std::string_view> alternatives;
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        char c = pattern[i];
        if (c == '\\' && i + 1 < pattern.size()) {
            char next = pattern[++i];
            if (barAlternates && next == '|' && depth == 0) {
                alternatives.push_back(pattern.substr(start, i - 1 - start));
                start = i + 1;
            } else if (barAlternates && (next == '(' || next == ')')) {
                depth += next == '(' ? 1 : -1;
            }
        } else if (c == '[') { // a ] first in the class, after any ^, is literal
            std::size_t j = i + 1 < pattern.size() && pattern[i + 1] == '^' ? i + 2 : i + 1;
            i = std::min(pattern.find(']', j < pattern.size() && pattern[j] == ']' ? j + 1 : j), pattern.size());
        } else if (c == '(' || c == ')') {
            depth += c == '(' ? 1 : -1;
        } else if (c == '|' && depth == 0) {
            alternatives.push_back(pattern.substr(start, i - start));
            start = i + 1;
        }
    }
    std::set<std::string> words;
    if (alternatives.empty())
        return words;
    alternatives.push_back(pattern.substr(start));
    for (std::string_view a : alternatives) {
        auto unanchor = [&] {
            for (bool more = true; more;) {
                std::size_t before = a.size();
                if (a.starts_with('^'))
                    a.remove_prefix(1);
                if (a.ends_with('$'))
                    a.remove_suffix(1);
                if (a.starts_with("\\b") || a.starts_with("\\<"))
                    a.remove_prefix(2);
                if (a.ends_with("\\b") || a.ends_with("\\>"))
                    a.remove_suffix(2);
                more = a.size() < before;
            }
        };
        unanchor();
        if (a.size() >= 2 && a.front() == '(' && a.back() == ')') {
            a = a.substr(1, a.size() - 2);
            unanchor();
        }
        if (a.size() >= 3 && std::all_of(a.begin(), a.end(), [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); }))
            words.insert(lowered(a));
    }
    return words;
}

// Calls by host and tool (most first), then the top command heads and resolved targets over every
// pipeline segment, then the top pairs of words that one search pattern lists as alternatives
// (alternativeWords), each counted once per distinct pattern text. top: how many heads, targets and
// pairs to list.
void writeToolSummary(Sink out, const std::vector<SessionFacts>& sessions, std::string_view since,
                      std::string_view until, std::size_t top)
{
    struct TargetStats {
        std::int64_t calls = 0;
        std::int64_t fails = 0;
        std::int64_t maxStreak = 0;
    };
    std::map<std::pair<std::string, std::string>, std::int64_t> byTool;
    std::map<std::string, std::int64_t> byHead;
    std::map<std::string, TargetStats> byTarget;
    std::map<std::string, bool> patternTexts; // distinct pattern -> \| separates where it was seen once
    std::int64_t calls = 0, shellCalls = 0, segments = 0;
    for (const auto& s : sessions) {
        std::unordered_map<std::string, std::int64_t> targetStreak;
        for (const auto& call : s.toolCalls) {
            CommandSegments seg = call.isShell ? extractHeadsAndTargets(call.command, call.powershell) : CommandSegments{};
            bool failed = call.error.value_or(false) || (call.exitCode && *call.exitCode != 0);
            bool passed = !failed && ((call.exitCode && *call.exitCode == 0) || (call.error && !*call.error));
            std::int64_t curStreak = 0;
            if (call.isShell && !seg.targets.empty()) {
                const std::string& primary = seg.targets.front();
                if (failed)
                    curStreak = ++targetStreak[primary];
                else if (passed)
                    targetStreak[primary] = 0;
            }
            if (!callInWindow(call.timestamp, since, until))
                continue;
            ++calls;
            byTool[{ std::string(toolHost(s.source)), call.tool }]++;
            if (const auto& patterns = call.isShell ? seg.patterns : call.patterns; patterns)
                for (const auto& p : *patterns) {
                    bool& bar = patternTexts[p.text];
                    bar = bar || p.barAlternates;
                }
            if (!call.isShell)
                continue;
            ++shellCalls;
            for (const auto& head : seg.heads) {
                byHead[sanitizeUtf8(head)]++;
                ++segments;
            }
            for (std::size_t idx = 0; idx < seg.targets.size(); ++idx) {
                std::string tgt = sanitizeUtf8(seg.targets[idx]);
                TargetStats& st = byTarget[tgt];
                st.calls++;
                if (failed && idx == 0) {
                    st.fails++;
                    st.maxStreak = std::max(st.maxStreak, curStreak);
                }
            }
        }
    }
    std::vector<std::pair<std::pair<std::string, std::string>, std::int64_t>> toolRows(byTool.begin(), byTool.end());
    std::sort(toolRows.begin(), toolRows.end(), [](const auto& a, const auto& b) {
        if (a.first.first != b.first.first)
            return a.first.first < b.first.first;
        return a.second != b.second ? a.second > b.second : a.first.second < b.first.second;
    });
    std::vector<std::pair<std::string, std::int64_t>> headRows(byHead.begin(), byHead.end());
    std::sort(headRows.begin(), headRows.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    if (headRows.size() > top)
        headRows.resize(top);

    std::vector<std::pair<std::string, TargetStats>> targetRows(byTarget.begin(), byTarget.end());
    std::sort(targetRows.begin(), targetRows.end(), [](const auto& a, const auto& b) {
        if (a.second.calls != b.second.calls)
            return a.second.calls > b.second.calls;
        if (a.second.fails != b.second.fails)
            return a.second.fails > b.second.fails;
        return a.first < b.first;
    });
    if (targetRows.size() > top)
        targetRows.resize(top);

    std::size_t toolWidth = 4;
    for (const auto& [key, count] : toolRows)
        toolWidth = std::max(toolWidth, key.second.size());
    std::ostringstream text;
    text << calls << " tool calls in " << sessions.size() << " sessions, " << shellCalls << " shell commands with "
         << segments << " command heads\n\n";
    text << std::left << std::setw(8) << "host" << "  " << std::setw(static_cast<int>(toolWidth)) << "tool" << "  calls\n";
    for (const auto& [key, count] : toolRows)
        text << std::setw(8) << key.first << "  " << std::setw(static_cast<int>(toolWidth)) << sanitizeUtf8(key.second)
             << "  " << count << "\n";
    text << "\ntop " << headRows.size() << " command heads (every pipeline segment)\n";
    for (const auto& [head, count] : headRows)
        text << "  " << std::setw(24) << head << "  " << count << "\n";
    if (!targetRows.empty()) {
        std::size_t tgtWidth = 6;
        for (const auto& [tgt, st] : targetRows)
            tgtWidth = std::max(tgtWidth, tgt.size());
        text << "\ntop " << targetRows.size() << " targets (every pipeline segment)\n";
        text << "  " << std::setw(static_cast<int>(tgtWidth)) << "target" << "  calls  fails  maxStreak\n";
        for (const auto& [tgt, st] : targetRows)
            text << "  " << std::setw(static_cast<int>(tgtWidth)) << tgt << "  "
                 << std::setw(5) << st.calls << "  " << std::setw(5) << st.fails << "  " << st.maxStreak << "\n";
    }

    std::map<std::pair<std::string, std::string>, std::int64_t> byPair;
    std::size_t withWords = 0;
    for (const auto& [pattern, bar] : patternTexts) {
        std::set<std::string> words = alternativeWords(pattern, bar);
        if (words.size() < 2)
            continue;
        ++withWords;
        for (auto a = words.begin(); a != words.end(); ++a)
            for (auto b = std::next(a); b != words.end(); ++b)
                byPair[{ *a, *b }]++;
    }
    std::vector<std::pair<std::pair<std::string, std::string>, std::int64_t>> pairRows(byPair.begin(), byPair.end());
    std::stable_sort(pairRows.begin(), pairRows.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    if (pairRows.size() > top)
        pairRows.resize(top);
    text << "\n"
         << patternTexts.size() << " distinct search patterns, " << withWords << " with two or more one-word alternatives\n";
    if (!pairRows.empty()) {
        std::size_t firstWidth = 5, secondWidth = 6;
        for (const auto& [pair, count] : pairRows) {
            firstWidth = std::max(firstWidth, pair.first.size());
            secondWidth = std::max(secondWidth, pair.second.size());
        }
        text << "top " << pairRows.size() << " alternative word pairs (patterns listing both; evidence, not synonyms)\n";
        text << "  " << std::setw(static_cast<int>(firstWidth)) << "first" << "  " << std::setw(static_cast<int>(secondWidth))
             << "second" << "  patterns\n";
        for (const auto& [pair, count] : pairRows)
            text << "  " << std::setw(static_cast<int>(firstWidth)) << pair.first << "  "
                 << std::setw(static_cast<int>(secondWidth)) << pair.second << "  " << count << "\n";
    }
    say(out, text.str());
}

// --- Episode records (`--episodes`) ---

// One JSON line per extracted episode (claim, fail, or correction), flat keys always present (null
// when not applicable). withCommands: false writes command as null.
void writeEpisodeRecords(Sink out, const std::vector<SessionFacts>& sessions, std::string_view since,
                         std::string_view until, bool withCommands)
{
    std::string buffer;
    for (const auto& s : sessions) {
        std::string project = basenameOf(s.projectPath);
        for (const auto& ep : s.episodes) {
            if (!callInWindow(ep.timestamp, since, until))
                continue;
            JsonWriter json;
            json.beginObject();
            json.key("host").string(toolHost(s.source));
            json.key("sessionId").string(s.sessionId);
            json.key("timestamp");
            ep.timestamp.empty() ? json.null() : json.string(ep.timestamp);
            json.key("project");
            project.empty() ? json.null() : json.string(project);
            json.key("projectPath");
            s.projectPath.empty() ? json.null() : json.string(s.projectPath);
            json.key("kind").string(ep.kind);
            json.key("status");
            ep.status.empty() ? json.null() : json.string(ep.status);
            json.key("target");
            ep.target.empty() ? json.null() : json.string(ep.target);
            json.key("command");
            !ep.command.empty() && withCommands ? json.string(ep.command) : json.null();
            json.key("exitCode");
            ep.exitCode ? json.integer(*ep.exitCode) : json.null();
            json.key("streak");
            ep.kind == "fail" ? json.integer(ep.streak) : json.null();
            json.key("isSubagent").boolean(ep.isSubagent);
            json.key("files");
            json.beginArray();
            for (const auto& f : ep.files)
                json.string(f);
            json.endArray();
            json.key("hypothesis");
            ep.hypothesis.empty() ? json.null() : json.string(ep.hypothesis);
            json.key("text");
            ep.text.empty() ? json.null() : json.string(ep.text);
            json.key("evidence");
            ep.evidence.empty() ? json.null() : json.string(ep.evidence);
            json.endObject();
            buffer += sanitizeUtf8(json.text());
            buffer += '\n';
            if (buffer.size() >= 65536) {
                say(out, buffer);
                buffer.clear();
            }
        }
    }
    say(out, buffer);
}

// Tokenizes episode text/target/files into lowercase keywords for cross-session clustering.
std::set<std::string> episodeTokens(const Episode& ep)
{
    static const std::set<std::string, std::less<>> stop = {
        "the", "and", "for", "that", "this", "with", "from", "have", "has", "had", "was", "were",
        "are", "not", "but", "you", "can", "will", "should", "would", "could", "just", "into",
        "your", "they", "them", "then", "than", "when", "what", "which", "where", "there", "here",
        "also", "only", "more", "some", "such", "each", "both", "same", "now", "already", "still",
        "need", "needs", "used", "using", "make", "made", "file", "files", "line", "lines", "code",
        "error", "failed", "exit", "command", "running", "because", "unless", "instead", "actually"
    };
    std::set<std::string> toks;
    auto addWords = [&](std::string_view text) {
        std::string cur;
        auto flush = [&] {
            if (cur.size() >= 3 && !stop.count(cur))
                toks.insert(cur);
            cur.clear();
        };
        for (unsigned char c : text) {
            if (c >= 'A' && c <= 'Z')
                cur.push_back(static_cast<char>(c - 'A' + 'a'));
            else if ((c >= 'a' && c <= 'z') || c == '_')
                cur.push_back(static_cast<char>(c));
            else
                flush();
        }
        flush();
    };
    addWords(ep.hypothesis);
    addWords(ep.text);
    addWords(ep.evidence);
    addWords(ep.target);
    for (const auto& f : ep.files)
        addWords(f);
    return toks;
}

// Prints counts, failing targets, and cross-session repeated hypothesis/friction clusters.
void writeEpisodeSummary(Sink out, const std::vector<SessionFacts>& sessions, std::string_view since,
                         std::string_view until, std::size_t top)
{
    struct Row {
        std::string sessionId;
        const Episode* ep;
        std::set<std::string> tokens;
        std::set<std::string> fileSet;
    };
    std::vector<Row> rows;
    std::int64_t fails = 0, corrections = 0, claims = 0;
    std::int64_t verified = 0, refuted = 0, unverified = 0;
    std::int64_t recovered = 0, unrecovered = 0;

    struct TargetFail {
        std::int64_t fails = 0;
        std::int64_t maxStreak = 0;
        std::int64_t unrecovered = 0;
    };
    std::map<std::string, TargetFail> failTargets;

    for (const auto& s : sessions) {
        for (const auto& ep : s.episodes) {
            if (!callInWindow(ep.timestamp, since, until))
                continue;
            if (ep.kind == "fail") {
                ++fails;
                if (ep.status == "recovered")
                    ++recovered;
                else
                    ++unrecovered;
                TargetFail& tf = failTargets[ep.target];
                tf.fails++;
                tf.maxStreak = std::max(tf.maxStreak, ep.streak);
                if (ep.status != "recovered")
                    tf.unrecovered++;
            } else if (ep.kind == "correction") {
                ++corrections;
            } else if (ep.kind == "claim") {
                ++claims;
                if (ep.status == "verified")
                    ++verified;
                else if (ep.status == "refuted")
                    ++refuted;
                else
                    ++unverified;
            }
            Row r;
            r.sessionId = s.sessionId;
            r.ep = &ep;
            r.tokens = episodeTokens(ep);
            for (const auto& f : ep.files)
                r.fileSet.insert(lowerAscii(f));
            rows.push_back(std::move(r));
        }
    }

    struct Cluster {
        std::vector<std::size_t> members;
        std::set<std::string> sessions;
        std::set<std::string> seedTokens; // fixed seed tokens so growing clusters do not dilute similarity
        std::set<std::string> targets;
        std::set<std::string> files;
        std::int64_t fails = 0;
        std::int64_t corrections = 0;
        std::int64_t refutedClaims = 0;
        std::int64_t unverifiedClaims = 0;
    };
    std::vector<Cluster> clusters;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row& r = rows[i];
        // Verified claims alone are normal workflow, not friction to cluster.
        if (r.ep->kind == "claim" && r.ep->status == "verified")
            continue;
        if (r.tokens.size() < 2)
            continue;
        std::size_t bestCluster = clusters.size();
        double bestScore = 0.0;
        for (std::size_t c = 0; c < clusters.size(); ++c) {
            const Cluster& cl = clusters[c];
            bool sharedAnchor = (!r.ep->target.empty() && cl.targets.count(r.ep->target) > 0);
            if (!sharedAnchor) {
                for (const auto& f : r.fileSet)
                    if (cl.files.count(f)) {
                        sharedAnchor = true;
                        break;
                    }
            }
            std::size_t inter = 0;
            for (const auto& t : r.tokens)
                if (cl.seedTokens.count(t))
                    ++inter;
            if (inter < 2)
                continue;
            std::size_t minSz = std::min(r.tokens.size(), cl.seedTokens.size());
            std::size_t uni = r.tokens.size() + cl.seedTokens.size() - inter;
            double overlap = minSz > 0 ? static_cast<double>(inter) / static_cast<double>(minSz) : 0.0;
            double jaccard = uni > 0 ? static_cast<double>(inter) / static_cast<double>(uni) : 0.0;
            if ((sharedAnchor && inter >= 3 && overlap >= 0.45) || (!sharedAnchor && inter >= 4 && jaccard >= 0.40)) {
                double score = sharedAnchor ? overlap : jaccard;
                if (score > bestScore) {
                    bestScore = score;
                    bestCluster = c;
                }
            }
        }
        bool isNew = bestCluster == clusters.size();
        if (isNew)
            clusters.emplace_back();
        Cluster& dst = clusters[bestCluster];
        if (isNew)
            dst.seedTokens = r.tokens;
        dst.members.push_back(i);
        dst.sessions.insert(r.sessionId);
        if (!r.ep->target.empty())
            dst.targets.insert(r.ep->target);
        dst.files.insert(r.fileSet.begin(), r.fileSet.end());
        if (r.ep->kind == "fail")
            dst.fails++;
        else if (r.ep->kind == "correction")
            dst.corrections++;
        else if (r.ep->kind == "claim") {
            if (r.ep->status == "refuted")
                dst.refutedClaims++;
            else
                dst.unverifiedClaims++;
        }
    }

    std::vector<const Cluster*> recurring;
    for (const auto& cl : clusters)
        if (cl.sessions.size() >= 2)
            recurring.push_back(&cl);
    std::sort(recurring.begin(), recurring.end(), [](const Cluster* a, const Cluster* b) {
        if (a->sessions.size() != b->sessions.size())
            return a->sessions.size() > b->sessions.size();
        if (a->members.size() != b->members.size())
            return a->members.size() > b->members.size();
        return a->targets < b->targets;
    });
    if (recurring.size() > top)
        recurring.resize(top);

    std::ostringstream text;
    text << rows.size() << " episodes in " << sessions.size() << " sessions: "
         << fails << " failures (" << recovered << " recovered, " << unrecovered << " unrecovered), "
         << corrections << " user corrections, "
         << claims << " claims (" << verified << " verified, " << refuted << " refuted, " << unverified << " unverified)\n";

    if (!failTargets.empty()) {
        std::vector<std::pair<std::string, TargetFail>> frows(failTargets.begin(), failTargets.end());
        std::sort(frows.begin(), frows.end(), [](const auto& a, const auto& b) {
            if (a.second.fails != b.second.fails)
                return a.second.fails > b.second.fails;
            return a.first < b.first;
        });
        if (frows.size() > top)
            frows.resize(top);
        std::size_t w = 6;
        for (const auto& [t, tf] : frows)
            w = std::max(w, t.size());
        text << "\ntop failing targets\n";
        text << "  " << std::left << std::setw(static_cast<int>(w)) << "target" << "  fails  maxStreak  unrecovered\n";
        for (const auto& [t, tf] : frows)
            text << "  " << std::setw(static_cast<int>(w)) << sanitizeUtf8(t) << "  "
                 << std::setw(5) << tf.fails << "  " << std::setw(9) << tf.maxStreak << "  " << tf.unrecovered << "\n";
    }

    text << "\ncross-session repeated hypotheses / friction (" << recurring.size() << " clusters)\n";
    if (recurring.empty()) {
        text << "  _none (no cluster spanned >= 2 sessions)_\n";
    } else {
        for (const Cluster* cl : recurring) {
            const Episode* rep = rows[cl->members.front()].ep;
            text << "  - [" << cl->sessions.size() << " sessions, " << cl->members.size() << " episodes]";
            if (!cl->targets.empty()) {
                text << " target=";
                int cnt = 0;
                for (const auto& t : cl->targets) {
                    if (cnt > 0) text << ",";
                    text << t;
                    if (++cnt >= 4) break;
                }
            }
            if (!cl->files.empty()) {
                text << " files=";
                int cnt = 0;
                for (const auto& f : cl->files) {
                    if (cnt > 0) text << ",";
                    text << f;
                    if (++cnt >= 4) break;
                }
            }
            text << "\n";
            std::string sample = !rep->hypothesis.empty() ? rep->hypothesis : (!rep->text.empty() ? rep->text : rep->evidence);
            if (!sample.empty())
                text << "    sample: \"" << sample << "\"\n";
            std::string hint;
            if (cl->corrections >= cl->fails && cl->corrections > 0)
                hint = "candidate for instructions / SKILL.md (repeated user correction)";
            else if (cl->fails > 0 && !cl->targets.empty())
                hint = "candidate for hook / pre-flight check / build error hint (repeated target failures)";
            else
                hint = "candidate for code comment / invariant (repeated unverified/refuted claim)";
            text << "    hint: " << hint << "\n";
        }
    }
    say(out, text.str());
}

// --- Deterministic Signals ---

bool isTestPath(std::string_view path)
{
    std::string norm = slashes(std::string(path));
    std::size_t pos = 0;
    while (true) {
        auto slash = norm.find('/', pos);
        if (slash == std::string::npos)
            break;
        if (norm.substr(pos, slash - pos) == "tests")
            return true;
        pos = slash + 1;
    }
    std::string_view base = std::string_view(norm).substr(pos);
    return (base.starts_with("test_") && base.ends_with(".py")) ||
           base.find("_test.") != std::string_view::npos ||
           base.find(".test.") != std::string_view::npos ||
           base.find(".spec.") != std::string_view::npos;
}

bool isReworkSubject(std::string_view subj)
{
    auto lowerPrefix = [&](std::string_view p) -> bool {
        if (subj.size() < p.size())
            return false;
        for (std::size_t i = 0; i < p.size(); ++i) {
            char c = subj[i];
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
            if (c != p[i])
                return false;
        }
        if (subj.size() == p.size())
            return true;
        char next = subj[p.size()];
        return !((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || (next >= '0' && next <= '9') || next == '_');
    };
    return lowerPrefix("fix") || lowerPrefix("revert");
}

void computeSignals(RetroReport& report, const Thresholds& t)
{
    report.signals.clear();

    // 1. churn_hotspot
    std::map<std::string, std::int64_t> churn;
    std::int64_t totalChurn = 0;
    for (const auto& c : report.commits) {
        for (const auto& f : c.files) {
            std::int64_t fc = f.insertions + f.deletions;
            churn[f.path] += fc;
            totalChurn += fc;
        }
    }
    if (totalChurn > 0) {
        std::vector<std::pair<std::string, std::int64_t>> ranked(churn.begin(), churn.end());
        std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        if (ranked.size() > t.topN)
            ranked.resize(t.topN);
        for (const auto& [path, c] : ranked) {
            double pct = static_cast<double>(c) / static_cast<double>(totalChurn);
            if (pct >= t.hotspotPct) {
                int pctInt = static_cast<int>(std::round(pct * 100.0));
                report.signals.push_back(Signal{
                    "churn_hotspot", "watch",
                    path + " is " + std::to_string(pctInt) + "% of window churn (" + std::to_string(c) + " lines)" });
            }
        }
    }

    // 2. code_without_tests
    std::set<std::string> codePaths, testPaths;
    for (const auto& c : report.commits)
        for (const auto& f : c.files)
            (isTestPath(f.path) ? testPaths : codePaths).insert(f.path);
    if (!codePaths.empty() && testPaths.empty()) {
        report.signals.push_back(Signal{
            "code_without_tests", "watch",
            std::to_string(codePaths.size()) + " code file(s) changed but no test files moved" });
    }

    // 3. rework_commits
    std::vector<const Commit*> nonmerge;
    for (const auto& c : report.commits)
        if (!c.isMerge)
            nonmerge.push_back(&c);
    std::size_t reworkCount = 0;
    for (const auto* c : nonmerge)
        if (isReworkSubject(c->subject))
            ++reworkCount;
    if (!nonmerge.empty()) {
        double ratio = static_cast<double>(reworkCount) / static_cast<double>(nonmerge.size());
        if (ratio >= t.reworkRatio) {
            int pctInt = static_cast<int>(std::round(ratio * 100.0));
            report.signals.push_back(Signal{
                "rework_commits", "watch",
                std::to_string(reworkCount) + "/" + std::to_string(nonmerge.size()) +
                    " commits are fix/revert (" + std::to_string(pctInt) + "%)" });
        }
    }

    // 4. high_effort_file
    if (totalChurn > 0) {
        std::map<std::string, std::int64_t> churnB;
        std::map<std::string, std::string> churnOrig;
        for (const auto& [path, c] : churn) {
            std::string b = basenameOf(path);
            churnB[b] += c;
            if (!churnOrig.count(b))
                churnOrig[b] = path;
        }
        std::map<std::string, std::int64_t> touchB;
        for (const auto& sf : report.sessions)
            for (const auto& [path, n] : sf.filesTouched)
                touchB[basenameOf(path)] += n;
        for (const auto& [name, edits] : touchB) {
            std::int64_t c = churnB[name];
            if (edits >= 2 && static_cast<double>(c) / static_cast<double>(totalChurn) >= t.hotspotPct) {
                std::string disp = churnOrig.count(name) ? churnOrig[name] : name;
                report.signals.push_back(Signal{
                    "high_effort_file", "watch",
                    disp + ": edited across " + std::to_string(edits) + " turns and " + std::to_string(c) + " lines churned" });
            }
        }
    }

    // 5. effort_vs_output
    std::int64_t net = 0;
    for (const auto& c : report.commits)
        net += (c.insertions - c.deletions);
    if (report.sessions.empty()) {
        report.signals.push_back(Signal{ "effort_vs_output", "info", "Effort vs output: n/a (no session data)" });
    } else {
        // Sessions whose host recorded no tokens would pair real turns with zero tokens; keep them
        // out of the ratio and say so.
        std::int64_t tokens = 0, turns = 0, gapTurns = 0;
        std::size_t gapSessions = 0;
        for (const auto& s : report.sessions) {
            if (s.usageGap) {
                ++gapSessions;
                gapTurns += s.turns;
                continue;
            }
            tokens += s.outputTokens;
            turns += s.turns;
        }
        std::string title = std::to_string(tokens) + " output tokens / " + std::to_string(turns) + " turns over " + std::to_string(net) + " net lines";
        if (gapSessions > 0)
            title += " (tokens not recorded for " + std::to_string(gapSessions) + " session" + (gapSessions > 1 ? "s" : "") + ", " + std::to_string(gapTurns) + " turns)";
        report.signals.push_back(Signal{ "effort_vs_output", "info", title });
    }

    // 6. quiet_ship
    if (!nonmerge.empty()) {
        double ratio = static_cast<double>(reworkCount) / static_cast<double>(nonmerge.size());
        if (ratio < t.reworkRatio && !testPaths.empty() && !codePaths.empty()) {
            report.signals.push_back(Signal{
                "quiet_ship", "highlight",
                std::to_string(nonmerge.size()) + " commits landed with low rework and tests moving with code" });
        }
    }

    // 7. long_session
    for (const auto& sf : report.sessions) {
        // Active time, not wall clock: a session left open for days is not long.
        std::optional<std::int64_t> ms = sf.activeMs ? sf.activeMs : sf.durationMs;
        if (sf.turns >= t.longSessionTurns || (ms && *ms >= t.longSessionMs)) {
            std::int64_t mins = ms ? (*ms / 60000) : 0;
            report.signals.push_back(Signal{
                "long_session", "info",
                "session " + sf.sessionId.substr(0, 8) + ": " + std::to_string(sf.turns) + " turns, " + std::to_string(mins) + " min active" });
        }
    }

    // 8. reusable_prompt_candidate
    auto checkCategory = [&](const char* label, auto getter) {
        std::map<std::string, std::set<std::string>> coverage;
        for (const auto& sf : report.sessions)
            for (const auto& [name, n] : getter(sf))
                coverage[name].insert(sf.sessionId);
        std::vector<std::pair<std::string, std::size_t>> ranked;
        for (const auto& [name, ids] : coverage)
            if (ids.size() >= t.reusableMinSessions)
                ranked.emplace_back(name, ids.size());
        std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        if (ranked.size() > t.topN)
            ranked.resize(t.topN);
        for (const auto& [name, cnt] : ranked) {
            report.signals.push_back(Signal{
                "reusable_prompt_candidate", "info",
                std::string(label) + " '" + name + "' used in " + std::to_string(cnt) + "/" +
                    std::to_string(report.sessions.size()) + " sessions this window" });
        }
    };
    checkCategory("skill", [](const SessionFacts& s) -> const auto& { return s.skills; });
    checkCategory("agent", [](const SessionFacts& s) -> const auto& { return s.agents; });
    checkCategory("command", [](const SessionFacts& s) -> const auto& { return s.commands; });

    // 9. thinking_empty
    if (!report.sessions.empty()) {
        std::size_t blankCount = 0;
        std::int64_t emptyBlocks = 0;
        for (const auto& s : report.sessions) {
            if (s.nonemptyThinkingBlocks == 0) {
                ++blankCount;
                emptyBlocks += (s.thinkingBlocks - s.nonemptyThinkingBlocks);
            }
        }
        double ratio = static_cast<double>(blankCount) / static_cast<double>(report.sessions.size());
        if (ratio >= t.thinkingEmptyRatio) {
            report.signals.push_back(Signal{
                "thinking_empty", "watch",
                std::to_string(blankCount) + " of " + std::to_string(report.sessions.size()) +
                    " sessions captured no thinking text (" + std::to_string(emptyBlocks) + " empty thinking blocks)" });
        }
    }

    // 10. subagent_fanout
    std::int64_t mainTok = 0, subTok = 0;
    std::size_t totalRuns = 0;
    for (const auto& s : report.sessions) {
        mainTok += s.usage.totalTokens();
        subTok += s.subagentUsage.totalTokens();
        std::size_t nSub = s.subagentRuns.size();
        if (nSub == 0)
            for (const auto& [k, v] : s.agents)
                nSub += static_cast<std::size_t>(v);
        totalRuns += nSub;
    }
    std::int64_t totalTok = mainTok + subTok;
    if (totalTok > 0 && static_cast<double>(subTok) / static_cast<double>(totalTok) >= t.subagentTokenShare) {
        int pctInt = static_cast<int>(std::round((static_cast<double>(subTok) / static_cast<double>(totalTok)) * 100.0));
        report.signals.push_back(Signal{
            "subagent_fanout", "watch",
            "subagents used " + std::to_string(pctInt) + "% of window tokens (" +
                std::to_string(subTok) + " / " + std::to_string(totalTok) + " across " + std::to_string(totalRuns) + " subagents)" });
    }
    for (const auto& sf : report.sessions) {
        std::size_t nSub = sf.subagentRuns.size();
        if (nSub == 0)
            for (const auto& [k, v] : sf.agents)
                nSub += static_cast<std::size_t>(v);
        if (nSub >= t.highSubagentCount) {
            report.signals.push_back(Signal{
                "subagent_fanout", "info",
                "session " + sf.sessionId.substr(0, 8) + " spawned " + std::to_string(nSub) + " subagents" });
        }
    }
}

// --- Markdown & JSON Rendering ---

std::string fmtCounts(const std::map<std::string, std::int64_t>& d, std::optional<std::size_t> limit = std::nullopt)
{
    std::vector<std::pair<std::string, std::int64_t>> items(d.begin(), d.end());
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    if (limit && items.size() > *limit)
        items.resize(*limit);
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0)
            out += ", ";
        out += items[i].first + " (" + std::to_string(items[i].second) + ")";
    }
    return out;
}

std::string commandsLine(const std::map<std::string, std::int64_t>& d)
{
    std::int64_t total = 0;
    for (const auto& [k, v] : d)
        total += v;
    std::string listing = fmtCounts(d, 5);
    return "- Commands: " + std::to_string(total) + " total" + (listing.empty() ? "" : (" \xe2\x80\x94 " + listing));
}

bool hasExtendedWorkflowData(const std::vector<SessionFacts>& sessions)
{
    for (const auto& s : sessions) {
        if (s.source != "claude-code" || s.usage.totalTokens() > 0 || s.subagentUsage.totalTokens() > 0 ||
            s.premiumRequests > 0.0 || s.copilotCredits > 0.0 || s.nanoAiu > 0 ||
            !s.skillSpans.empty() || !s.subagentRuns.empty())
            return true;
    }
    return false;
}

std::string fmtDouble(double v, int decimals = 2)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    return buf;
}

const std::string notRecorded = "not recorded";

// Duration in whole minutes, or seconds when under a minute; n/a when missing or zero.
std::string fmtMs(const std::optional<std::int64_t>& ms)
{
    if (!ms || *ms <= 0)
        return "n/a";
    return *ms < 60000 ? std::to_string(*ms / 1000) + " s" : std::to_string(*ms / 60000) + " min";
}

std::string fmtNanoAiu(std::int64_t nanoAiu)
{
    return fmtDouble(static_cast<double>(nanoAiu) / 1e9, 1) + "B nAIU";
}

std::string fmtCostMetrics(double premReq, double credits, std::int64_t nanoAiu)
{
    std::vector<std::string> parts;
    if (premReq > 0.0) {
        if (std::floor(premReq) == premReq)
            parts.push_back(std::to_string(static_cast<std::int64_t>(premReq)) + " prem req");
        else
            parts.push_back(fmtDouble(premReq, 2) + " prem req");
    }
    if (credits > 0.0)
        parts.push_back(fmtDouble(credits, 2) + " credits");
    // Always shown when present: it is the one unit every Copilot session has (measured on this
    // machine 2026-10-20), whether or not token counts exist.
    if (nanoAiu > 0)
        parts.push_back(fmtNanoAiu(nanoAiu));
    if (parts.empty())
        return "\xe2\x80\x94";
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0)
            out += ", ";
        out += parts[i];
    }
    return out;
}

std::string renderMarkdown(const RetroReport& report)
{
    const std::string emDash = "\xe2\x80\x94";
    const std::string arrow = "\xe2\x86\x92";
    std::ostringstream out;

    out << "# Retrospective " << emDash << " " << report.project << "\n\n";
    out << "- **Unit:** " << report.unit << "\n";
    out << "- **Window:** " << (report.since.empty() ? emDash : report.since) << " " << arrow << " "
        << (report.until.empty() ? emDash : report.until) << "\n";
    out << "- **Generated:** " << (report.generatedAt.empty() ? emDash : report.generatedAt) << "\n";
    out << "- **Commits:** " << report.commits.size() << "  **Sessions:** " << report.sessions.size() << "\n\n";

    const std::pair<const char*, const char*> sevOrder[] = {
        { "highlight", "Highlights" },
        { "watch", "Watch-outs" },
        { "info", "Stats" }
    };
    for (const auto& [sev, title] : sevOrder) {
        out << "## " << title << "\n\n";
        bool any = false;
        for (const auto& s : report.signals) {
            if (s.severity == sev) {
                out << "- " << s.title << "\n";
                any = true;
            }
        }
        if (!any)
            out << "_none_\n";
        out << "\n";
    }

    out << "## Commits\n\n";
    if (!report.commits.empty()) {
        out << "| sha | date | author | churn | subject |\n";
        out << "|---|---|---|---|---|\n";
        for (const auto& c : report.commits) {
            out << "| " << c.sha.substr(0, 8) << " | " << c.ts.substr(0, 10) << " | " << c.author
                << " | +" << c.insertions << " / -" << c.deletions << " | " << c.subject << " |\n";
        }
    } else {
        out << "_none_\n";
    }
    out << "\n";

    out << "## Sessions\n\n";
    if (!report.sessions.empty()) {
        // tokens = all input (fresh, cache read, cache write) + output, main agent + subagents
        out << "| session | turns | tokens | active | wall clock |\n";
        out << "|---|---|---|---|---|\n";
        for (const auto& s : report.sessions) {
            std::string tokens = s.usageGap ? notRecorded : std::to_string(s.usage.totalTokens() + s.subagentUsage.totalTokens());
            out << "| " << s.sessionId.substr(0, 8) << " | " << s.turns << " | " << tokens << " | "
                << fmtMs(s.activeMs) << " | " << fmtMs(s.durationMs) << " |\n";
        }
    } else {
        out << "_n/a (no session data)_\n";
    }
    out << "\n";

    out << "## Session detail\n\n";
    bool anyDetail = false;
    for (const auto& s : report.sessions) {
        if (s.models.empty() && s.skills.empty() && s.agents.empty() && s.commands.empty())
            continue;
        anyDetail = true;
        std::string mStr = fmtCounts(s.models);
        std::string skStr = fmtCounts(s.skills, 5);
        std::string agStr = fmtCounts(s.agents, 5);
        out << "### " << s.sessionId.substr(0, 8) << "\n";
        out << "- Models: " << (mStr.empty() ? emDash : mStr) << "\n";
        out << "- Skills: " << (skStr.empty() ? emDash : skStr) << "\n";
        out << "- Agents: " << (agStr.empty() ? emDash : agStr) << "\n";
        out << commandsLine(s.commands) << "\n\n";
    }
    if (!anyDetail)
        out << "_n/a (no session data)_\n\n";

    out << "## Tooling across the window\n\n";
    std::map<std::string, std::int64_t> aggModels, aggSkills, aggAgents, aggCommands;
    for (const auto& s : report.sessions) {
        for (const auto& [k, v] : s.models) aggModels[k] += v;
        for (const auto& [k, v] : s.skills) aggSkills[k] += v;
        for (const auto& [k, v] : s.agents) aggAgents[k] += v;
        for (const auto& [k, v] : s.commands) aggCommands[k] += v;
    }
    if (!aggModels.empty() || !aggSkills.empty() || !aggAgents.empty() || !aggCommands.empty()) {
        std::string mStr = fmtCounts(aggModels);
        std::string skStr = fmtCounts(aggSkills, 5);
        std::string agStr = fmtCounts(aggAgents, 5);
        out << "- Models: " << (mStr.empty() ? emDash : mStr) << "\n";
        out << "- Skills: " << (skStr.empty() ? emDash : skStr) << "\n";
        out << "- Agents: " << (agStr.empty() ? emDash : agStr) << "\n";
        out << commandsLine(aggCommands) << "\n\n";
    } else {
        out << "_none_\n\n";
    }

    if (hasExtendedWorkflowData(report.sessions)) {
        out << "## Cost & Subagent breakdown\n\n";
        out << "| session | source | main in (cached) | main out | subagents | sub in (cached) | sub out | credits / req | USD |\n";
        out << "|---|---|---|---|---|---|---|---|---|\n";
        for (const auto& s : report.sessions) {
            std::int64_t mOut = s.usage.outputTokens > 0 ? s.usage.outputTokens : s.outputTokens;
            std::size_t nSub = s.subagentRuns.size();
            if (nSub == 0)
                for (const auto& [k, v] : s.agents)
                    nSub += static_cast<std::size_t>(v);
            std::string sIn = nSub > 0 ? (std::to_string(s.subagentUsage.totalInputTokens()) + " (" + std::to_string(s.subagentUsage.cacheReadTokens) + ")") : "0 (0)";
            std::string sOut = nSub > 0 ? std::to_string(s.subagentUsage.outputTokens) : "0";
            std::string mIn = std::to_string(s.usage.totalInputTokens()) + " (" + std::to_string(s.usage.cacheReadTokens) + ")";
            std::string mOutCell = std::to_string(mOut);
            if (s.usageGap)
                mIn = mOutCell = notRecorded;
            // Only Claude Code writes a cost total; it is never computed from tokens (no price
            // table).
            std::string usd = emDash;
            if (s.source == "claude-code")
                usd = s.costUsd ? "$" + fmtDouble(*s.costUsd, 2) + (s.unknownModelCost ? " (incl. unknown-model cost)" : "") : notRecorded;
            out << "| " << s.sessionId.substr(0, 8) << " | " << s.source << " | " << mIn << " | " << mOutCell << " | "
                << nSub << " | " << sIn << " | " << sOut << " | "
                << fmtCostMetrics(s.premiumRequests, s.copilotCredits, s.nanoAiu) << " | " << usd << " |\n";
        }
        out << "\n";

        // One line per session and reason.
        std::string unrecorded;
        for (const auto& s : report.sessions) {
            if (s.usageGap)
                unrecorded += "- " + s.sessionId.substr(0, 8) + ": " + *s.usageGap + "\n";
            if (s.source == "claude-code" && !s.costUsd)
                unrecorded += "- " + s.sessionId.substr(0, 8) + ": Claude Code wrote no cost-state line to this transcript; its cost total is unknown\n";
        }
        if (!unrecorded.empty())
            out << "Not recorded:\n\n"
                << unrecorded << "\n";

        struct SkillRow {
            std::string name;
            std::int64_t calls = 0;
            std::int64_t unrecorded = 0; // spans whose tokens the host did not record
            std::int64_t maxChars = 0;
            std::int64_t estTok = 0;
            std::int64_t turns = 0;
            std::int64_t toolCalls = 0;
            std::int64_t subagents = 0;
            std::int64_t inTok = 0;
            std::int64_t outTok = 0;
            double premReq = 0.0;
            double credits = 0.0;
            std::int64_t nanoAiu = 0;
        };
        std::map<std::string, SkillRow> skillMap;
        for (const auto& s : report.sessions) {
            for (const auto& sp : s.skillSpans) {
                auto& r = skillMap[sp.name];
                r.name = sp.name;
                r.calls++;
                if (sp.usageGap)
                    r.unrecorded++;
                if (sp.contentChars > r.maxChars) {
                    r.maxChars = sp.contentChars;
                    r.estTok = sp.estContextTokens;
                }
                r.turns += sp.turns;
                r.toolCalls += sp.toolCalls;
                r.subagents += sp.subagents;
                r.inTok += sp.usage.totalInputTokens();
                r.outTok += sp.usage.outputTokens;
                r.premReq += sp.premiumRequests;
                r.credits += sp.copilotCredits;
                r.nanoAiu += sp.nanoAiu;
            }
        }
        if (!skillMap.empty()) {
            std::vector<SkillRow> srows;
            for (const auto& [k, v] : skillMap)
                srows.push_back(v);
            std::sort(srows.begin(), srows.end(), [](const SkillRow& a, const SkillRow& b) {
                return a.calls != b.calls ? a.calls > b.calls : a.name < b.name;
            });
            out << "## Skills & workflow cost\n\n";
            out << "| skill | calls | prompt size | active turns | tool calls | subagents | span tokens (in / out) | span credits / req |\n";
            out << "|---|---|---|---|---|---|---|---|\n";
            for (const auto& r : srows) {
                std::string psize = r.maxChars > 0 ? (std::to_string(r.maxChars) + " chars (~" + std::to_string(r.estTok) + " tok)") : emDash;
                std::string tokens = std::to_string(r.inTok) + " / " + std::to_string(r.outTok);
                if (r.unrecorded == r.calls)
                    tokens = notRecorded;
                else if (r.unrecorded > 0)
                    tokens += " (" + std::to_string(r.unrecorded) + " of " + std::to_string(r.calls) + " calls " + notRecorded + ")";
                out << "| " << r.name << " | " << r.calls << " | " << psize << " | " << r.turns << " | "
                    << r.toolCalls << " | " << r.subagents << " | " << tokens << " | "
                    << fmtCostMetrics(r.premReq, r.credits, r.nanoAiu) << " |\n";
            }
            out << "\n";
        }

        struct SubRow {
            std::string agentType;
            std::int64_t runs = 0;
            std::int64_t turns = 0;
            std::int64_t toolCalls = 0;
            std::int64_t inTok = 0;
            std::int64_t crTok = 0;
            std::int64_t outTok = 0;
            std::int64_t nanoAiu = 0;
        };
        std::map<std::string, SubRow> subMap;
        for (const auto& s : report.sessions) {
            for (const auto& sr : s.subagentRuns) {
                auto& r = subMap[sr.agentType];
                r.agentType = sr.agentType;
                r.runs++;
                r.turns += sr.turns;
                r.toolCalls += sr.toolCalls;
                r.inTok += sr.usage.totalInputTokens();
                r.crTok += sr.usage.cacheReadTokens;
                r.outTok += sr.usage.outputTokens;
                r.nanoAiu += sr.nanoAiu;
            }
        }
        if (!subMap.empty()) {
            std::vector<SubRow> subrows;
            for (const auto& [k, v] : subMap)
                subrows.push_back(v);
            std::sort(subrows.begin(), subrows.end(), [](const SubRow& a, const SubRow& b) {
                return a.runs != b.runs ? a.runs > b.runs : a.agentType < b.agentType;
            });
            out << "## Subagents across the window\n\n";
            out << "| subagent type | runs | turns | tool calls | input (cached) | output | nAIU |\n";
            out << "|---|---|---|---|---|---|---|\n";
            for (const auto& r : subrows) {
                out << "| " << r.agentType << " | " << r.runs << " | " << r.turns << " | "
                    << r.toolCalls << " | " << r.inTok << " (" << r.crTok << ") | " << r.outTok << " | "
                    << (r.nanoAiu > 0 ? fmtNanoAiu(r.nanoAiu) : emDash) << " |\n";
            }
            out << "\n";
        }
    }

    return out.str();
}

// Writes session s as one JSON object: an item of the `--json` report's sessions and a `--sessions`
// line. A value the host does not record is null, never zero: main-agent tokens with a usageGap,
// cache tokens in VS Code Chat (it writes prompt and completion counts only), premium requests and
// nano-AIU outside Copilot, credits outside VS Code Chat, USD outside Claude Code (or without a
// cost-state line), which typed commands were skills in VS Code Chat (not established from its
// logs), and a tool's errors when none of its calls carries the host's failure flag.
void writeSessionObject(JsonWriter& json, const SessionFacts& s)
{
    const bool claude = s.source == "claude-code";
    const bool vscodeChat = s.source == "vscode-chat";
    const bool copilot = !claude && !vscodeChat;
    auto text = [&](std::string_view value) { value.empty() ? json.null() : json.string(value); };
    auto count = [&](bool known, std::int64_t value) { known ? json.integer(value) : json.null(); };
    // inputTokens is every input token, the cache read and the cache written included.
    auto tokens = [&](const TokenUsage& u, bool known, const std::array<const char*, 4>& keys) {
        json.key(keys[0]);
        count(known, u.totalInputTokens());
        json.key(keys[1]);
        count(known && !vscodeChat, u.cacheReadTokens);
        json.key(keys[2]);
        count(known && !vscodeChat, u.cacheCreationTokens);
        json.key(keys[3]);
        count(known, u.outputTokens);
    };
    const std::array<const char*, 4> plain = { "inputTokens", "cacheReadTokens", "cacheWriteTokens", "outputTokens" };
    auto counts = [&](const std::map<std::string, std::int64_t>& m) {
        json.beginObject();
        for (const auto& [name, n] : m)
            json.key(name).integer(n);
        json.endObject();
    };
    auto cost = [&](double premiumRequests, double credits, std::int64_t nanoAiu) {
        json.key("premiumRequests");
        copilot ? json.number(premiumRequests, 2) : json.null();
        json.key("copilotCredits");
        vscodeChat ? json.number(credits, 4) : json.null();
        json.key("nanoAiu");
        count(copilot, nanoAiu);
    };

    json.beginObject();
    json.key("host").string(toolHost(s.source));
    json.key("sessionId").string(s.sessionId);
    json.key("source").string(s.source);
    json.key("project");
    text(basenameOf(s.projectPath));
    json.key("projectPath");
    text(s.projectPath);
    json.key("branch");
    text(s.branch);
    json.key("startedAt");
    text(s.startedAt);
    json.key("endedAt");
    text(s.endedAt);
    json.key("durationMs");
    count(s.durationMs.has_value(), s.durationMs.value_or(0));
    json.key("activeMs");
    count(s.activeMs.has_value(), s.activeMs.value_or(0));
    json.key("turns").integer(s.turns);
    tokens(s.usage, !s.usageGap, plain);
    json.key("subagentCount").integer(s.subagentRuns.size());
    tokens(s.subagentUsage, true,
           { "subagentInputTokens", "subagentCacheReadTokens", "subagentCacheWriteTokens", "subagentOutputTokens" });
    json.key("usageGap");
    s.usageGap ? json.string(*s.usageGap) : json.null();
    json.key("byDayModel");
    if (s.usageGap || s.dayModelGap) {
        json.null();
    } else {
        json.beginArray();
        for (const auto& [dayModel, usage] : s.dayModelUsage) {
            json.beginObject().key("day");
            text(dayModel.first);
            json.key("model");
            text(dayModel.second);
            tokens(usage, true, plain);
            json.endObject();
        }
        json.endArray();
    }
    json.key("byDayModelGap");
    s.dayModelGap ? json.string(*s.dayModelGap) : json.null();
    cost(s.premiumRequests, s.copilotCredits, s.nanoAiu);
    json.key("costUsd");
    s.costUsd ? json.number(*s.costUsd, 4) : json.null();
    json.key("unknownModelCost");
    s.costUsd ? json.boolean(s.unknownModelCost) : json.null();
    json.key("models");
    counts(s.models);
    // Every call --tools lists for the session (subagents' included), whatever its time.
    struct Tally {
        std::int64_t calls = 0;
        std::int64_t errors = 0;
        bool flagged = false; // some call carries the host's failure flag
    };
    std::map<std::string, Tally> tools;
    for (const auto& call : s.toolCalls) {
        Tally& t = tools[call.tool];
        t.calls++;
        t.flagged = t.flagged || call.error.has_value();
        t.errors += call.error.value_or(false) ? 1 : 0;
    }
    json.key("tools").beginObject();
    for (const auto& [name, t] : tools) {
        json.key(name).beginObject().key("calls").integer(t.calls).key("errors");
        count(t.flagged, t.errors);
        json.endObject();
    }
    json.endObject();
    json.key("commands");
    counts(s.commands);
    json.key("skillCommands");
    if (vscodeChat)
        json.null();
    else
        counts(s.skillCommands);
    json.key("agents");
    counts(s.agents);
    json.key("filesTouched");
    counts(s.filesTouched);
    json.key("thinkingBlocks").integer(s.thinkingBlocks);
    json.key("nonemptyThinkingBlocks").integer(s.nonemptyThinkingBlocks);
    json.key("compactions").integer(s.compactions);
    json.key("skills").beginArray();
    for (const auto& sp : s.skillSpans) {
        json.beginObject();
        json.key("name").string(sp.name);
        json.key("contentChars").integer(sp.contentChars);
        json.key("estContextTokens").integer(sp.estContextTokens);
        json.key("turns").integer(sp.turns);
        json.key("toolCalls").integer(sp.toolCalls);
        json.key("subagents").integer(sp.subagents);
        json.key("inputTokens");
        count(!sp.usageGap, sp.usage.totalInputTokens());
        json.key("outputTokens");
        count(!sp.usageGap, sp.usage.outputTokens);
        cost(sp.premiumRequests, sp.copilotCredits, sp.nanoAiu);
        json.key("usageGap");
        sp.usageGap ? json.string(*sp.usageGap) : json.null();
        json.endObject();
    }
    json.endArray();
    json.key("subagents").beginArray();
    for (const auto& sr : s.subagentRuns) {
        json.beginObject();
        json.key("agentId").string(sr.agentId);
        json.key("agentType").string(sr.agentType);
        json.key("model");
        text(sr.model);
        json.key("spawnDepth").integer(sr.spawnDepth);
        json.key("turns").integer(sr.turns);
        json.key("toolCalls").integer(sr.toolCalls);
        tokens(sr.usage, true, plain);
        json.key("nanoAiu");
        count(copilot, sr.nanoAiu);
        json.endObject();
    }
    json.endArray();
    json.endObject();
}

// One JSON line per session (`--sessions`), in start order. Invalid UTF-8 in transcripts becomes
// U+FFFD.
void writeSessionRecords(Sink out, const std::vector<SessionFacts>& sessions)
{
    std::string buffer;
    for (const auto& s : sessions) {
        JsonWriter json;
        writeSessionObject(json, s);
        buffer += sanitizeUtf8(json.text());
        buffer += '\n';
        if (buffer.size() >= 65536) {
            say(out, buffer);
            buffer.clear();
        }
    }
    say(out, buffer);
}

std::string renderJson(const RetroReport& report)
{
    JsonWriter json;
    json.beginObject();
    json.key("project").string(report.project);
    json.key("unit").string(report.unit);
    json.key("since").string(report.since);
    json.key("until").string(report.until);
    json.key("generatedAt").string(report.generatedAt);
    json.key("commitCount").integer(report.commits.size());
    json.key("sessionCount").integer(report.sessions.size());
    json.key("sessions").beginArray();
    for (const auto& s : report.sessions)
        writeSessionObject(json, s);
    json.endArray();
    json.key("signals").beginArray();
    for (const auto& sig : report.signals)
        json.beginObject().key("kind").string(sig.kind).key("severity").string(sig.severity).key("title").string(sig.title).endObject();
    json.endArray();
    json.endObject();
    return json.text() + "\n";
}

// --- Live Watcher (`forge retro --watch`) ---

std::atomic<bool> watchCancelled{ false };

#ifdef _WIN32
BOOL WINAPI handleWatchCtrl(DWORD)
{
    watchCancelled.store(true);
    return TRUE;
}
#endif

fs::path defaultLivePath()
{
    std::string overrideDir = envVar("FORGE_RETROS_DIR");
    if (!overrideDir.empty())
        return fromUtf8(overrideDir) / "live.json";
    return homeDir() / ".forge" / "retros" / "live.json";
}

int writeLiveSnapshot(
    const fs::path& projectPath,
    std::string_view projectName,
    std::string_view since,
    std::string_view until,
    std::string_view claudeDir,
    std::string_view copilotDir,
    std::string_view vscodeDir,
    std::string_view sourceFilter,
    const Thresholds& thresholds,
    const fs::path& liveFile,
    Sink out,
    bool alsoPrintJson)
{
    RetroReport report;
    report.project = std::string(projectName);
    report.unit = "window";
    report.since = std::string(since);
    report.until = std::string(until);
    report.generatedAt = nowGeneratedStamp();

    std::string projUtf8 = toUtf8(projectPath);
    auto commitsExp = collectCommits(projUtf8, since, until, "");
    if (commitsExp)
        report.commits = std::move(*commitsExp);

    report.sessions = collectAllSessions(
        projUtf8, projectName, since, until,
        claudeDir, copilotDir, vscodeDir, sourceFilter);
    computeSignals(report, thresholds);

    std::string json = renderJson(report);
    std::error_code ec;
    fs::create_directories(liveFile.parent_path(), ec);
    std::string liveUtf8 = toUtf8(liveFile);
    if (!fs::exists(liveFile, ec)) {
        std::ofstream ofs(liveFile, std::ios::binary);
        if (!ofs)
            return 2;
        ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
    } else {
        auto rep = replaceFileContents(liveUtf8, json);
        if (!rep)
            return 2;
    }
    if (alsoPrintJson)
        say(out, json);
    return 0;
}

// A shell program and the forge command `forge nudge` points to instead. The pairs are the ones the
// repository's own agent instructions name, plus the heads `forge retro --tools` counted most in
// this repository's sessions (2026-11-09 to 2026-12-08: grep 3,084, sed 1,743, head 1,696, tail
// 1,154). `sort` is left out: forge sort measured no faster than GNU sort.
struct NudgeIncumbent {
    std::string_view head;
    std::string_view forgeCommand;
};
constexpr NudgeIncumbent nudgeIncumbents[] = {
    { "sed", "lines" },
    { "head", "lines" },
    { "tail", "lines" },
    { "wc", "lines" },
    { "Get-Content", "lines" },
    { "gc", "lines" },
    { "grep", "grep" },
    { "egrep", "grep" },
    { "fgrep", "grep" },
    { "findstr", "grep" },
    { "Select-String", "grep" },
    { "sls", "grep" },
    { "awk", "table" },
    { "Group-Object", "table" },
    { "jq", "json" },
    { "ConvertFrom-Json", "json" },
    { "file", "file" },
#ifdef _WIN32
    // These forge commands exist on Windows only.
    { "ps", "ps" },
    { "tasklist", "ps" },
    { "Get-Process", "ps" },
    { "du", "du" },
#endif
};

bool equalsIgnoringAsciiCase(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

// The advice for a shell command line: each incumbent head once, grouped by the forge command that
// replaces it, in order of first appearance. command: the command line. powershell: its syntax.
std::string nudgeShellAdvice(std::string_view command, bool powershell)
{
    std::vector<std::pair<std::string_view, std::vector<std::string>>> groups; // forge command, heads
    for (const std::string& head : extractHeadsAndTargets(command, powershell).heads) {
        for (const NudgeIncumbent& incumbent : nudgeIncumbents) {
            if (!equalsIgnoringAsciiCase(head, incumbent.head))
                continue;
            auto group = std::find_if(groups.begin(), groups.end(),
                                      [&](const auto& entry) { return entry.first == incumbent.forgeCommand; });
            if (group == groups.end()) {
                groups.emplace_back(incumbent.forgeCommand, std::vector<std::string>());
                group = groups.end() - 1;
            }
            if (std::find(group->second.begin(), group->second.end(), head) == group->second.end())
                group->second.push_back(head);
        }
    }
    if (groups.empty())
        return {};
    std::string advice = "forge: prefer ";
    for (std::size_t g = 0; g < groups.size(); ++g) {
        if (g)
            advice += "; ";
        for (std::size_t h = 0; h < groups[g].second.size(); ++h)
            advice += (h ? ", `" : "`") + groups[g].second[h] + "`";
        advice += " -> `forge " + std::string(groups[g].first) + "`";
    }
    return advice + ". `forge <command> --help` gives the forms.";
}

// The advice for an edit: for each function newText defines and oldText did not (at most three),
// the three repository functions ranking highest for its name and comment, leaving out the function
// itself. path: the edited file, as the tool named it.
std::string nudgeEditAdvice(std::string_view path, std::string_view cwd, std::string_view oldText,
                            std::string_view newText, const std::function<std::string()>& repoRoot,
                            const std::function<std::vector<IndexedFunction>()>& repoFunctions)
{
    std::string normal(path);
    std::replace(normal.begin(), normal.end(), '\\', '/');
    // Definitions only: a declaration adds no code, and an edit's text, out of its file, puts any
    // statement at file scope, where `x.call(y);` reads as one.
    std::vector<IndexedFunction> before = extractFileFunctions(normal, oldText);
    std::erase_if(before, [](const IndexedFunction& fn) { return fn.declaration; });
    std::vector<IndexedFunction> added;
    for (IndexedFunction& fn : extractFileFunctions(normal, newText)) {
        auto sameName = [&](const IndexedFunction& other) { return other.name == fn.name; };
        if (!fn.declaration && std::none_of(before.begin(), before.end(), sameName) && std::none_of(added.begin(), added.end(), sameName))
            added.push_back(std::move(fn));
    }
    constexpr std::size_t shown = 3; // enough to act on; the command named in the advice lists more
    if (added.empty())
        return {};
    if (added.size() > shown)
        added.resize(shown);

    // Helpers of this repository mean nothing for a file elsewhere (a scratch file in a temporary
    // directory): silent. A relative path is the tool's, so it resolves against the hook's `cwd`.
    std::filesystem::path file = pathFromUtf8(path);
    if (file.is_relative()) {
        std::error_code ec;
        file = (cwd.empty() ? std::filesystem::current_path(ec) : pathFromUtf8(cwd)) / file;
    }
    if (!underRoot(pathToUtf8(file.lexically_normal()), repoRoot()))
        return {};

    std::vector<IndexedFunction> repo = repoFunctions();
    std::string advice;
    for (const IndexedFunction& fn : added) {
        std::string found;
        std::size_t count = 0;
        // One more than shown, since the function itself may already be in the repository.
        for (const SimilarFindHit& hit : searchFunctionsByIntent(repo, fn.name + " " + fn.comment, shown + 1)) {
            bool itself = hit.fn.name == fn.name &&
                          (normal == hit.fn.file || normal.ends_with("/" + hit.fn.file));
            if (itself || count == shown)
                continue;
            found += (count++ ? ", " : "") + hit.fn.file + ":" + std::to_string(hit.fn.first) + " " + hit.fn.name;
        }
        if (found.empty())
            continue;
        if (!advice.empty())
            advice += " ";
        advice += "forge: new function `" + fn.name + "` may repeat an existing helper: " + found +
                  ". Reuse one if it fits; `forge similar --find \"" + fn.name + "\"` lists more.";
    }
    return advice;
}

constexpr std::string_view nudgeUsage =
    "usage: forge nudge < hook.json\n"
    "       forge nudge --help | -h\n"
    "\n"
    "A Claude Code PreToolUse hook. It reads the hook's JSON from stdin and, when it\n"
    "has advice for the pending tool call, prints the hook JSON that adds the advice\n"
    "to the agent's context. It never blocks or changes the call.\n"
    "\n"
    "advice:\n"
    "  Bash, PowerShell  a command that starts a tool forge replaces (sed, head,\n"
    "                    tail, wc, grep, findstr, awk, jq, file, Get-Content,\n"
    "                    Select-String, ConvertFrom-Json; on Windows also ps,\n"
    "                    tasklist, Get-Process, du) names the forge command\n"
    "  Edit, Write       a function the file did not define before is shown up to\n"
    "                    three existing functions of the repository that rank\n"
    "                    highest for its name and comment (the ranking of\n"
    "                    forge similar --find); a file outside the repository\n"
    "                    gets none\n"
    "\n"
    "stdout: nothing, or {\"hookSpecificOutput\":{\"hookEventName\":\"PreToolUse\",\n"
    "    \"additionalContext\":\"...\"}}.\n"
    "stderr: errors.\n"
    "Exit 0 with or without advice, 1 when stdin is not a JSON object (Claude Code\n"
    "then runs the call anyway), 2 on bad arguments.\n";

} // namespace

std::string nudgeAdvice(const JsonValue& hook, const std::function<std::string()>& repoRoot,
                        const std::function<std::vector<IndexedFunction>()>& repoFunctions)
{
    const JsonValue* tool = hook.get("tool_name");
    const JsonValue* input = hook.get("tool_input");
    if (!tool || !tool->isString() || !input)
        return {};
    auto text = [&](std::string_view key) -> std::optional<std::string_view> {
        const JsonValue* value = input->get(key);
        return value && value->isString() ? std::optional<std::string_view>(value->strVal) : std::nullopt;
    };
    if (tool->strVal == "Bash" || tool->strVal == "PowerShell") {
        auto command = text("command");
        return command ? nudgeShellAdvice(*command, tool->strVal == "PowerShell") : std::string();
    }
    auto path = text("file_path");
    if (!path)
        return {};
    const JsonValue* cwdValue = hook.get("cwd");
    std::string_view cwd = cwdValue && cwdValue->isString() ? std::string_view(cwdValue->strVal) : std::string_view();
    if (tool->strVal == "Edit") {
        auto oldText = text("old_string");
        auto newText = text("new_string");
        return oldText && newText ? nudgeEditAdvice(*path, cwd, *oldText, *newText, repoRoot, repoFunctions) : std::string();
    }
    if (tool->strVal == "Write") {
        auto content = text("content");
        if (!content)
            return {};
        // A file that cannot be read is a new file: every function in it is new.
        auto existing = readFile(*path);
        return nudgeEditAdvice(*path, cwd, existing ? std::string_view(*existing) : std::string_view(), *content, repoRoot, repoFunctions);
    }
    return {};
}

int nudgeCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (args.size() == 1 && (args[0] == "--help" || args[0] == "-h")) {
        sayHelp(out, nudgeUsage);
        return 0;
    }
    if (!args.empty()) {
        say(err, "forge nudge: no arguments expected; the hook input is read from stdin\n");
        return 2;
    }
    auto input = readRealStdin();
    if (!input) {
        say(err, "forge nudge: " + input.error() + "\n");
        return 1;
    }
    auto hook = parseJson(*input);
    if (!hook || !hook->isObject()) {
        say(err, "forge nudge: stdin is not a JSON object\n");
        return 1;
    }
    std::string advice = nudgeAdvice(*hook, repoIndexRoot, [] { return indexRepoFunctions({}, "").functions; });
    if (advice.empty())
        return 0;
    JsonWriter json;
    json.beginObject().key("hookSpecificOutput").beginObject().key("hookEventName").string("PreToolUse").key("additionalContext").string(advice).endObject().endObject();
    say(out, json.text() + "\n");
    return 0;
}

int retroCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    std::string projectArg;
    std::string sinceArg;
    std::string untilArg;
    std::string branchArg;
    std::string sessionArg;
    std::string sourceArg = "all";
    std::string claudeDirArg;
    std::string copilotDirArg;
    std::string vscodeDirArg;
    std::string livePathArg;
    bool toStdout = false;
    bool toJson = false;
    bool watchMode = false;
    bool watchOnce = false;
    bool toolsMode = false;
    bool episodesMode = false;
    bool sessionsMode = false;
    bool toolsSummary = false;
    bool noCommands = false;
    bool allProjects = false;
    bool hasEvidenceChars = false;
    bool reportOnly = false; // a flag that only applies to the report or the watcher
    std::optional<std::size_t> topArg;
    EvidenceOptions episodeOpts;
    Thresholds thresholds;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (a == "--help" || a == "-h" || a == "help") {
            sayHelp(out, retroUsage());
            return 0;
        }
        bool* toolsFlag = a == "--tools"          ? &toolsMode
                          : a == "--episodes"     ? &episodesMode
                          : a == "--sessions"     ? &sessionsMode
                          : a == "--summary"      ? &toolsSummary
                          : a == "--no-commands"  ? &noCommands
                          : a == "--all-projects" ? &allProjects
                                                  : nullptr;
        if (toolsFlag) {
            *toolsFlag = true;
            continue;
        }
        if (a == "--stdout" || a == "--json" || a == "--watch" || a == "--watch-once" || a == "--threshold" || a == "--live-path")
            reportOnly = true;
        if (a == "--stdout") {
            toStdout = true;
            continue;
        }
        if (a == "--json") {
            toJson = true;
            continue;
        }
        if (a == "--watch") {
            watchMode = true;
            continue;
        }
        if (a == "--watch-once") {
            watchMode = true;
            watchOnce = true;
            continue;
        }
        auto needVal = [&](const char* flag) -> std::optional<std::string_view> {
            if (i + 1 >= args.size()) {
                say(err, std::string("forge retro: ") + flag + " requires an argument\n");
                return std::nullopt;
            }
            return args[++i];
        };
        if (a == "--project") {
            auto v = needVal("--project");
            if (!v) return 2;
            projectArg = std::string(*v);
        } else if (a == "--since") {
            auto v = needVal("--since");
            if (!v) return 2;
            sinceArg = std::string(*v);
        } else if (a == "--until") {
            auto v = needVal("--until");
            if (!v) return 2;
            untilArg = std::string(*v);
        } else if (a == "--branch") {
            auto v = needVal("--branch");
            if (!v) return 2;
            branchArg = std::string(*v);
        } else if (a == "--session") {
            auto v = needVal("--session");
            if (!v) return 2;
            sessionArg = std::string(*v);
        } else if (a == "--source") {
            auto v = needVal("--source");
            if (!v) return 2;
            if (*v != "all" && *v != "claude" && *v != "copilot" && *v != "vscode") {
                say(err, "forge retro: invalid --source (expected all, claude, copilot, or vscode)\n");
                return 2;
            }
            sourceArg = std::string(*v);
        } else if (a == "--top") {
            auto v = needVal("--top");
            if (!v) return 2;
            std::size_t n = 0;
            auto [p, ec] = std::from_chars(v->data(), v->data() + v->size(), n);
            if (ec != std::errc() || n == 0) {
                say(err, "forge retro: invalid --top value\n");
                return 2;
            }
            thresholds.topN = n;
            topArg = n;
        } else if (a == "--threshold") {
            auto v = needVal("--threshold");
            if (!v) return 2;
            auto eq = v->find('=');
            if (eq == std::string_view::npos) {
                say(err, "forge retro: --threshold expects key=value\n");
                return 2;
            }
            std::string_view key = trim(v->substr(0, eq));
            std::string valStr(v->substr(eq + 1));
            double dv = std::strtod(valStr.c_str(), nullptr);
            if (key == "hotspot_pct") thresholds.hotspotPct = dv;
            else if (key == "rework_ratio") thresholds.reworkRatio = dv;
            else if (key == "long_session_turns") thresholds.longSessionTurns = static_cast<std::int64_t>(dv);
            else if (key == "long_session_ms") thresholds.longSessionMs = static_cast<std::int64_t>(dv);
            else if (key == "top_n") thresholds.topN = static_cast<std::size_t>(dv);
            else if (key == "reusable_min_sessions") thresholds.reusableMinSessions = static_cast<std::size_t>(dv);
            else if (key == "thinking_empty_ratio") thresholds.thinkingEmptyRatio = dv;
            else if (key == "subagent_token_share") thresholds.subagentTokenShare = dv;
            else if (key == "high_subagent_count") thresholds.highSubagentCount = static_cast<std::size_t>(dv);
            else {
                say(err, "forge retro: unknown threshold: " + std::string(key) + "\n");
                return 2;
            }
        } else if (a == "--claude-projects-dir") {
            auto v = needVal("--claude-projects-dir");
            if (!v) return 2;
            claudeDirArg = std::string(*v);
        } else if (a == "--copilot-dir") {
            auto v = needVal("--copilot-dir");
            if (!v) return 2;
            copilotDirArg = std::string(*v);
        } else if (a == "--vscode-storage-dir") {
            auto v = needVal("--vscode-storage-dir");
            if (!v) return 2;
            vscodeDirArg = std::string(*v);
        } else if (a == "--evidence-match") {
            auto v = needVal("--evidence-match");
            if (!v) return 2;
            episodeOpts.matchPatterns.push_back(lowerAscii(*v));
        } else if (a == "--evidence-chars") {
            auto v = needVal("--evidence-chars");
            if (!v) return 2;
            std::size_t n = 0;
            auto [p, ec] = std::from_chars(v->data(), v->data() + v->size(), n);
            if (ec != std::errc() || n == 0) {
                say(err, "forge retro: invalid --evidence-chars value\n");
                return 2;
            }
            episodeOpts.maxChars = n;
            hasEvidenceChars = true;
        } else if (a == "--live-path") {
            auto v = needVal("--live-path");
            if (!v) return 2;
            livePathArg = std::string(*v);
        } else {
            say(err, "forge retro: unknown argument: " + std::string(a) + "\n");
            return 2;
        }
    }

    if (int(toolsMode) + int(episodesMode) + int(sessionsMode) > 1) {
        say(err, "forge retro: --tools, --episodes and --sessions cannot be combined\n");
        return 2;
    }
    if (sessionsMode && (!projectArg.empty() || allProjects || toolsSummary || noCommands || topArg)) {
        say(err, "forge retro: --sessions reads every project's sessions; --project, --all-projects, --summary, "
                 "--no-commands and --top do not apply\n");
        return 2;
    }
    if (!toolsMode && !episodesMode && !sessionsMode && (toolsSummary || noCommands || allProjects)) {
        say(err, "forge retro: --summary, --no-commands and --all-projects need --tools or --episodes\n");
        return 2;
    }
    if (!episodesMode && (!episodeOpts.matchPatterns.empty() || hasEvidenceChars)) {
        say(err, "forge retro: --evidence-match and --evidence-chars need --episodes\n");
        return 2;
    }
    if ((toolsMode || episodesMode || sessionsMode) && reportOnly) {
        std::string mode = toolsMode ? "--tools" : episodesMode ? "--episodes"
                                                                : "--sessions";
        say(err, "forge retro: " + mode +
                     " writes JSONL to stdout; --json, --stdout, --watch, --threshold and --live-path do not apply\n");
        return 2;
    }

    std::error_code ec;
    fs::path projPath = projectArg.empty() ? fs::current_path(ec) : fs::absolute(fromUtf8(projectArg), ec);
    std::string projStr = toUtf8(projPath);
    std::string projName = basenameOf(projStr);
    // --sessions lists every session the roots hold unless --since narrows it.
    std::string since = normalizeWindowDate(sinceArg);
    if (sinceArg.empty() && !sessionsMode)
        since = defaultSinceDate();
    std::string until = normalizeWindowDate(untilArg);
    allProjects = allProjects || sessionsMode;

    if (toolsMode || episodesMode || sessionsMode) {
        episodeOpts.enabled = episodesMode;
        say(err, "forge retro: scanning " + (allProjects ? std::string("all projects'") : projName + "'s") +
                     " sessions " + (since.empty() ? std::string("in all history") : "since " + since) + "...\n");
        std::vector<SessionFacts> sessions = collectAllSessions(
            projStr, projName, since, until, claudeDirArg, copilotDirArg, vscodeDirArg, sourceArg, allProjects, episodeOpts);
        std::erase_if(sessions, [&](const SessionFacts& s) {
            return (!branchArg.empty() && s.branch != branchArg) || (!sessionArg.empty() && s.sessionId != sessionArg);
        });
        if (sessionsMode) {
            say(err, "forge retro: " + std::to_string(sessions.size()) + " sessions\n");
            writeSessionRecords(out, sessions);
            return 0;
        }
        auto countInWindow = [&](auto itemsGetter) {
            std::size_t n = 0;
            for (const auto& s : sessions)
                for (const auto& item : itemsGetter(s))
                    n += callInWindow(item.timestamp, since, until) ? 1 : 0;
            return n;
        };
        std::size_t count = toolsMode
                                ? countInWindow([](const SessionFacts& s) -> const auto& { return s.toolCalls; })
                                : countInWindow([](const SessionFacts& s) -> const auto& { return s.episodes; });
        say(err, "forge retro: " + std::to_string(count) + (toolsMode ? " tool calls in " : " episodes in ") +
                     std::to_string(sessions.size()) + " sessions" +
                     (sessions.empty() && !allProjects ? " (no session of this project in the window; --all-projects reads every project)" : "") +
                     "\n");
        if (toolsMode) {
            if (toolsSummary)
                writeToolSummary(out, sessions, since, until, topArg.value_or(15));
            else
                writeToolRecords(out, sessions, since, until, !noCommands);
        } else if (toolsSummary) {
            writeEpisodeSummary(out, sessions, since, until, topArg.value_or(10));
        } else {
            writeEpisodeRecords(out, sessions, since, until, !noCommands);
        }
        return 0;
    }

    if (watchMode) {
        fs::path liveFile = livePathArg.empty() ? defaultLivePath() : fromUtf8(livePathArg);
        say(err, "forge retro: watching AI session transcripts for " + projName + " -> " + toUtf8(liveFile) + "\n");
        int rc = writeLiveSnapshot(projPath, projName, since, until, claudeDirArg, copilotDirArg, vscodeDirArg,
                                   sourceArg, thresholds, liveFile, out, toJson);
        if (watchOnce || rc != 0)
            return rc;

#ifdef _WIN32
        watchCancelled.store(false);
        SetConsoleCtrlHandler(handleWatchCtrl, TRUE);
        fs::path copDir = copilotDirArg.empty() ? (homeDir() / ".copilot" / "session-state") : (fromUtf8(copilotDirArg) / "session-state");
        fs::path claudeDir = claudeDirArg.empty() ? (homeDir() / ".claude" / "projects") : fromUtf8(claudeDirArg);
        fs::path vscDir;
        if (!vscodeDirArg.empty())
            vscDir = fromUtf8(vscodeDirArg);
        else {
            std::string appdata = envVar("APPDATA");
            fs::path base = appdata.empty() ? (homeDir() / "AppData" / "Roaming") : fromUtf8(appdata);
            vscDir = base / "Code" / "User" / "workspaceStorage";
        }
        struct DirWatch {
            HANDLE hDir = INVALID_HANDLE_VALUE;
            OVERLAPPED ov{};
            alignas(DWORD) char buf[4096]{};
            bool pending = false;
        };
        std::array<fs::path, 3> watchPaths = { copDir, claudeDir, vscDir };
        std::array<DirWatch, 3> watches{};
        for (std::size_t w = 0; w < 3; ++w) {
            watches[w].hDir = CreateFileW(watchPaths[w].wstring().c_str(), FILE_LIST_DIRECTORY,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
            watches[w].ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        while (!watchCancelled.load()) {
            std::vector<HANDLE> waitEvents;
            for (auto& dw : watches) {
                if (dw.hDir != INVALID_HANDLE_VALUE && !dw.pending) {
                    ResetEvent(dw.ov.hEvent);
                    DWORD bytesRet = 0;
                    if (ReadDirectoryChangesW(dw.hDir, dw.buf, sizeof(dw.buf), TRUE,
                                              FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE,
                                              &bytesRet, &dw.ov, nullptr)) {
                        dw.pending = true;
                    }
                }
                if (dw.hDir != INVALID_HANDLE_VALUE && dw.pending)
                    waitEvents.push_back(dw.ov.hEvent);
            }
            DWORD waitRes = waitEvents.empty()
                                ? (Sleep(2000), WAIT_TIMEOUT)
                                : WaitForMultipleObjects(static_cast<DWORD>(waitEvents.size()), waitEvents.data(), FALSE, 2000);
            if (waitRes >= WAIT_OBJECT_0 && waitRes < WAIT_OBJECT_0 + waitEvents.size()) {
                HANDLE triggered = waitEvents[waitRes - WAIT_OBJECT_0];
                for (auto& dw : watches)
                    if (dw.ov.hEvent == triggered)
                        dw.pending = false;
                writeLiveSnapshot(projPath, projName, since, until, claudeDirArg, copilotDirArg, vscodeDirArg,
                                  sourceArg, thresholds, liveFile, out, false);
            } else if (waitRes == WAIT_TIMEOUT) {
                writeLiveSnapshot(projPath, projName, since, until, claudeDirArg, copilotDirArg, vscodeDirArg,
                                  sourceArg, thresholds, liveFile, out, false);
            }
        }
        for (auto& dw : watches) {
            if (dw.hDir != INVALID_HANDLE_VALUE) {
                CancelIo(dw.hDir);
                CloseHandle(dw.hDir);
            }
            if (dw.ov.hEvent)
                CloseHandle(dw.ov.hEvent);
        }
        SetConsoleCtrlHandler(handleWatchCtrl, FALSE);
#else
        for (int i = 0; i < 1 && !watchCancelled.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            writeLiveSnapshot(projPath, projName, since, until, claudeDirArg, copilotDirArg, vscodeDirArg,
                              sourceArg, thresholds, liveFile, out, false);
        }
#endif
        return 0;
    }

    std::string unit = !sessionArg.empty() ? "session" : (!branchArg.empty() ? "branch" : "window");
    say(err, "scanning git history...\n");
    auto commitsExp = collectCommits(projStr, since, until, branchArg);
    if (!commitsExp) {
        say(err, "error: git failed: " + commitsExp.error() + "\n");
        return 2;
    }

    say(err, "scanning sessions...\n");
    std::vector<SessionFacts> sessions = collectAllSessions(
        projStr, projName, since, until, claudeDirArg, copilotDirArg, vscodeDirArg, sourceArg);

    if (!branchArg.empty()) {
        std::erase_if(sessions, [&](const SessionFacts& s) { return s.branch != branchArg; });
    }
    if (!sessionArg.empty()) {
        std::erase_if(sessions, [&](const SessionFacts& s) { return s.sessionId != sessionArg; });
        if (!sessions.empty()) {
            const auto& s = sessions[0];
            std::erase_if(*commitsExp, [&](const Commit& c) { return !withinSpan(c.ts, s.startedAt, s.endedAt); });
        }
    }

    RetroReport report;
    report.project = projName;
    report.unit = unit;
    report.since = since;
    report.until = until;
    report.commits = std::move(*commitsExp);
    report.sessions = std::move(sessions);
    report.generatedAt = nowGeneratedStamp();

    say(err, "computing signals...\n");
    computeSignals(report, thresholds);
    say(err, "rendering report...\n");

    if (toJson) {
        say(out, renderJson(report));
        return 0;
    }

    std::string markdown = renderMarkdown(report);
    if (toStdout) {
        say(out, markdown);
    } else {
        std::string retrosEnv = envVar("FORGE_RETROS_DIR");
        fs::path retrosRoot = retrosEnv.empty() ? (homeDir() / ".forge" / "retros") : fromUtf8(retrosEnv);
        fs::path outPath = retrosRoot / (report.project.empty() ? "unknown" : report.project) /
                           (report.generatedAt + "_" + report.unit + ".md");
        fs::create_directories(outPath.parent_path(), ec);
        std::string outUtf8 = toUtf8(outPath);
        std::ofstream ofs(outPath, std::ios::binary);
        if (!ofs) {
            say(err, "error: cannot write " + outUtf8 + "\n");
            return 2;
        }
        ofs.write(markdown.data(), static_cast<std::streamsize>(markdown.size()));
        ofs.close();
        say(out, outUtf8 + "\n");
    }
    return 0;
}
