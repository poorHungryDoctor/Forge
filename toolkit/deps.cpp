// forge deps & forge impact: deterministic polyglot dependency graph, cycle detection,
// lock-group analysis, reverse-dependency blast radius, and forge-plan DAG emission.
#include "forge.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// --- Path & string utilities ---

bool isAsciiSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool isIdentStart(char c)
{
    unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' || u == '$';
}

bool isIdentCont(char c)
{
    unsigned char u = static_cast<unsigned char>(c);
    return isIdentStart(c) || (u >= '0' && u <= '9');
}

bool isPyIdentStart(char c)
{
    unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' || u >= 0x80;
}

bool isPyIdentCont(char c)
{
    unsigned char u = static_cast<unsigned char>(c);
    return isPyIdentStart(c) || (u >= '0' && u <= '9');
}

// Lexically normalizes a path with '/' separators, resolving '.' and '..' components without
// touching the filesystem. Preserves leading drive letters ("C:/"), network paths ("//"), or POSIX "/".
std::string normalizeLexicalPath(std::string_view raw)
{
    std::string s = slashes(std::string(raw));
    std::string prefix;
    std::size_t pos = 0;
    bool rooted = false;

    if (s.size() >= 2 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':') {
        prefix.push_back(s[0]);
        prefix.push_back(':');
        pos = 2;
        if (pos < s.size() && s[pos] == '/') {
            prefix.push_back('/');
            rooted = true;
            while (pos < s.size() && s[pos] == '/')
                ++pos;
        }
    } else if (s.starts_with("//")) {
        prefix = "//";
        rooted = true;
        pos = 2;
        while (pos < s.size() && s[pos] == '/')
            ++pos;
    } else if (!s.empty() && s[0] == '/') {
        prefix = "/";
        rooted = true;
        while (pos < s.size() && s[pos] == '/')
            ++pos;
    }

    std::vector<std::string_view> parts;
    while (pos < s.size()) {
        std::size_t end = s.find('/', pos);
        if (end == std::string::npos)
            end = s.size();
        std::string_view seg(s.data() + pos, end - pos);
        if (!seg.empty() && seg != ".") {
            if (seg == "..") {
                if (!parts.empty() && parts.back() != "..")
                    parts.pop_back();
                else if (!rooted)
                    parts.push_back(seg);
            } else {
                parts.push_back(seg);
            }
        }
        pos = (end == s.size()) ? end : end + 1;
    }

    std::string out = prefix;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0)
            out.push_back('/');
        out.append(parts[i]);
    }
    if (out.empty())
        return ".";
    return out;
}

std::string parentDirOf(std::string_view relPath)
{
    std::size_t slash = relPath.rfind('/');
    if (slash == std::string_view::npos)
        return {};
    return std::string(relPath.substr(0, slash));
}

std::string_view baseNameOf(std::string_view relPath)
{
    std::size_t slash = relPath.rfind('/');
    return slash == std::string_view::npos ? relPath : relPath.substr(slash + 1);
}

std::string pathLookupKey(std::string_view path)
{
#ifdef _WIN32
    return lowered(path);
#else
    return std::string(path);
#endif
}

// Resolves candidate (absolute or relative to baseDir) and returns its normalized path relative to
// rootAbs, or std::nullopt if it lies outside rootAbs.
std::optional<std::string> relativizeUnderRoot(std::string_view candidate, std::string_view baseDir, std::string_view rootAbs)
{
    std::string combined = isAbsolutePath(candidate) ? std::string(candidate) : joinPath(baseDir, candidate);
    std::string norm = normalizeLexicalPath(combined);
    return underRoot(norm, rootAbs);
}

std::string canonicalizePath(std::string_view p)
{
    std::error_code ec;
    std::filesystem::path c = std::filesystem::weakly_canonical(pathFromUtf8(p), ec);
    if (!ec)
        return normalizeLexicalPath(pathToUtf8(c));
    return normalizeLexicalPath(p);
}

std::expected<std::string, std::string> resolveWorkspaceRoot(std::string_view rootArg, std::string_view cmdName)
{
    std::filesystem::path p = pathFromUtf8(rootArg.empty() ? "." : rootArg);
    std::error_code ec;
    if (!std::filesystem::exists(p, ec))
        return std::unexpected(std::string(cmdName) + ": root does not exist: " + std::string(rootArg));
    if (!std::filesystem::is_directory(p, ec))
        return std::unexpected(std::string(cmdName) + ": root is not a directory: " + std::string(rootArg));
    std::filesystem::path canonical = std::filesystem::weakly_canonical(p, ec);
    if (ec) {
        ec.clear();
        canonical = std::filesystem::absolute(p, ec);
        if (ec)
            return std::unexpected(std::string(cmdName) + ": cannot resolve root '" + std::string(rootArg) + "': " + ec.message());
    }
    std::string out = normalizeLexicalPath(pathToUtf8(canonical));
    while (out.size() > 1 && out.back() == '/' && !(out.size() == 3 && out[1] == ':'))
        out.pop_back();
    return out;
}

// --- Language & role classification ---

enum class SourceLang {
    cpp,
    js,
    ts,
    python
};

std::string_view langName(SourceLang lang)
{
    switch (lang) {
    case SourceLang::cpp:    return "cpp";
    case SourceLang::js:     return "js";
    case SourceLang::ts:     return "ts";
    case SourceLang::python: return "python";
    }
    return "unknown";
}

std::optional<SourceLang> parseLangFilter(std::string_view s)
{
    std::string l = lowered(s);
    if (l == "cpp" || l == "c++" || l == "c")
        return SourceLang::cpp;
    if (l == "js" || l == "javascript")
        return SourceLang::js;
    if (l == "ts" || l == "typescript")
        return SourceLang::ts;
    if (l == "python" || l == "py")
        return SourceLang::python;
    return std::nullopt;
}

std::optional<SourceLang> detectLanguage(std::string_view relPath)
{
    std::string_view name = baseNameOf(relPath);
    std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos)
        return std::nullopt;
    std::string ext = lowered(name.substr(dot));
    if (ext == ".c" || ext == ".h" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" ||
        ext == ".hh" || ext == ".hpp" || ext == ".hxx" || ext == ".inl" || ext == ".inc" ||
        ext == ".cu" || ext == ".cuh")
        return SourceLang::cpp;
    if (ext == ".js" || ext == ".jsx" || ext == ".mjs" || ext == ".cjs")
        return SourceLang::js;
    if (ext == ".ts" || ext == ".tsx" || ext == ".mts" || ext == ".cts")
        return SourceLang::ts;
    if (ext == ".py" || ext == ".pyi")
        return SourceLang::python;
    return std::nullopt;
}

bool isHeaderPath(std::string_view relPath)
{
    std::string lower = lowered(baseNameOf(relPath));
    if (lower.ends_with(".d.ts") || lower.ends_with(".d.mts") || lower.ends_with(".d.cts"))
        return true;
    std::size_t dot = lower.rfind('.');
    if (dot == std::string::npos)
        return false;
    std::string_view ext(lower.data() + dot, lower.size() - dot);
    return ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" || ext == ".inl" ||
           ext == ".inc" || ext == ".cuh" || ext == ".pyi";
}

bool matchesAnyGlob(std::span<const GrepIgnoreRule> rules, std::string_view relPath, bool isDir)
{
    if (rules.empty())
        return false;
    for (const GrepIgnoreRule& r : rules) {
        if (!r.dirOnly || isDir) {
            if (grepIgnoreDecision(std::span<const GrepIgnoreRule>(&r, 1), relPath, isDir).value_or(false))
                return true;
        } else {
            for (std::size_t pos = relPath.find('/'); pos != std::string_view::npos; pos = relPath.find('/', pos + 1)) {
                if (grepIgnoreDecision(std::span<const GrepIgnoreRule>(&r, 1), relPath.substr(0, pos), true).value_or(false))
                    return true;
            }
        }
    }
    return false;
}

} // namespace

bool isTestPath(std::string_view relPath, std::span<const GrepIgnoreRule> extraTestGlobs)
{
    if (matchesAnyGlob(extraTestGlobs, relPath, false))
        return true;

    std::string lower = lowered(relPath);
    // Check directory segments for test/tests/__tests__/spec/specs.
    std::size_t start = 0;
    while (true) {
        std::size_t slash = lower.find('/', start);
        if (slash == std::string::npos)
            break;
        std::string_view seg(lower.data() + start, slash - start);
        if (seg == "test" || seg == "tests" || seg == "__tests__" || seg == "spec" || seg == "specs")
            return true;
        start = slash + 1;
    }

    std::string_view fname(lower.data() + start, lower.size() - start);
    if (fname.starts_with("test_"))
        return true;
    if (fname.find(".test.") != std::string_view::npos || fname.find(".spec.") != std::string_view::npos)
        return true;

    std::size_t dot = fname.rfind('.');
    std::string_view stem = (dot == std::string_view::npos) ? fname : fname.substr(0, dot);
    if (stem == "test" || stem == "tests" || stem.ends_with("_test") || stem.ends_with("_tests") ||
        stem.ends_with("_spec"))
        return true;
    return false;
}

namespace {

bool isEntryFileName(std::string_view relPath)
{
    std::string fname = lowered(baseNameOf(relPath));
    std::size_t dot = fname.rfind('.');
    std::string_view stem = (dot == std::string::npos) ? std::string_view(fname) : std::string_view(fname.data(), dot);
    return stem == "main" || stem == "index" || stem == "__main__" || stem == "cli";
}

// --- Build metadata: compile_commands.json and tsconfig.json ---

struct TuIncludeConfig {
    std::vector<std::string> quoteDirs;
    std::vector<std::string> includeDirs;
    std::vector<std::string> systemDirs;
};

struct CompileDbInfo {
    bool used = false;
    std::unordered_map<std::string, TuIncludeConfig> byFile; // lookup key -> config
    std::unordered_set<std::string> compileUnits;            // lookup key of known TUs
    std::vector<std::string> projectIncludeDirs;
    std::vector<std::string> projectSystemDirs;
};

void appendUnique(std::vector<std::string>& vec, std::string val)
{
    if (val.empty())
        return;
    if (std::find(vec.begin(), vec.end(), val) == vec.end())
        vec.push_back(std::move(val));
}

std::expected<CompileDbInfo, std::string> loadCompileDb(std::string_view rootAbs, std::string_view explicitPath, bool disable)
{
    CompileDbInfo info;
    if (disable)
        return info;

    std::string dbPath;
    if (!explicitPath.empty()) {
        std::filesystem::path p = pathFromUtf8(explicitPath);
        if (!p.is_absolute()) {
            std::error_code ec;
            std::filesystem::path under = pathFromUtf8(joinPath(rootAbs, explicitPath));
            if (std::filesystem::exists(under, ec))
                p = under;
        }
        dbPath = pathToUtf8(p);
    } else {
        std::error_code ec;
        std::string c1 = joinPath(rootAbs, "compile_commands.json");
        std::string c2 = joinPath(rootAbs, "build/compile_commands.json");
        if (std::filesystem::is_regular_file(pathFromUtf8(c1), ec))
            dbPath = c1;
        else if (std::filesystem::is_regular_file(pathFromUtf8(c2), ec))
            dbPath = c2;
        else
            return info;
    }

    auto text = readFile(dbPath);
    if (!text)
        return std::unexpected(text.error());

    // An entry's relative "directory" is relative to the database file's directory, which with
    // --root or --compile-commands need not be the working directory.
    std::error_code absoluteError;
    std::filesystem::path absoluteDb = std::filesystem::absolute(pathFromUtf8(dbPath), absoluteError);
    if (absoluteError)
        return std::unexpected(dbPath + ": cannot make the path absolute: " + absoluteError.message());
    auto commands = parseCompileCommands(*text, pathToUtf8(absoluteDb.parent_path()));
    if (!commands)
        return std::unexpected(dbPath + ": " + commands.error());

    info.used = true;

    // Sort commands by resolved path so project-wide include directory order is deterministic.
    struct IndexedCmd {
        std::string key;
        const CompileCommand* cmd;
    };
    std::vector<IndexedCmd> sorted;
    sorted.reserve(commands->size());
    std::unordered_map<std::string, std::string> canonicalDirCache;
    auto canonDir = [&](const std::string& rawDir) -> const std::string& {
        auto it = canonicalDirCache.find(rawDir);
        if (it != canonicalDirCache.end())
            return it->second;
        return canonicalDirCache.emplace(rawDir, canonicalizePath(rawDir)).first->second;
    };
    for (const CompileCommand& c : *commands) {
        const std::string& tuDir = canonDir(c.directory);
        std::string absFile = isAbsolutePath(c.file) ? canonicalizePath(c.file) : normalizeLexicalPath(joinPath(tuDir, c.file));
        std::string key;
        if (auto rel = underRoot(absFile, rootAbs))
            key = pathLookupKey(*rel);
        else
            key = pathLookupKey(absFile);
        sorted.push_back({ std::move(key), &c });
    }
    std::sort(sorted.begin(), sorted.end(), [](const IndexedCmd& a, const IndexedCmd& b) { return a.key < b.key; });

    constexpr std::string_view quoteOpts[] = { "-iquote" };
    constexpr std::string_view incOpts[] = { "-I", "/I" };
    constexpr std::string_view sysOpts[] = { "/external:I", "-external:I", "-isystem", "-idirafter", "/imsvc" };

    auto resolveDir = [&](std::string_view dir, const std::string& rawTuDir) -> std::string {
        if (dir.empty())
            return {};
        const std::string& tuDir = canonDir(rawTuDir);
        std::string joined = isAbsolutePath(dir) ? canonicalizePath(dir) : normalizeLexicalPath(joinPath(tuDir, dir));
        return joined;
    };

    for (const IndexedCmd& item : sorted) {
        const CompileCommand& cmd = *item.cmd;
        bool clStyle = isClStyle(cmd);
        TuIncludeConfig cfg;
        for (std::size_t i = 1; i < cmd.arguments.size(); ++i) {
            std::string_view arg = cmd.arguments[i];
            auto extract = [&](std::span<const std::string_view> opts, std::vector<std::string>& dest,
                               std::vector<std::string>* projectDest) -> bool {
                for (std::string_view opt : opts) {
                    if (opt.starts_with("/") && !clStyle)
                        continue;
                    if (!arg.starts_with(opt))
                        continue;
                    std::string_view val;
                    if (arg.size() > opt.size()) {
                        val = arg.substr(opt.size());
                    } else if (i + 1 < cmd.arguments.size()) {
                        val = cmd.arguments[++i];
                    }
                    std::string resolved = resolveDir(val, cmd.directory);
                    if (!resolved.empty()) {
                        appendUnique(dest, resolved);
                        if (projectDest != nullptr)
                            appendUnique(*projectDest, resolved);
                    }
                    return true;
                }
                return false;
            };

            if (extract(sysOpts, cfg.systemDirs, &info.projectSystemDirs))
                continue;
            if (extract(quoteOpts, cfg.quoteDirs, nullptr))
                continue;
            (void)extract(incOpts, cfg.includeDirs, &info.projectIncludeDirs);
        }

        info.compileUnits.insert(item.key);
        auto it = info.byFile.find(item.key);
        if (it == info.byFile.end()) {
            info.byFile.emplace(item.key, std::move(cfg));
        } else {
            for (auto& d : cfg.quoteDirs)
                appendUnique(it->second.quoteDirs, std::move(d));
            for (auto& d : cfg.includeDirs)
                appendUnique(it->second.includeDirs, std::move(d));
            for (auto& d : cfg.systemDirs)
                appendUnique(it->second.systemDirs, std::move(d));
        }
    }

    return info;
}

// Strips // comments, /* */ comments, and trailing commas outside string literals so JSONC
// (tsconfig.json / jsconfig.json) parses cleanly with Forge's strict RFC 8259 parseJson.
std::string stripJsonc(std::string_view text)
{
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);

    std::string noComments;
    noComments.reserve(text.size());
    bool inStr = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (inStr) {
            noComments.push_back(c);
            if (c == '\\' && i + 1 < text.size()) {
                noComments.push_back(text[++i]);
            } else if (c == '"') {
                inStr = false;
            }
            continue;
        }
        if (c == '"') {
            inStr = true;
            noComments.push_back(c);
        } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            i += 2;
            while (i < text.size() && text[i] != '\n')
                ++i;
            if (i < text.size())
                noComments.push_back('\n');
        } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) {
                if (text[i] == '\n')
                    noComments.push_back('\n');
                ++i;
            }
            ++i;
        } else {
            noComments.push_back(c);
        }
    }

    // Remove trailing commas before ']' or '}' outside strings.
    std::string out;
    out.reserve(noComments.size());
    inStr = false;
    for (std::size_t i = 0; i < noComments.size(); ++i) {
        char c = noComments[i];
        if (inStr) {
            out.push_back(c);
            if (c == '\\' && i + 1 < noComments.size())
                out.push_back(noComments[++i]);
            else if (c == '"')
                inStr = false;
            continue;
        }
        if (c == '"') {
            inStr = true;
            out.push_back(c);
        } else if (c == ',') {
            std::size_t j = i + 1;
            while (j < noComments.size() && isAsciiSpace(noComments[j]))
                ++j;
            if (j < noComments.size() && (noComments[j] == '}' || noComments[j] == ']'))
                continue;
            out.push_back(c);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

struct TsPathMapping {
    std::string pattern;
    std::string prefix;
    std::string suffix;
    bool hasWildcard = false;
    std::vector<std::string> targets;
};

struct TsConfigInfo {
    bool used = false;
    std::string configDir; // directory of tsconfig.json (absolute)
    std::string baseDir;   // resolved baseUrl or configDir
    bool hasBaseUrl = false;
    std::vector<TsPathMapping> paths;
};

void loadTsConfigRecursive(const std::string& cfgPath, int depth, std::unordered_set<std::string>& visited,
                           TsConfigInfo& out, std::string* errOut)
{
    if (depth > 8)
        return;
    std::string normPath = canonicalizePath(cfgPath);
    if (!visited.insert(pathLookupKey(normPath)).second)
        return;

    auto raw = readFile(normPath);
    if (!raw) {
        if (depth == 0 && errOut != nullptr)
            *errOut = raw.error();
        return;
    }

    std::string cleaned = stripJsonc(*raw);
    auto doc = parseJson(cleaned);
    if (!doc || !doc->isObject()) {
        if (depth == 0 && errOut != nullptr)
            *errOut = normPath + ": invalid JSON in tsconfig/jsconfig";
        return;
    }

    std::string dir = parentDirOf(normPath);
    if (dir.empty())
        dir = ".";

    // Follow relative "extends" chain first so child overrides parent.
    if (const JsonValue* ext = doc->get("extends"); ext != nullptr && ext->isString() && !ext->strVal.empty()) {
        if (ext->strVal.starts_with("./") || ext->strVal.starts_with("../")) {
            std::string parent = normalizeLexicalPath(joinPath(dir, ext->strVal));
            std::error_code ec;
            if (!std::filesystem::is_regular_file(pathFromUtf8(parent), ec) && !parent.ends_with(".json"))
                parent += ".json";
            if (std::filesystem::is_regular_file(pathFromUtf8(parent), ec))
                loadTsConfigRecursive(parent, depth + 1, visited, out, nullptr);
        }
    }

    out.used = true;
    out.configDir = dir;
    if (!out.hasBaseUrl)
        out.baseDir = dir;

    const JsonValue* opts = doc->get("compilerOptions");
    if (opts == nullptr || !opts->isObject())
        return;

    if (const JsonValue* baseUrl = opts->get("baseUrl"); baseUrl != nullptr && baseUrl->isString() && !baseUrl->strVal.empty()) {
        out.hasBaseUrl = true;
        out.baseDir = normalizeLexicalPath(isAbsolutePath(baseUrl->strVal) ? baseUrl->strVal : joinPath(dir, baseUrl->strVal));
    }

    if (const JsonValue* pathsObj = opts->get("paths"); pathsObj != nullptr && pathsObj->isObject()) {
        for (std::size_t i = 0; i < pathsObj->objKeys.size(); ++i) {
            const std::string& pat = pathsObj->objKeys[i];
            const JsonValue& arr = pathsObj->objVals[i];
            if (!arr.isArray())
                continue;
            TsPathMapping m;
            m.pattern = pat;
            std::size_t star = pat.find('*');
            if (star != std::string::npos) {
                m.hasWildcard = true;
                m.prefix = pat.substr(0, star);
                m.suffix = pat.substr(star + 1);
            } else {
                m.prefix = pat;
            }
            for (const JsonValue& t : arr.arrVal) {
                if (t.isString() && !t.strVal.empty())
                    m.targets.push_back(t.strVal);
            }
            if (m.targets.empty())
                continue;
            // Replace existing mapping for same pattern (child overrides parent).
            auto it = std::find_if(out.paths.begin(), out.paths.end(), [&](const TsPathMapping& e) { return e.pattern == m.pattern; });
            if (it != out.paths.end())
                *it = std::move(m);
            else
                out.paths.push_back(std::move(m));
        }
    }
}

std::expected<TsConfigInfo, std::string> loadTsConfig(std::string_view rootAbs, std::string_view explicitPath)
{
    TsConfigInfo info;
    std::string path;
    if (!explicitPath.empty()) {
        std::filesystem::path p = pathFromUtf8(explicitPath);
        if (!p.is_absolute()) {
            std::error_code ec;
            std::filesystem::path under = pathFromUtf8(joinPath(rootAbs, explicitPath));
            if (std::filesystem::exists(under, ec))
                p = under;
        }
        path = pathToUtf8(p);
    } else {
        std::error_code ec;
        std::string ts = joinPath(rootAbs, "tsconfig.json");
        std::string js = joinPath(rootAbs, "jsconfig.json");
        if (std::filesystem::is_regular_file(pathFromUtf8(ts), ec))
            path = ts;
        else if (std::filesystem::is_regular_file(pathFromUtf8(js), ec))
            path = js;
        else
            return info;
    }

    std::unordered_set<std::string> visited;
    std::string err;
    loadTsConfigRecursive(path, 0, visited, info, &err);
    if (!err.empty())
        return std::unexpected(err);

    // Order path mappings by specificity: exact matches first, then longest fixed prefix+suffix,
    // then lexicographic pattern for determinism.
    std::sort(info.paths.begin(), info.paths.end(), [](const TsPathMapping& a, const TsPathMapping& b) {
        if (a.hasWildcard != b.hasWildcard)
            return !a.hasWildcard;
        std::size_t lenA = a.prefix.size() + a.suffix.size();
        std::size_t lenB = b.prefix.size() + b.suffix.size();
        if (lenA != lenB)
            return lenA > lenB;
        return a.pattern < b.pattern;
    });

    return info;
}

// --- Source parsers ---

struct RawImport {
    std::string specifier;
    int line = 1;
    bool isSystem = false;
    bool isRelative = false;
    int relativeDots = 0;
    std::vector<std::string> importedNames;
};

struct ParseOutput {
    std::vector<RawImport> imports;
    std::size_t dynamicImports = 0;
};

// C/C++ #include parser: comment-, string-, raw-string-, char-, and line-continuation-aware.
ParseOutput parseCppImports(std::string_view src)
{
    ParseOutput out;
    const std::size_t n = src.size();
    std::size_t i = 0;
    int line = 1;
    bool atLineStart = true;

    // Track whether the preceding character can be part of an identifier or numeric literal
    // (needed to reject `FOOR"..."` as raw string and `1'000` as char literal).
    bool prevWordOrDigit = false;
    bool prevDigitOrHex = false;

    auto consumeLineContinuation = [&]() -> bool {
        if (i < n && src[i] == '\\') {
            if (i + 1 < n && src[i + 1] == '\n') {
                i += 2;
                ++line;
                return true;
            }
            if (i + 2 < n && src[i + 1] == '\r' && src[i + 2] == '\n') {
                i += 3;
                ++line;
                return true;
            }
        }
        return false;
    };

    auto skipBlockComment = [&]() {
        i += 2; // skip /*
        while (i < n) {
            if (src[i] == '\n') {
                ++line;
                ++i;
            } else if (src[i] == '*' && i + 1 < n && src[i + 1] == '/') {
                i += 2;
                return;
            } else {
                ++i;
            }
        }
    };

    auto skipLineComment = [&]() {
        i += 2; // skip //
        while (i < n) {
            if (consumeLineContinuation())
                continue;
            if (src[i] == '\n') {
                ++line;
                ++i;
                atLineStart = true;
                prevWordOrDigit = false;
                prevDigitOrHex = false;
                return;
            }
            ++i;
        }
    };

    auto skipHorizontalWsAndComments = [&]() {
        while (i < n) {
            if (consumeLineContinuation())
                continue;
            char c = src[i];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
                ++i;
            } else if (c == '/' && i + 1 < n && src[i + 1] == '*') {
                skipBlockComment();
            } else {
                break;
            }
        }
    };

    auto skipRawString = [&](std::size_t quotePos) -> bool {
        // quotePos points to '"' after R. Delimiter is up to 16 chars before '('.
        std::size_t p = quotePos + 1;
        std::size_t delimStart = p;
        while (p < n && src[p] != '(' && p - delimStart <= 16) {
            char c = src[p];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ')' || c == '\\')
                return false;
            ++p;
        }
        if (p >= n || src[p] != '(')
            return false;
        std::string_view delim = src.substr(delimStart, p - delimStart);
        i = p + 1;
        while (i < n) {
            if (src[i] == '\n') {
                ++line;
                ++i;
            } else if (src[i] == ')') {
                if (i + 1 + delim.size() < n && src.substr(i + 1, delim.size()) == delim &&
                    src[i + 1 + delim.size()] == '"') {
                    i += 2 + delim.size();
                    return true;
                }
                ++i;
            } else {
                ++i;
            }
        }
        return true;
    };

    while (i < n) {
        if (consumeLineContinuation())
            continue;

        char c = src[i];
        if (c == '\n') {
            ++line;
            ++i;
            atLineStart = true;
            prevWordOrDigit = false;
            prevDigitOrHex = false;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            ++i;
            prevWordOrDigit = false;
            prevDigitOrHex = false;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            skipLineComment();
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            skipBlockComment();
            prevWordOrDigit = false;
            prevDigitOrHex = false;
            continue;
        }

        // Preprocessor directive at logical line start
        if (atLineStart && c == '#') {
            int directiveLine = line;
            ++i;
            skipHorizontalWsAndComments();
            std::size_t kwStart = i;
            while (i < n && (std::isalpha(static_cast<unsigned char>(src[i])) || src[i] == '_'))
                ++i;
            std::string_view kw = src.substr(kwStart, i - kwStart);
            if (kw == "include" || kw == "include_next") {
                skipHorizontalWsAndComments();
                if (i < n && (src[i] == '"' || src[i] == '<')) {
                    bool isSys = (src[i] == '<');
                    char closer = isSys ? '>' : '"';
                    ++i;
                    std::string spec;
                    while (i < n && src[i] != closer && src[i] != '\n' && src[i] != '\r') {
                        if (consumeLineContinuation())
                            continue;
                        spec.push_back(src[i++]);
                    }
                    if (i < n && src[i] == closer) {
                        ++i;
                        if (!spec.empty())
                            out.imports.push_back(RawImport{ std::move(spec), directiveLine, isSys, false, 0, {} });
                    }
                } else if (i < n && (isIdentStart(src[i]))) {
                    ++out.dynamicImports;
                }
            }
            // Advance to end of logical preprocessor line.
            atLineStart = false;
            while (i < n) {
                if (consumeLineContinuation())
                    continue;
                if (src[i] == '\n') {
                    ++line;
                    ++i;
                    atLineStart = true;
                    break;
                }
                if (src[i] == '/' && i + 1 < n && src[i + 1] == '/') {
                    skipLineComment();
                    break;
                }
                if (src[i] == '/' && i + 1 < n && src[i + 1] == '*') {
                    skipBlockComment();
                    continue;
                }
                ++i;
            }
            prevWordOrDigit = false;
            prevDigitOrHex = false;
            continue;
        }

        atLineStart = false;

        // Raw string literal: R"...", u8R"...", uR"...", UR"...", LR"..."
        if (!prevWordOrDigit) {
            std::size_t rPos = std::string_view::npos;
            if (c == 'R' && i + 1 < n && src[i + 1] == '"')
                rPos = i + 1;
            else if ((c == 'u' || c == 'U' || c == 'L') && i + 2 < n && src[i + 1] == 'R' && src[i + 2] == '"')
                rPos = i + 2;
            else if (c == 'u' && i + 3 < n && src[i + 1] == '8' && src[i + 2] == 'R' && src[i + 3] == '"')
                rPos = i + 3;
            if (rPos != std::string_view::npos && skipRawString(rPos)) {
                prevWordOrDigit = false;
                prevDigitOrHex = false;
                continue;
            }
        }

        // Normal string literal
        if (c == '"') {
            ++i;
            while (i < n) {
                if (src[i] == '\\' && i + 1 < n) {
                    if (src[i + 1] == '\n') {
                        ++line;
                        i += 2;
                    } else if (src[i + 1] == '\r' && i + 2 < n && src[i + 2] == '\n') {
                        ++line;
                        i += 3;
                    } else {
                        i += 2;
                    }
                } else if (src[i] == '"') {
                    ++i;
                    break;
                } else if (src[i] == '\n') {
                    ++line;
                    ++i;
                    atLineStart = true;
                    break;
                } else {
                    ++i;
                }
            }
            prevWordOrDigit = false;
            prevDigitOrHex = false;
            continue;
        }

        // Character literal (ignore C++14 digit separators like 1'000 or 0x1'F)
        if (c == '\'' && !prevDigitOrHex) {
            ++i;
            while (i < n) {
                if (src[i] == '\\' && i + 1 < n) {
                    if (src[i + 1] == '\n')
                        ++line;
                    i += 2;
                } else if (src[i] == '\'') {
                    ++i;
                    break;
                } else if (src[i] == '\n') {
                    ++line;
                    ++i;
                    atLineStart = true;
                    break;
                } else {
                    ++i;
                }
            }
            prevWordOrDigit = false;
            prevDigitOrHex = false;
            continue;
        }

        unsigned char uc = static_cast<unsigned char>(c);
        prevWordOrDigit = std::isalnum(uc) || c == '_';
        prevDigitOrHex = std::isxdigit(uc) != 0;
        ++i;
    }

    return out;
}

// JS/TS token-based parser: strips comments, strings, templates, and regular expressions; extracts ESM
// import/export, CommonJS require(), and dynamic import().
struct JsToken {
    enum class Kind {
        ident,
        stringLit,
        templatePlain, // `foo` without ${}
        punct,         // single char punctuation
        other
    };
    Kind kind = Kind::other;
    std::string text;
    int line = 1;
};

std::string unescapeJsString(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char next = raw[++i];
            switch (next) {
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case '\\': out.push_back('\\'); break;
            case '\'': out.push_back('\''); break;
            case '"':  out.push_back('"'); break;
            case '`':  out.push_back('`'); break;
            default:   out.push_back(next); break;
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

bool prevTokenAllowsJsRegex(const std::vector<JsToken>& toks)
{
    if (toks.empty())
        return true;
    const JsToken& prev = toks.back();
    if (prev.kind == JsToken::Kind::punct) {
        char c = prev.text.empty() ? '\0' : prev.text[0];
        return c == '(' || c == '[' || c == '{' || c == ',' || c == ';' || c == ':' || c == '=' ||
               c == '!' || c == '?' || c == '&' || c == '|' || c == '^' || c == '~' || c == '+' ||
               c == '-' || c == '*' || c == '%' || c == '<' || c == '>';
    }
    if (prev.kind == JsToken::Kind::ident) {
        return prev.text == "return" || prev.text == "throw" || prev.text == "case" || prev.text == "in" ||
               prev.text == "of" || prev.text == "typeof" || prev.text == "void" || prev.text == "delete" ||
               prev.text == "new" || prev.text == "await" || prev.text == "yield" || prev.text == "else";
    }
    return false;
}

std::vector<JsToken> lexJsTs(std::string_view src)
{
    std::vector<JsToken> toks;
    const std::size_t n = src.size();
    std::size_t i = 0;
    int line = 1;
    // Stack of brace depths for active `${ ... }` template interpolations.
    std::vector<int> templateBraceDepths;

    auto continueTemplate = [&]() {
        // i currently points just past '`' or '}' resuming template body.
        while (i < n) {
            char c = src[i];
            if (c == '\n') {
                ++line;
                ++i;
            } else if (c == '\\' && i + 1 < n) {
                if (src[i + 1] == '\n')
                    ++line;
                i += 2;
            } else if (c == '`') {
                ++i;
                return;
            } else if (c == '$' && i + 1 < n && src[i + 1] == '{') {
                i += 2;
                templateBraceDepths.push_back(0);
                return;
            } else {
                ++i;
            }
        }
    };

    while (i < n) {
        char c = src[i];
        if (c == '\n') {
            ++line;
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            ++i;
            continue;
        }
        // Shebang at start of file
        if (i == 0 && c == '#' && i + 1 < n && src[i + 1] == '!') {
            while (i < n && src[i] != '\n')
                ++i;
            continue;
        }
        // Comments
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            i += 2;
            while (i < n && src[i] != '\n')
                ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n')
                    ++line;
                ++i;
            }
            if (i + 1 < n)
                i += 2;
            else
                i = n;
            continue;
        }
        // Regex literal
        if (c == '/' && prevTokenAllowsJsRegex(toks)) {
            int startLine = line;
            ++i;
            bool inClass = false;
            while (i < n && src[i] != '\n') {
                if (src[i] == '\\' && i + 1 < n) {
                    i += 2;
                } else if (src[i] == '[') {
                    inClass = true;
                    ++i;
                } else if (src[i] == ']') {
                    inClass = false;
                    ++i;
                } else if (src[i] == '/' && !inClass) {
                    ++i;
                    while (i < n && std::isalpha(static_cast<unsigned char>(src[i])))
                        ++i;
                    break;
                } else {
                    ++i;
                }
            }
            toks.push_back({ JsToken::Kind::other, "", startLine });
            continue;
        }
        // String literal
        if (c == '\'' || c == '"') {
            int startLine = line;
            char quote = c;
            ++i;
            std::size_t bodyStart = i;
            while (i < n) {
                if (src[i] == '\\' && i + 1 < n) {
                    if (src[i + 1] == '\n')
                        ++line;
                    i += 2;
                } else if (src[i] == quote) {
                    std::string val = unescapeJsString(src.substr(bodyStart, i - bodyStart));
                    ++i;
                    toks.push_back({ JsToken::Kind::stringLit, std::move(val), startLine });
                    break;
                } else if (src[i] == '\n') {
                    ++line;
                    ++i;
                    break;
                } else {
                    ++i;
                }
            }
            continue;
        }
        // Template literal
        if (c == '`') {
            int startLine = line;
            ++i;
            std::size_t bodyStart = i;
            bool hasInterp = false;
            while (i < n) {
                if (src[i] == '\n') {
                    ++line;
                    ++i;
                } else if (src[i] == '\\' && i + 1 < n) {
                    if (src[i + 1] == '\n')
                        ++line;
                    i += 2;
                } else if (src[i] == '`') {
                    std::string val = unescapeJsString(src.substr(bodyStart, i - bodyStart));
                    ++i;
                    toks.push_back({ JsToken::Kind::templatePlain, std::move(val), startLine });
                    break;
                } else if (src[i] == '$' && i + 1 < n && src[i + 1] == '{') {
                    hasInterp = true;
                    i += 2;
                    templateBraceDepths.push_back(0);
                    toks.push_back({ JsToken::Kind::other, "", startLine });
                    break;
                } else {
                    ++i;
                }
            }
            (void)hasInterp;
            continue;
        }
        // Braces inside template interpolation
        if (c == '{') {
            if (!templateBraceDepths.empty())
                ++templateBraceDepths.back();
            toks.push_back({ JsToken::Kind::punct, "{", line });
            ++i;
            continue;
        }
        if (c == '}') {
            if (!templateBraceDepths.empty()) {
                if (templateBraceDepths.back() == 0) {
                    templateBraceDepths.pop_back();
                    ++i;
                    continueTemplate();
                    toks.push_back({ JsToken::Kind::other, "", line });
                    continue;
                }
                --templateBraceDepths.back();
            }
            toks.push_back({ JsToken::Kind::punct, "}", line });
            ++i;
            continue;
        }
        // Identifier
        if (isIdentStart(c)) {
            int startLine = line;
            std::size_t start = i;
            ++i;
            while (i < n && isIdentCont(src[i]))
                ++i;
            toks.push_back({ JsToken::Kind::ident, std::string(src.substr(start, i - start)), startLine });
            continue;
        }
        // Number literal
        if (c >= '0' && c <= '9') {
            int startLine = line;
            ++i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_' || src[i] == '.'))
                ++i;
            toks.push_back({ JsToken::Kind::other, "", startLine });
            continue;
        }
        // Punctuation
        toks.push_back({ JsToken::Kind::punct, std::string(1, c), line });
        ++i;
    }
    return toks;
}

ParseOutput parseJsTsImports(std::string_view src)
{
    ParseOutput out;
    std::vector<JsToken> toks = lexJsTs(src);
    const std::size_t m = toks.size();

    auto isPunct = [&](std::size_t idx, char ch) {
        return idx < m && toks[idx].kind == JsToken::Kind::punct && toks[idx].text.size() == 1 && toks[idx].text[0] == ch;
    };
    auto isIdent = [&](std::size_t idx, std::string_view word) {
        return idx < m && toks[idx].kind == JsToken::Kind::ident && toks[idx].text == word;
    };
    auto isStringSpec = [&](std::size_t idx) {
        return idx < m && (toks[idx].kind == JsToken::Kind::stringLit || toks[idx].kind == JsToken::Kind::templatePlain);
    };

    for (std::size_t i = 0; i < m; ++i) {
        if (toks[i].kind != JsToken::Kind::ident)
            continue;
        bool precededByDot = (i > 0 && isPunct(i - 1, '.'));
        if (precededByDot)
            continue;

        // 1. import ...
        if (toks[i].text == "import") {
            int stmtLine = toks[i].line;
            // Dynamic import(...)
            if (i + 1 < m && isPunct(i + 1, '(')) {
                std::size_t argIdx = i + 2;
                if (isStringSpec(argIdx) && (isPunct(argIdx + 1, ')') || isPunct(argIdx + 1, ','))) {
                    out.imports.push_back(RawImport{ toks[argIdx].text, stmtLine, false, false, 0, {} });
                    i = argIdx;
                } else {
                    ++out.dynamicImports;
                }
                continue;
            }
            // import.meta
            if (isPunct(i + 1, '.'))
                continue;
            // Side-effect import 'spec'
            if (isStringSpec(i + 1)) {
                out.imports.push_back(RawImport{ toks[i + 1].text, stmtLine, false, false, 0, {} });
                i += 1;
                continue;
            }
            // Static import ... from 'spec' (including import type ...)
            // Ignore property keys like `{ import: 1 }` or `import = ...`
            if (isPunct(i + 1, ':') || isPunct(i + 1, '='))
                continue;
            std::size_t j = i + 1;
            int braceDepth = 0;
            while (j < m) {
                if (isPunct(j, '{')) {
                    ++braceDepth;
                } else if (isPunct(j, '}')) {
                    if (braceDepth > 0)
                        --braceDepth;
                } else if (braceDepth == 0 && isPunct(j, ';')) {
                    break;
                } else if (braceDepth == 0 && isIdent(j, "from") && isStringSpec(j + 1)) {
                    out.imports.push_back(RawImport{ toks[j + 1].text, stmtLine, false, false, 0, {} });
                    i = j + 1;
                    break;
                } else if (braceDepth == 0 && toks[j].kind == JsToken::Kind::ident &&
                           (toks[j].text == "import" || toks[j].text == "export" || toks[j].text == "const" ||
                            toks[j].text == "let" || toks[j].text == "var" || toks[j].text == "function" ||
                            toks[j].text == "class")) {
                    break;
                }
                ++j;
            }
            continue;
        }

        // 2. export ... from 'spec'
        if (toks[i].text == "export") {
            int stmtLine = toks[i].line;
            std::size_t j = i + 1;
            if (isIdent(j, "type"))
                ++j;
            if (isPunct(j, '*')) {
                ++j;
                if (isIdent(j, "as") && j + 1 < m && toks[j + 1].kind == JsToken::Kind::ident)
                    j += 2;
                if (isIdent(j, "from") && isStringSpec(j + 1)) {
                    out.imports.push_back(RawImport{ toks[j + 1].text, stmtLine, false, false, 0, {} });
                    i = j + 1;
                }
            } else if (isPunct(j, '{')) {
                int depth = 1;
                ++j;
                while (j < m && depth > 0) {
                    if (isPunct(j, '{'))
                        ++depth;
                    else if (isPunct(j, '}'))
                        --depth;
                    ++j;
                }
                if (isIdent(j, "from") && isStringSpec(j + 1)) {
                    out.imports.push_back(RawImport{ toks[j + 1].text, stmtLine, false, false, 0, {} });
                    i = j + 1;
                }
            }
            continue;
        }

        // 3. require('spec')
        if (toks[i].text == "require") {
            if (i > 0 && toks[i - 1].kind == JsToken::Kind::ident &&
                (toks[i - 1].text == "function" || toks[i - 1].text == "const" || toks[i - 1].text == "let" ||
                 toks[i - 1].text == "var" || toks[i - 1].text == "class"))
                continue;
            if (isPunct(i + 1, '(')) {
                int callLine = toks[i].line;
                if (isStringSpec(i + 2) && isPunct(i + 3, ')')) {
                    out.imports.push_back(RawImport{ toks[i + 2].text, callLine, false, false, 0, {} });
                    i += 3;
                } else if (!isPunct(i + 2, ')')) {
                    ++out.dynamicImports;
                }
            }
            continue;
        }
    }

    return out;
}

// Python token-based parser: handles # comments, single/triple-quoted strings, line continuations,
// parenthesized multi-line imports, relative imports, and dynamic importlib/__import__.
struct PyToken {
    enum class Kind {
        ident,
        dot,
        comma,
        star,
        lparen,
        rparen,
        semi,
        colon,
        newline,
        other
    };
    Kind kind = Kind::other;
    std::string text;
    int line = 1;
};

std::vector<PyToken> lexPython(std::string_view src)
{
    std::vector<PyToken> toks;
    const std::size_t n = src.size();
    std::size_t i = 0;
    int line = 1;
    int bracketDepth = 0;

    auto isStringPrefixChar = [](char c) {
        char l = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return l == 'r' || l == 'u' || l == 'b' || l == 'f';
    };

    auto skipPyString = [&](std::size_t quotePos) {
        char q = src[quotePos];
        bool triple = (quotePos + 2 < n && src[quotePos + 1] == q && src[quotePos + 2] == q);
        i = quotePos + (triple ? 3 : 1);
        while (i < n) {
            if (src[i] == '\\' && i + 1 < n) {
                if (src[i + 1] == '\n')
                    ++line;
                i += 2;
            } else if (triple && src[i] == q && i + 2 < n && src[i + 1] == q && src[i + 2] == q) {
                i += 3;
                return;
            } else if (!triple && src[i] == q) {
                ++i;
                return;
            } else if (src[i] == '\n') {
                ++line;
                ++i;
                if (!triple)
                    return;
            } else {
                ++i;
            }
        }
    };

    while (i < n) {
        char c = src[i];
        if (c == '\\') {
            if (i + 1 < n && src[i + 1] == '\n') {
                ++line;
                i += 2;
                continue;
            }
            if (i + 2 < n && src[i + 1] == '\r' && src[i + 2] == '\n') {
                ++line;
                i += 3;
                continue;
            }
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f') {
            ++i;
            continue;
        }
        if (c == '#') {
            while (i < n && src[i] != '\n')
                ++i;
            continue;
        }
        if (c == '\n') {
            if (bracketDepth == 0 && !toks.empty() && toks.back().kind != PyToken::Kind::newline)
                toks.push_back({ PyToken::Kind::newline, "", line });
            ++line;
            ++i;
            continue;
        }
        // String literal with optional 1-2 char prefix (r, u, b, f, rb, br, rf, fr)
        if (c == '\'' || c == '"') {
            int startLine = line;
            skipPyString(i);
            toks.push_back({ PyToken::Kind::other, "", startLine });
            continue;
        }
        if (isStringPrefixChar(c)) {
            std::size_t qPos = std::string_view::npos;
            if (i + 1 < n && (src[i + 1] == '\'' || src[i + 1] == '"'))
                qPos = i + 1;
            else if (i + 2 < n && isStringPrefixChar(src[i + 1]) && (src[i + 2] == '\'' || src[i + 2] == '"'))
                qPos = i + 2;
            if (qPos != std::string_view::npos) {
                int startLine = line;
                skipPyString(qPos);
                toks.push_back({ PyToken::Kind::other, "", startLine });
                continue;
            }
        }
        if (isPyIdentStart(c)) {
            int startLine = line;
            std::size_t start = i;
            ++i;
            while (i < n && isPyIdentCont(src[i]))
                ++i;
            toks.push_back({ PyToken::Kind::ident, std::string(src.substr(start, i - start)), startLine });
            continue;
        }
        if (c == '(' || c == '[' || c == '{') {
            ++bracketDepth;
            toks.push_back({ c == '(' ? PyToken::Kind::lparen : PyToken::Kind::other, std::string(1, c), line });
            ++i;
            continue;
        }
        if (c == ')' || c == ']' || c == '}') {
            if (bracketDepth > 0)
                --bracketDepth;
            toks.push_back({ c == ')' ? PyToken::Kind::rparen : PyToken::Kind::other, std::string(1, c), line });
            ++i;
            continue;
        }
        if (c == '.') {
            toks.push_back({ PyToken::Kind::dot, ".", line });
            ++i;
            continue;
        }
        if (c == ',') {
            toks.push_back({ PyToken::Kind::comma, ",", line });
            ++i;
            continue;
        }
        if (c == '*') {
            toks.push_back({ PyToken::Kind::star, "*", line });
            ++i;
            continue;
        }
        if (c == ';') {
            toks.push_back({ PyToken::Kind::semi, ";", line });
            ++i;
            continue;
        }
        if (c == ':') {
            toks.push_back({ PyToken::Kind::colon, ":", line });
            ++i;
            continue;
        }
        toks.push_back({ PyToken::Kind::other, "", line });
        ++i;
    }
    return toks;
}

ParseOutput parsePythonImports(std::string_view src)
{
    ParseOutput out;
    std::vector<PyToken> toks = lexPython(src);
    const std::size_t m = toks.size();

    auto atStmtBoundary = [&](std::size_t idx) {
        if (idx == 0)
            return true;
        auto k = toks[idx - 1].kind;
        return k == PyToken::Kind::newline || k == PyToken::Kind::semi || k == PyToken::Kind::colon;
    };

    auto readDottedName = [&](std::size_t& idx) -> std::string {
        std::string name;
        if (idx >= m || toks[idx].kind != PyToken::Kind::ident)
            return name;
        name = toks[idx++].text;
        while (idx + 1 < m && toks[idx].kind == PyToken::Kind::dot && toks[idx + 1].kind == PyToken::Kind::ident) {
            name.push_back('.');
            name.append(toks[idx + 1].text);
            idx += 2;
        }
        return name;
    };

    for (std::size_t i = 0; i < m; ++i) {
        if (toks[i].kind != PyToken::Kind::ident)
            continue;

        // Dynamic imports anywhere in expression position:
        // importlib.import_module(...) or bare __import__(...)
        if (toks[i].text == "__import__" && (i == 0 || toks[i - 1].kind != PyToken::Kind::dot) &&
            i + 1 < m && toks[i + 1].kind == PyToken::Kind::lparen) {
            ++out.dynamicImports;
            continue;
        }
        if (toks[i].text == "import_module" && i >= 2 && toks[i - 1].kind == PyToken::Kind::dot &&
            toks[i - 2].kind == PyToken::Kind::ident && toks[i - 2].text == "importlib" &&
            i + 1 < m && toks[i + 1].kind == PyToken::Kind::lparen) {
            ++out.dynamicImports;
            continue;
        }

        if (!atStmtBoundary(i))
            continue;

        // import a.b [as x], c [as y]
        if (toks[i].text == "import") {
            int stmtLine = toks[i].line;
            std::size_t j = i + 1;
            while (j < m && toks[j].kind != PyToken::Kind::newline && toks[j].kind != PyToken::Kind::semi) {
                std::string mod = readDottedName(j);
                if (mod.empty())
                    break;
                out.imports.push_back(RawImport{ std::move(mod), stmtLine, false, false, 0, {} });
                if (j + 1 < m && toks[j].kind == PyToken::Kind::ident && toks[j].text == "as" &&
                    toks[j + 1].kind == PyToken::Kind::ident) {
                    j += 2;
                }
                if (j < m && toks[j].kind == PyToken::Kind::comma)
                    ++j;
                else
                    break;
            }
            i = (j > i) ? (j - 1) : i;
            continue;
        }

        // from <dots><module> import <names>
        if (toks[i].text == "from") {
            int stmtLine = toks[i].line;
            std::size_t j = i + 1;
            int dots = 0;
            while (j < m && toks[j].kind == PyToken::Kind::dot) {
                ++dots;
                ++j;
            }
            std::string mod;
            if (!(j < m && toks[j].kind == PyToken::Kind::ident && toks[j].text == "import"))
                mod = readDottedName(j);
            if (j >= m || toks[j].kind != PyToken::Kind::ident || toks[j].text != "import")
                continue;
            ++j; // past 'import'

            bool parenthesized = false;
            if (j < m && toks[j].kind == PyToken::Kind::lparen) {
                parenthesized = true;
                ++j;
            }

            std::vector<std::string> names;
            while (j < m) {
                if (parenthesized && toks[j].kind == PyToken::Kind::rparen) {
                    ++j;
                    break;
                }
                if (!parenthesized && (toks[j].kind == PyToken::Kind::newline || toks[j].kind == PyToken::Kind::semi))
                    break;
                if (toks[j].kind == PyToken::Kind::star) {
                    names.push_back("*");
                    ++j;
                } else if (toks[j].kind == PyToken::Kind::ident) {
                    names.push_back(toks[j].text);
                    ++j;
                    if (j + 1 < m && toks[j].kind == PyToken::Kind::ident && toks[j].text == "as" &&
                        toks[j + 1].kind == PyToken::Kind::ident) {
                        j += 2;
                    }
                } else {
                    break;
                }
                if (j < m && toks[j].kind == PyToken::Kind::comma)
                    ++j;
            }

            std::string spec = std::string(static_cast<std::size_t>(dots), '.') + mod;
            out.imports.push_back(RawImport{ std::move(spec), stmtLine, false, dots > 0, dots, std::move(names) });
            i = (j > i) ? (j - 1) : i;
            continue;
        }
    }

    return out;
}

// --- Workspace discovery & graph construction ---

struct ScanConfig {
    std::string rootAbs;
    std::vector<SourceLang> langs;
    std::vector<GrepIgnoreRule> excludes;
    std::vector<GrepIgnoreRule> testGlobs;
    std::vector<std::string> extraIncludeDirs;
    std::vector<std::string> extraPythonPaths;
    std::string compileCommandsPath;
    bool noCompileCommands = false;
    std::string tsconfigPath;
    bool noIgnore = false;
    unsigned threads = 0;
};

struct ScanStats {
    std::size_t scannedFiles = 0;
    std::size_t parsedFiles = 0;
    std::size_t readErrors = 0;
    std::size_t ignoredSkipped = 0;
    std::size_t skippedSymlinks = 0;
    bool compileCommandsUsed = false;
    bool tsconfigUsed = false;
    std::size_t dynamicImports = 0;
};

struct UnresolvedRef {
    std::string specifier;
    int line = 1;
};

struct FileNode {
    std::string file; // repo-relative, '/' separated
    SourceLang lang = SourceLang::cpp;
    std::string role; // "test", "header", "entry", "source"
    bool compileUnit = false;
    std::vector<int> deps;     // sorted unique node indices this file imports/includes
    std::vector<int> rdeps;    // sorted unique node indices that import/include this file
    std::vector<std::string> external;
    std::vector<UnresolvedRef> unresolved;
    std::size_t dynamicImports = 0;
};

struct CycleInfo {
    std::vector<int> nodes; // sorted SCC node indices
    std::vector<int> cycle; // shortest directed cycle witness [v0, ..., v0]
    bool shortestInScc = true;
};

struct LockGroup {
    std::string id;
    std::string reason; // "cycle", "shared-interface", "high-fan-in"
    std::vector<int> files;
    std::vector<int> sharedWith;
};

struct DepGraph {
    std::string rootAbs;
    ScanStats stats;
    std::vector<FileNode> nodes;
    std::unordered_map<std::string, int> exactIndex;
    std::unordered_map<std::string, int> lookupIndex; // lowered on Windows, exact on POSIX
    std::vector<CycleInfo> cycles;
    std::vector<LockGroup> lockGroups;

    int findNode(std::string_view relPath) const
    {
        std::string norm = normalizeLexicalPath(relPath);
        if (auto it = exactIndex.find(norm); it != exactIndex.end())
            return it->second;
#ifdef _WIN32
        if (auto it = lookupIndex.find(pathLookupKey(norm)); it != lookupIndex.end())
            return it->second;
#endif
        return -1;
    }
};

struct IgnoreScope {
    std::string dirPrefix; // "" for root, else "a/b/"
    std::vector<GrepIgnoreRule> rules;
    std::shared_ptr<const IgnoreScope> parent;
};

bool isIgnoredByScopes(const std::shared_ptr<const IgnoreScope>& scope, std::string_view relPath, bool isDir)
{
    for (const IgnoreScope* cur = scope.get(); cur != nullptr; cur = cur->parent.get()) {
        if (!cur->dirPrefix.empty() && !relPath.starts_with(cur->dirPrefix))
            continue;
        std::string_view sub = relPath.substr(cur->dirPrefix.size());
        if (auto decision = grepIgnoreDecision(cur->rules, sub, isDir))
            return *decision;
    }
    return false;
}

struct DiscoveredFile {
    std::string relPath;
    std::string absPath;
    SourceLang lang;
};

// Iteratively walks rootAbs, honoring nested .gitignore files and --exclude globs, skipping
// symlinks/junctions safely and sorting discovered source files deterministically.
std::vector<DiscoveredFile> discoverWorkspaceFiles(const ScanConfig& cfg, ScanStats& stats)
{
    std::vector<DiscoveredFile> files;

    struct DirTask {
        std::string relDir; // "" for root, else "a/b"
        std::string absDir;
        std::shared_ptr<const IgnoreScope> scope;
    };

    std::vector<DirTask> stack;
    stack.push_back({ "", cfg.rootAbs, nullptr });

    auto langAllowed = [&](SourceLang lang) {
        if (cfg.langs.empty())
            return true;
        return std::find(cfg.langs.begin(), cfg.langs.end(), lang) != cfg.langs.end();
    };

    while (!stack.empty()) {
        DirTask cur = std::move(stack.back());
        stack.pop_back();

        std::shared_ptr<const IgnoreScope> activeScope = cur.scope;
        if (!cfg.noIgnore) {
            std::string giPath = joinPath(cur.absDir, ".gitignore");
            std::error_code ec;
            if (std::filesystem::is_regular_file(pathFromUtf8(giPath), ec)) {
                if (auto bytes = readFile(giPath)) {
                    auto rules = parseGrepIgnoreFile(*bytes);
                    if (!rules.empty()) {
                        auto nextScope = std::make_shared<IgnoreScope>();
                        nextScope->dirPrefix = cur.relDir.empty() ? std::string() : (cur.relDir + "/");
                        nextScope->rules = std::move(rules);
                        nextScope->parent = activeScope;
                        activeScope = std::move(nextScope);
                    }
                }
            }
        }

        std::error_code ec;
        std::filesystem::directory_iterator it(pathFromUtf8(cur.absDir), std::filesystem::directory_options::skip_permission_denied, ec);
        if (ec)
            continue;

        std::vector<DirTask> subdirs;
        for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            const std::filesystem::path entryPath = it->path();
            std::string name = pathToUtf8(entryPath.filename());
            if (name.empty() || name == "." || name == "..")
                continue;
            if (name == ".git") {
                ++stats.ignoredSkipped;
                continue;
            }

            std::error_code stEc;
            std::filesystem::file_status symStatus = it->symlink_status(stEc);
            if (stEc)
                continue;
            if (std::filesystem::is_symlink(symStatus)) {
                ++stats.skippedSymlinks;
                continue;
            }

            bool isDir = std::filesystem::is_directory(symStatus);
            bool isReg = std::filesystem::is_regular_file(symStatus);
            if (!isDir && !isReg)
                continue;

            std::string rel = cur.relDir.empty() ? name : (cur.relDir + "/" + name);
            if ((!cfg.noIgnore && isIgnoredByScopes(activeScope, rel, isDir)) ||
                matchesAnyGlob(cfg.excludes, rel, isDir)) {
                ++stats.ignoredSkipped;
                continue;
            }

            if (isDir) {
                subdirs.push_back({ std::move(rel), joinPath(cur.absDir, name), activeScope });
            } else {
                ++stats.scannedFiles;
                if (auto lang = detectLanguage(rel); lang && langAllowed(*lang))
                    files.push_back({ std::move(rel), joinPath(cur.absDir, name), *lang });
            }
        }

        // Push subdirectories in reverse sorted order so traversal is deterministic.
        std::sort(subdirs.begin(), subdirs.end(), [](const DirTask& a, const DirTask& b) { return a.relDir > b.relDir; });
        for (auto& sd : subdirs)
            stack.push_back(std::move(sd));
    }

    std::sort(files.begin(), files.end(), [](const DiscoveredFile& a, const DiscoveredFile& b) { return a.relPath < b.relPath; });
    return files;
}

// Strongly connected components of an `int`-indexed graph, through the shared `size_t` routine.
std::vector<std::vector<int>> computeTarjanSccs(int n, const std::vector<std::vector<int>>& adj)
{
    std::vector<std::vector<std::size_t>> wide(static_cast<std::size_t>(n));
    for (std::size_t u = 0; u < wide.size(); ++u)
        wide[u].assign(adj[u].begin(), adj[u].end());
    std::vector<std::vector<int>> sccs;
    for (const auto& comp : stronglyConnectedComponents(wide))
        sccs.emplace_back(comp.begin(), comp.end());
    return sccs;
}

// Finds shortest directed cycle inside one cyclic SCC (exact across all nodes if |SCC| <= 256,
// else from lexicographically smallest node).
CycleInfo computeCycleWitness(const std::vector<int>& scc, const std::vector<std::vector<int>>& adj)
{
    CycleInfo info;
    info.nodes = scc;
    if (scc.size() == 1) {
        info.cycle = { scc[0], scc[0] };
        info.shortestInScc = true;
        return info;
    }

    std::unordered_set<int> inScc(scc.begin(), scc.end());
    info.shortestInScc = (scc.size() <= 256);
    std::vector<int> starts = info.shortestInScc ? scc : std::vector<int>{ scc[0] };

    std::vector<int> bestCycle;
    for (int src : starts) {
        std::unordered_map<int, int> parent;
        std::queue<int> q;
        for (int nxt : adj[static_cast<std::size_t>(src)]) {
            if (!inScc.contains(nxt))
                continue;
            if (nxt == src) {
                std::vector<int> cand = { src, src };
                if (bestCycle.empty() || cand.size() < bestCycle.size() || (cand.size() == bestCycle.size() && cand < bestCycle))
                    bestCycle = std::move(cand);
                break;
            }
            if (!parent.contains(nxt)) {
                parent[nxt] = src;
                q.push(nxt);
            }
        }
        bool found = false;
        while (!q.empty() && !found) {
            int u = q.front();
            q.pop();
            for (int v : adj[static_cast<std::size_t>(u)]) {
                if (!inScc.contains(v))
                    continue;
                if (v == src) {
                    // Reconstruct cycle [src, ..., u, src] and rotate to smallest vertex.
                    std::vector<int> ring;
                    int cur = u;
                    while (cur != src) {
                        ring.push_back(cur);
                        cur = parent[cur];
                    }
                    ring.push_back(src);
                    std::reverse(ring.begin(), ring.end());
                    auto minIt = std::min_element(ring.begin(), ring.end());
                    std::rotate(ring.begin(), minIt, ring.end());
                    ring.push_back(ring.front());
                    if (bestCycle.empty() || ring.size() < bestCycle.size() ||
                        (ring.size() == bestCycle.size() && ring < bestCycle))
                        bestCycle = std::move(ring);
                    found = true;
                    break;
                }
                if (!parent.contains(v)) {
                    parent[v] = u;
                    q.push(v);
                }
            }
        }
    }

    info.cycle = std::move(bestCycle);
    return info;
}

std::vector<CycleInfo> findCycles(int n, const std::vector<std::vector<int>>& adj)
{
    auto sccs = computeTarjanSccs(n, adj);
    std::vector<CycleInfo> cycles;
    for (const auto& scc : sccs) {
        bool isCyclic = scc.size() > 1;
        if (!isCyclic && scc.size() == 1) {
            const auto& edges = adj[static_cast<std::size_t>(scc[0])];
            isCyclic = std::find(edges.begin(), edges.end(), scc[0]) != edges.end();
        }
        if (isCyclic)
            cycles.push_back(computeCycleWitness(scc, adj));
    }
    std::sort(cycles.begin(), cycles.end(), [](const CycleInfo& a, const CycleInfo& b) { return a.nodes < b.nodes; });
    return cycles;
}

std::expected<DepGraph, std::string> buildDependencyGraph(const ScanConfig& cfg)
{
    DepGraph g;
    g.rootAbs = cfg.rootAbs;

    auto compileDb = loadCompileDb(cfg.rootAbs, cfg.compileCommandsPath, cfg.noCompileCommands);
    if (!compileDb)
        return std::unexpected(compileDb.error());
    g.stats.compileCommandsUsed = compileDb->used;

    auto tsCfg = loadTsConfig(cfg.rootAbs, cfg.tsconfigPath);
    if (!tsCfg)
        return std::unexpected(tsCfg.error());
    g.stats.tsconfigUsed = tsCfg->used;

    std::vector<DiscoveredFile> discovered = discoverWorkspaceFiles(cfg, g.stats);
    const std::size_t n = discovered.size();
    g.nodes.resize(n);

    for (std::size_t i = 0; i < n; ++i) {
        g.nodes[i].file = discovered[i].relPath;
        g.nodes[i].lang = discovered[i].lang;
        g.nodes[i].compileUnit = compileDb->compileUnits.contains(pathLookupKey(discovered[i].relPath));
        g.exactIndex.emplace(discovered[i].relPath, static_cast<int>(i));
        g.lookupIndex.emplace(pathLookupKey(discovered[i].relPath), static_cast<int>(i));
    }

    // Read & parse files (optionally parallel when n >= 64; each index writes only to its own slot).
    struct FileParseResult {
        bool readOk = false;
        ParseOutput parsed;
    };
    std::vector<FileParseResult> parsed(n);

    unsigned workers = cfg.threads;
    if (workers == 0) {
        unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        workers = (n >= 64) ? std::min<unsigned>(hw, 8u) : 1u;
    }
    workers = std::min<unsigned>(workers, static_cast<unsigned>(std::max<std::size_t>(1, n)));

    auto parseRange = [&](std::size_t lo, std::size_t hi) {
        for (std::size_t idx = lo; idx < hi; ++idx) {
            auto mapped = mapFile(discovered[idx].absPath);
            if (!mapped) {
                parsed[idx].readOk = false;
                continue;
            }
            parsed[idx].readOk = true;
            std::string_view bytes = mapped->bytes();
            switch (discovered[idx].lang) {
            case SourceLang::cpp:    parsed[idx].parsed = parseCppImports(bytes); break;
            case SourceLang::js:
            case SourceLang::ts:     parsed[idx].parsed = parseJsTsImports(bytes); break;
            case SourceLang::python: parsed[idx].parsed = parsePythonImports(bytes); break;
            }
        }
    };

    if (workers <= 1 || n < 2) {
        parseRange(0, n);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(workers);
        std::size_t chunk = (n + workers - 1) / workers;
        for (unsigned t = 0; t < workers; ++t) {
            std::size_t lo = static_cast<std::size_t>(t) * chunk;
            if (lo >= n)
                break;
            std::size_t hi = std::min(n, lo + chunk);
            pool.emplace_back(parseRange, lo, hi);
        }
        for (auto& th : pool)
            th.join();
    }

    // Prepare CLI extra include dirs and Python search roots.
    std::vector<std::string> cliIncludeDirs;
    for (const std::string& d : cfg.extraIncludeDirs) {
        if (isAbsolutePath(d)) {
            appendUnique(cliIncludeDirs, canonicalizePath(d));
        } else {
            std::string under = normalizeLexicalPath(joinPath(cfg.rootAbs, d));
            std::error_code ec;
            if (std::filesystem::is_directory(pathFromUtf8(under), ec))
                appendUnique(cliIncludeDirs, under);
            else
                appendUnique(cliIncludeDirs, canonicalizePath(d));
        }
    }

    std::vector<std::string> pythonRoots;
    appendUnique(pythonRoots, cfg.rootAbs);
    {
        std::error_code ec;
        std::string srcDir = joinPath(cfg.rootAbs, "src");
        if (std::filesystem::is_directory(pathFromUtf8(srcDir), ec))
            appendUnique(pythonRoots, normalizeLexicalPath(srcDir));
    }
    for (const std::string& p : cfg.extraPythonPaths) {
        if (isAbsolutePath(p))
            appendUnique(pythonRoots, canonicalizePath(p));
        else
            appendUnique(pythonRoots, normalizeLexicalPath(joinPath(cfg.rootAbs, p)));
    }

    // Resolution helpers
    auto tryLookupAbs = [&](std::string_view absCand) -> int {
        std::string norm = normalizeLexicalPath(absCand);
        if (auto rel = underRoot(norm, cfg.rootAbs))
            return g.findNode(*rel);
        return -1;
    };

    auto existsOnDisk = [](std::string_view absCand) -> bool {
        std::error_code ec;
        return std::filesystem::is_regular_file(pathFromUtf8(absCand), ec);
    };

    auto probeJsTsAbs = [&](std::string_view absBase) -> int {
        std::string base = normalizeLexicalPath(absBase);
        if (int hit = tryLookupAbs(base); hit >= 0)
            return hit;

        // NodeNext ESM extension remapping (.js -> .ts/.tsx/.d.ts, .mjs -> .mts, .cjs -> .cts)
        std::string lowerBase = lowered(base);
        if (lowerBase.ends_with(".js")) {
            std::string stem = base.substr(0, base.size() - 3);
            for (std::string_view ext : { ".ts", ".tsx", ".d.ts" })
                if (int hit = tryLookupAbs(stem + std::string(ext)); hit >= 0)
                    return hit;
        } else if (lowerBase.ends_with(".mjs")) {
            std::string stem = base.substr(0, base.size() - 4);
            for (std::string_view ext : { ".mts", ".d.mts" })
                if (int hit = tryLookupAbs(stem + std::string(ext)); hit >= 0)
                    return hit;
        } else if (lowerBase.ends_with(".cjs")) {
            std::string stem = base.substr(0, base.size() - 4);
            for (std::string_view ext : { ".cts", ".d.cts" })
                if (int hit = tryLookupAbs(stem + std::string(ext)); hit >= 0)
                    return hit;
        } else if (lowerBase.ends_with(".jsx")) {
            std::string stem = base.substr(0, base.size() - 4);
            if (int hit = tryLookupAbs(stem + ".tsx"); hit >= 0)
                return hit;
        }

        constexpr std::string_view exts[] = { ".ts", ".tsx", ".d.ts", ".mts", ".cts", ".js", ".jsx", ".mjs", ".cjs" };
        for (std::string_view ext : exts) {
            if (int hit = tryLookupAbs(base + std::string(ext)); hit >= 0)
                return hit;
        }
        for (std::string_view ext : exts) {
            if (int hit = tryLookupAbs(base + "/index" + std::string(ext)); hit >= 0)
                return hit;
        }
        return -1;
    };

    auto probePythonAbs = [&](std::string_view baseDir, std::string_view dotted) -> int {
        std::string rel(dotted);
        for (char& c : rel)
            if (c == '.')
                c = '/';
        std::string base = rel.empty() ? std::string(baseDir) : joinPath(baseDir, rel);
        if (!rel.empty()) {
            if (int hit = tryLookupAbs(base + ".py"); hit >= 0)
                return hit;
            if (int hit = tryLookupAbs(base + ".pyi"); hit >= 0)
                return hit;
        }
        if (int hit = tryLookupAbs(joinPath(base, "__init__.py")); hit >= 0)
            return hit;
        if (int hit = tryLookupAbs(joinPath(base, "__init__.pyi")); hit >= 0)
            return hit;
        return -1;
    };

    // Sequential deterministic resolution pass over nodes 0..n-1
    for (std::size_t idx = 0; idx < n; ++idx) {
        if (!parsed[idx].readOk) {
            ++g.stats.readErrors;
            continue;
        }
        ++g.stats.parsedFiles;
        FileNode& node = g.nodes[idx];
        node.dynamicImports = parsed[idx].parsed.dynamicImports;
        g.stats.dynamicImports += node.dynamicImports;

        std::string fileDir = parentDirOf(discovered[idx].absPath);
        if (fileDir.empty())
            fileDir = cfg.rootAbs;

        std::vector<int> deps;
        std::set<std::string> externals;
        std::vector<UnresolvedRef> unresolved;

        if (node.lang == SourceLang::cpp) {
            const TuIncludeConfig* tu = nullptr;
            if (auto it = compileDb->byFile.find(pathLookupKey(node.file)); it != compileDb->byFile.end())
                tu = &it->second;

            for (const RawImport& imp : parsed[idx].parsed.imports) {
                std::vector<std::string> searchDirs;
                if (!imp.isSystem) {
                    searchDirs.push_back(fileDir);
                    if (tu != nullptr)
                        for (const auto& d : tu->quoteDirs)
                            appendUnique(searchDirs, d);
                }
                if (tu != nullptr)
                    for (const auto& d : tu->includeDirs)
                        appendUnique(searchDirs, d);
                for (const auto& d : cliIncludeDirs)
                    appendUnique(searchDirs, d);
                for (const auto& d : compileDb->projectIncludeDirs)
                    appendUnique(searchDirs, d);
                if (tu != nullptr)
                    for (const auto& d : tu->systemDirs)
                        appendUnique(searchDirs, d);
                for (const auto& d : compileDb->projectSystemDirs)
                    appendUnique(searchDirs, d);
                if (!imp.isSystem)
                    appendUnique(searchDirs, cfg.rootAbs);

                int targetNode = -1;
                bool resolvedOutsideRoot = false;
                if (isAbsolutePath(imp.specifier)) {
                    targetNode = tryLookupAbs(imp.specifier);
                    if (targetNode < 0 && existsOnDisk(imp.specifier))
                        resolvedOutsideRoot = true;
                } else {
                    for (const std::string& dir : searchDirs) {
                        std::string cand = normalizeLexicalPath(joinPath(dir, imp.specifier));
                        int hit = tryLookupAbs(cand);
                        if (hit >= 0) {
                            targetNode = hit;
                            break;
                        }
                        if (!underRoot(cand, cfg.rootAbs) && existsOnDisk(cand)) {
                            resolvedOutsideRoot = true;
                            break;
                        }
                    }
                }

                if (targetNode >= 0) {
                    deps.push_back(targetNode);
                } else if (imp.isSystem || resolvedOutsideRoot) {
                    externals.insert(imp.specifier);
                } else {
                    unresolved.push_back({ imp.specifier, imp.line });
                }
            }
        } else if (node.lang == SourceLang::js || node.lang == SourceLang::ts) {
            for (const RawImport& imp : parsed[idx].parsed.imports) {
                const std::string& spec = imp.specifier;
                if (spec.empty())
                    continue;
                // Strip query/hash fragments like './a.ts?raw'
                std::string cleanSpec = spec;
                if (std::size_t q = cleanSpec.find_first_of("?#"); q != std::string::npos)
                    cleanSpec.resize(q);

                bool isRel = (cleanSpec == "." || cleanSpec == ".." || cleanSpec.starts_with("./") || cleanSpec.starts_with("../"));
                if (isRel) {
                    int hit = probeJsTsAbs(joinPath(fileDir, cleanSpec));
                    if (hit >= 0)
                        deps.push_back(hit);
                    else
                        unresolved.push_back({ spec, imp.line });
                    continue;
                }

                // Try tsconfig paths aliases
                bool matchedAlias = false;
                int aliasHit = -1;
                if (tsCfg->used && !tsCfg->paths.empty()) {
                    for (const TsPathMapping& m : tsCfg->paths) {
                        std::string captured;
                        bool match = false;
                        if (!m.hasWildcard) {
                            match = (cleanSpec == m.pattern);
                        } else if (cleanSpec.size() >= m.prefix.size() + m.suffix.size() &&
                                   cleanSpec.starts_with(m.prefix) && cleanSpec.ends_with(m.suffix)) {
                            match = true;
                            captured = cleanSpec.substr(m.prefix.size(), cleanSpec.size() - m.prefix.size() - m.suffix.size());
                        }
                        if (!match)
                            continue;
                        matchedAlias = true;
                        for (const std::string& target : m.targets) {
                            std::string expanded = target;
                            if (m.hasWildcard) {
                                if (std::size_t pos = expanded.find('*'); pos != std::string::npos)
                                    expanded.replace(pos, 1, captured);
                            }
                            std::string candAbs = isAbsolutePath(expanded) ? expanded : joinPath(tsCfg->baseDir, expanded);
                            int hit = probeJsTsAbs(candAbs);
                            if (hit >= 0) {
                                aliasHit = hit;
                                break;
                            }
                        }
                        if (aliasHit >= 0)
                            break;
                    }
                }
                if (aliasHit >= 0) {
                    deps.push_back(aliasHit);
                    continue;
                }
                if (matchedAlias) {
                    unresolved.push_back({ spec, imp.line });
                    continue;
                }

                // Try tsconfig baseUrl
                if (tsCfg->used && tsCfg->hasBaseUrl) {
                    int hit = probeJsTsAbs(joinPath(tsCfg->baseDir, cleanSpec));
                    if (hit >= 0) {
                        deps.push_back(hit);
                        continue;
                    }
                }

                externals.insert(spec);
            }
        } else if (node.lang == SourceLang::python) {
            for (const RawImport& imp : parsed[idx].parsed.imports) {
                if (imp.isRelative) {
                    // Climb (relativeDots - 1) directories from fileDir.
                    std::string baseDir = fileDir;
                    bool escaped = false;
                    for (int k = 1; k < imp.relativeDots; ++k) {
                        std::string p = parentDirOf(baseDir);
                        if (p.empty() || !underRoot(baseDir, cfg.rootAbs)) {
                            escaped = true;
                            break;
                        }
                        baseDir = std::move(p);
                    }
                    // Ensure baseDir is inside or equal to rootAbs.
                    if (!escaped && pathLookupKey(baseDir) != pathLookupKey(cfg.rootAbs) && !underRoot(baseDir, cfg.rootAbs))
                        escaped = true;
                    if (escaped) {
                        unresolved.push_back({ imp.specifier, imp.line });
                        continue;
                    }

                    std::string modPart = imp.specifier.substr(static_cast<std::size_t>(imp.relativeDots));
                    bool anyResolved = false;
                    bool needBaseModule = imp.importedNames.empty();
                    for (const std::string& nm : imp.importedNames) {
                        if (nm == "*") {
                            needBaseModule = true;
                            continue;
                        }
                        std::string subDotted = modPart.empty() ? nm : (modPart + "." + nm);
                        int subHit = probePythonAbs(baseDir, subDotted);
                        if (subHit >= 0) {
                            deps.push_back(subHit);
                            anyResolved = true;
                        } else {
                            needBaseModule = true;
                        }
                    }
                    if (needBaseModule) {
                        int baseHit = probePythonAbs(baseDir, modPart);
                        if (baseHit >= 0) {
                            deps.push_back(baseHit);
                            anyResolved = true;
                        } else {
                            // A named symbol could not resolve as a child module and base module doesn't exist.
                            unresolved.push_back({ imp.specifier, imp.line });
                            continue;
                        }
                    }
                    if (!anyResolved)
                        unresolved.push_back({ imp.specifier, imp.line });
                } else if (!imp.importedNames.empty()) {
                    // Absolute `from pkg import a, b`
                    bool anyResolved = false;
                    for (const std::string& rootDir : pythonRoots) {
                        bool needBase = false;
                        for (const std::string& nm : imp.importedNames) {
                            if (nm == "*") {
                                needBase = true;
                                continue;
                            }
                            int subHit = probePythonAbs(rootDir, imp.specifier + "." + nm);
                            if (subHit >= 0) {
                                deps.push_back(subHit);
                                anyResolved = true;
                            } else {
                                needBase = true;
                            }
                        }
                        if (needBase) {
                            int baseHit = probePythonAbs(rootDir, imp.specifier);
                            if (baseHit >= 0) {
                                deps.push_back(baseHit);
                                anyResolved = true;
                            }
                        }
                        if (anyResolved)
                            break;
                    }
                    if (!anyResolved)
                        externals.insert(imp.specifier);
                } else {
                    // Absolute `import a.b.c` -> try a.b.c, then a.b, then a
                    int hit = -1;
                    for (const std::string& rootDir : pythonRoots) {
                        std::string cur = imp.specifier;
                        while (!cur.empty()) {
                            hit = probePythonAbs(rootDir, cur);
                            if (hit >= 0)
                                break;
                            std::size_t dot = cur.rfind('.');
                            if (dot == std::string::npos)
                                break;
                            cur.resize(dot);
                        }
                        if (hit >= 0)
                            break;
                    }
                    if (hit >= 0)
                        deps.push_back(hit);
                    else
                        externals.insert(imp.specifier);
                }
            }
        }

        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
        node.deps = std::move(deps);
        node.external.assign(externals.begin(), externals.end());
        node.unresolved = std::move(unresolved);
    }

    // Build reverse edges (rdeps) deterministically
    for (std::size_t u = 0; u < n; ++u) {
        for (int v : g.nodes[u].deps)
            g.nodes[static_cast<std::size_t>(v)].rdeps.push_back(static_cast<int>(u));
    }
    for (auto& node : g.nodes)
        std::sort(node.rdeps.begin(), node.rdeps.end());

    // Classify roles
    for (auto& node : g.nodes) {
        if (isTestPath(node.file, cfg.testGlobs))
            node.role = "test";
        else if (isHeaderPath(node.file))
            node.role = "header";
        else if (node.compileUnit || isEntryFileName(node.file) || node.rdeps.empty())
            node.role = "entry";
        else
            node.role = "source";
    }

    // Cycles via iterative Tarjan SCC
    std::vector<std::vector<int>> adj(n);
    for (std::size_t u = 0; u < n; ++u)
        adj[u] = g.nodes[u].deps;
    g.cycles = findCycles(static_cast<int>(n), adj);

    // Lock groups: cyclic SCCs + shared interface / high-fan-in files
    std::unordered_set<int> inCycleNode;
    for (const CycleInfo& cyc : g.cycles) {
        LockGroup lg;
        lg.id = "cycle:" + g.nodes[static_cast<std::size_t>(cyc.nodes[0])].file;
        lg.reason = "cycle";
        lg.files = cyc.nodes;
        std::unordered_set<int> memberSet(cyc.nodes.begin(), cyc.nodes.end());
        std::set<int> extRdeps;
        for (int u : cyc.nodes) {
            inCycleNode.insert(u);
            for (int r : g.nodes[static_cast<std::size_t>(u)].rdeps) {
                if (!memberSet.contains(r))
                    extRdeps.insert(r);
            }
        }
        lg.sharedWith.assign(extRdeps.begin(), extRdeps.end());
        g.lockGroups.push_back(std::move(lg));
    }
    for (std::size_t u = 0; u < n; ++u) {
        if (inCycleNode.contains(static_cast<int>(u)))
            continue;
        if (g.nodes[u].rdeps.size() >= 2) {
            LockGroup lg;
            lg.id = "shared:" + g.nodes[u].file;
            lg.reason = (g.nodes[u].role == "header") ? "shared-interface" : "high-fan-in";
            lg.files = { static_cast<int>(u) };
            lg.sharedWith = g.nodes[u].rdeps;
            g.lockGroups.push_back(std::move(lg));
        }
    }

    return g;
}

// --- --emit-plan builder (strict forge plan schema compatibility) ---

enum class PlanDirection {
    bottomUp,
    topDown
};

enum class PlanGroupBy {
    file,
    dir
};

struct EmitPlanOptions {
    PlanDirection direction = PlanDirection::bottomUp;
    PlanGroupBy groupBy = PlanGroupBy::file;
    bool lockShared = false;
    bool strictAcyclic = false;
};

struct ImpactMetaForPlan {
    bool isImpact = false;
    std::unordered_map<int, int> nodeDistance; // 0 = changed, 1 = direct, >=2 = transitive
};

// Emits a valid acyclic forge plan JSON document on out (or returns an error string for exit 1).
std::expected<std::string, std::string> emitForgePlanJson(const DepGraph& g, const std::vector<int>& activeNodes,
                                                          const EmitPlanOptions& opts, const ImpactMetaForPlan& impMeta,
                                                          std::string_view sourceLabel)
{
    std::unordered_set<int> activeSet(activeNodes.begin(), activeNodes.end());

    // Step 1: group active files into initial units (by file or parent directory).
    struct Unit {
        std::string label;
        std::vector<int> files;
    };
    std::vector<Unit> units;
    std::unordered_map<int, int> nodeToUnit;

    if (opts.groupBy == PlanGroupBy::file) {
        for (int u : activeNodes) {
            int uid = static_cast<int>(units.size());
            units.push_back({ g.nodes[static_cast<std::size_t>(u)].file, { u } });
            nodeToUnit[u] = uid;
        }
    } else {
        std::map<std::string, std::vector<int>> byDir;
        for (int u : activeNodes) {
            std::string d = parentDirOf(g.nodes[static_cast<std::size_t>(u)].file);
            if (d.empty())
                d = ".";
            byDir[d].push_back(u);
        }
        for (auto& [dir, members] : byDir) {
            int uid = static_cast<int>(units.size());
            std::sort(members.begin(), members.end());
            for (int u : members)
                nodeToUnit[u] = uid;
            units.push_back({ dir, std::move(members) });
        }
    }

    const int U = static_cast<int>(units.size());
    std::vector<std::vector<int>> unitDeps(static_cast<std::size_t>(U));
    bool hasSelfLoop = false;
    for (int uid = 0; uid < U; ++uid) {
        std::set<int> depSet;
        for (int f : units[static_cast<std::size_t>(uid)].files) {
            for (int d : g.nodes[static_cast<std::size_t>(f)].deps) {
                auto it = nodeToUnit.find(d);
                if (it == nodeToUnit.end())
                    continue;
                if (it->second == uid) {
                    if (opts.groupBy == PlanGroupBy::file && f == d)
                        hasSelfLoop = true;
                } else {
                    depSet.insert(it->second);
                }
            }
        }
        unitDeps[static_cast<std::size_t>(uid)].assign(depSet.begin(), depSet.end());
    }

    // Step 2: collapse SCCs so emitted plan is always a valid acyclic DAG (unless --strict-acyclic).
    auto sccs = computeTarjanSccs(U, unitDeps);
    std::size_t collapsedCycles = 0;
    for (const auto& scc : sccs) {
        if (scc.size() > 1)
            ++collapsedCycles;
    }
    if (hasSelfLoop)
        ++collapsedCycles;
    if (opts.strictAcyclic && collapsedCycles > 0)
        return std::unexpected("cannot emit acyclic plan: dependency graph contains cycle(s)");

    // Sort SCCs deterministically by first unit label.
    std::sort(sccs.begin(), sccs.end(), [&](const std::vector<int>& a, const std::vector<int>& b) {
        return units[static_cast<std::size_t>(a[0])].label < units[static_cast<std::size_t>(b[0])].label;
    });

    const int T = static_cast<int>(sccs.size());
    std::vector<int> unitToTask(static_cast<std::size_t>(U), -1);
    struct PlanTaskOut {
        std::string id;
        std::string group;
        std::vector<std::string> after;
        std::vector<std::string> locks;
        std::vector<std::string> files;
        std::vector<std::string> languages;
        bool collapsedScc = false;
        int minDistance = 0;
    };
    std::vector<PlanTaskOut> tasks(static_cast<std::size_t>(T));

    for (int tid = 0; tid < T; ++tid) {
        const auto& scc = sccs[static_cast<std::size_t>(tid)];
        PlanTaskOut& task = tasks[static_cast<std::size_t>(tid)];
        task.collapsedScc = (scc.size() > 1);
        task.id = task.collapsedScc ? ("scc:" + units[static_cast<std::size_t>(scc[0])].label)
                                    : units[static_cast<std::size_t>(scc[0])].label;

        std::set<int> taskNodeIds;
        std::set<std::string> lockSet;
        std::set<std::string> langSet;
        bool allTest = true;
        bool anyChanged = false;
        int minDist = std::numeric_limits<int>::max();

        for (int uid : scc) {
            unitToTask[static_cast<std::size_t>(uid)] = tid;
            for (int f : units[static_cast<std::size_t>(uid)].files) {
                taskNodeIds.insert(f);
                const FileNode& fn = g.nodes[static_cast<std::size_t>(f)];
                lockSet.insert(fn.file);
                langSet.insert(std::string(langName(fn.lang)));
                if (fn.role != "test")
                    allTest = false;
                if (impMeta.isImpact) {
                    if (auto it = impMeta.nodeDistance.find(f); it != impMeta.nodeDistance.end()) {
                        minDist = std::min(minDist, it->second);
                        if (it->second == 0)
                            anyChanged = true;
                    }
                }
                if (opts.lockShared) {
                    for (int dep : fn.deps) {
                        if (activeSet.contains(dep) && g.nodes[static_cast<std::size_t>(dep)].rdeps.size() >= 2)
                            lockSet.insert(g.nodes[static_cast<std::size_t>(dep)].file);
                    }
                }
            }
        }
        for (int f : taskNodeIds)
            task.files.push_back(g.nodes[static_cast<std::size_t>(f)].file);
        std::sort(task.files.begin(), task.files.end());
        task.locks.assign(lockSet.begin(), lockSet.end());
        task.languages.assign(langSet.begin(), langSet.end());
        task.minDistance = (minDist == std::numeric_limits<int>::max()) ? 0 : minDist;

        if (impMeta.isImpact) {
            if (anyChanged)
                task.group = "changed";
            else if (allTest)
                task.group = "test";
            else
                task.group = "affected";
        } else if (opts.groupBy == PlanGroupBy::dir) {
            task.group = units[static_cast<std::size_t>(scc[0])].label;
        } else {
            std::string d = parentDirOf(task.files[0]);
            task.group = d.empty() ? "." : d;
        }
    }

    // Ensure unique task IDs even if a literal file happened to start with "scc:" (defensive).
    {
        std::unordered_set<std::string> usedIds;
        for (auto& task : tasks) {
            if (!usedIds.insert(task.id).second) {
                int suffix = 2;
                while (!usedIds.insert(task.id + "#" + std::to_string(suffix)).second)
                    ++suffix;
                task.id += "#" + std::to_string(suffix);
            }
        }
    }

    // Step 3: wire condensation DAG edges according to direction.
    std::vector<std::set<int>> taskAfterIdx(static_cast<std::size_t>(T));
    for (int uid = 0; uid < U; ++uid) {
        int tFrom = unitToTask[static_cast<std::size_t>(uid)];
        for (int depUid : unitDeps[static_cast<std::size_t>(uid)]) {
            int tDep = unitToTask[static_cast<std::size_t>(depUid)];
            if (tFrom == tDep)
                continue;
            if (opts.direction == PlanDirection::bottomUp) {
                // uid depends on depUid => depUid must run before uid.
                taskAfterIdx[static_cast<std::size_t>(tFrom)].insert(tDep);
            } else {
                // top-down: uid runs before depUid.
                taskAfterIdx[static_cast<std::size_t>(tDep)].insert(tFrom);
            }
        }
    }
    for (int tid = 0; tid < T; ++tid) {
        for (int predTid : taskAfterIdx[static_cast<std::size_t>(tid)])
            tasks[static_cast<std::size_t>(tid)].after.push_back(tasks[static_cast<std::size_t>(predTid)].id);
        std::sort(tasks[static_cast<std::size_t>(tid)].after.begin(), tasks[static_cast<std::size_t>(tid)].after.end());
    }

    std::sort(tasks.begin(), tasks.end(), [](const PlanTaskOut& a, const PlanTaskOut& b) { return a.id < b.id; });

    // Step 4: serialize strictly within forge plan's allowed schema keys.
    JsonWriter w;
    w.beginObject();
    w.key("meta").beginObject()
        .key("source").string(sourceLabel)
        .key("direction").string(opts.direction == PlanDirection::bottomUp ? "bottom-up" : "top-down")
        .key("groupBy").string(opts.groupBy == PlanGroupBy::file ? "file" : "dir")
        .key("collapsedCycles").integer(collapsedCycles)
        .endObject();
    w.key("tasks").beginArray();
    for (const PlanTaskOut& task : tasks) {
        w.beginObject()
            .key("id").string(task.id)
            .key("duration").integer(1)
            .key("group").string(task.group);
        if (!task.after.empty()) {
            w.key("after").beginArray();
            for (const std::string& dep : task.after)
                w.string(dep);
            w.endArray();
        }
        if (!task.locks.empty()) {
            w.key("locks").beginArray();
            for (const std::string& lk : task.locks)
                w.string(lk);
            w.endArray();
        }
        w.key("meta").beginObject();
        if (impMeta.isImpact) {
            std::string_view impactKind = (task.minDistance == 0) ? "changed" : (task.minDistance == 1 ? "direct" : "transitive");
            w.key("impact").string(impactKind);
            w.key("distance").integer(task.minDistance);
        }
        w.key("collapsedScc").boolean(task.collapsedScc);
        w.key("files").beginArray();
        for (const std::string& f : task.files)
            w.string(f);
        w.endArray();
        w.key("languages").beginArray();
        for (const std::string& l : task.languages)
            w.string(l);
        w.endArray();
        w.endObject();
        w.endObject();
    }
    w.endArray().endObject();
    return w.text() + "\n";
}

// --- Shared option parsing helpers ---

std::expected<std::size_t, std::string> parseNonNegNumber(std::string_view cmd, std::string_view opt, std::string_view text)
{
    std::size_t val = 0;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), val);
    if (text.empty() || ec != std::errc() || end != text.data() + text.size() || val > 1000000000u)
        return std::unexpected(std::string(cmd) + ": " + std::string(opt) + " expects a non-negative integer, got '" + std::string(text) + "'");
    return val;
}

std::string mermaidEscapeLabel(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"' || c == '\\')
            out.push_back('_');
        else
            out.push_back(c);
    }
    return out;
}

void writeStatsJson(JsonWriter& w, const ScanStats& stats)
{
    w.beginObject()
        .key("scannedFiles").integer(stats.scannedFiles)
        .key("parsedFiles").integer(stats.parsedFiles)
        .key("readErrors").integer(stats.readErrors)
        .key("ignoredSkipped").integer(stats.ignoredSkipped)
        .key("skippedSymlinks").integer(stats.skippedSymlinks)
        .key("compileCommandsUsed").boolean(stats.compileCommandsUsed)
        .key("tsconfigUsed").boolean(stats.tsconfigUsed)
        .key("dynamicImports").integer(stats.dynamicImports)
        .endObject();
}

void writeLockGroupsJson(JsonWriter& w, const DepGraph& g, const std::vector<LockGroup>& groups)
{
    w.beginArray();
    for (const LockGroup& lg : groups) {
        w.beginObject()
            .key("id").string(lg.id)
            .key("reason").string(lg.reason)
            .key("files").beginArray();
        for (int f : lg.files)
            w.string(g.nodes[static_cast<std::size_t>(f)].file);
        w.endArray()
            .key("sharedWith").beginArray();
        for (int s : lg.sharedWith)
            w.string(g.nodes[static_cast<std::size_t>(s)].file);
        w.endArray()
            .endObject();
    }
    w.endArray();
}

// --- forge deps command ---

constexpr std::string_view depsHelpText =
    "usage: forge deps [options] [root]\n"
    "\n"
    "Polyglot source dependency graph, cycle detection, lock-group analysis, and\n"
    "forge plan emission. Supports C/C++ (#include + compile_commands.json), JS/TS\n"
    "(ESM/CJS + tsconfig.json), and Python.\n"
    "\n"
    "workspace & discovery:\n"
    "  --root <dir>                Workspace root directory (default: .)\n"
    "  --lang <cpp|js|ts|python>   Filter to language(s) (repeatable)\n"
    "  --exclude <glob>            Exclude paths matching gitignore glob (repeatable)\n"
    "  --no-ignore                 Do not read .gitignore files\n"
    "                              (.git is always skipped)\n"
    "  --compile-commands <path>   Explicit compile_commands.json path\n"
    "  --no-compile-commands       Disable compile_commands.json auto-discovery\n"
    "  --tsconfig <path>           Explicit tsconfig.json / jsconfig.json path\n"
    "  -I <dir>                    Additional C/C++ include search directory\n"
    "                              (repeatable)\n"
    "  --python-path <dir>         Additional Python module search root (repeatable)\n"
    "  --test-glob <glob>          Additional test-file glob pattern (repeatable)\n"
    "  -j, --jobs <N>              Worker threads for parsing (1..64;\n"
    "                              deterministic output)\n"
    "\n"
    "filtering & checks:\n"
    "  --of <path>                 Focus subgraph on forward dependencies of path\n"
    "                              (repeatable)\n"
    "  --rdeps-of <path>           Focus subgraph on reverse dependents of path\n"
    "                              (repeatable)\n"
    "  --depth <N>                 Max traversal hops for --of / --rdeps-of\n"
    "  --fail-on-cycle             Exit 1 if any dependency cycle is detected\n"
    "\n"
    "output & plan interoperability:\n"
    "  (default)                   Compact JSON graph, cycles, unresolved refs,\n"
    "                              sharedFiles, lockGroups\n"
    "  --text                      Human-readable summary tables\n"
    "  --mermaid                   Mermaid graph TD diagram\n"
    "  --emit-plan                 Emit a valid forge plan JSON DAG on stdout\n"
    "                              (pipe to forge plan)\n"
    "  --dsm                       Dependency-structure matrix as JSON: units in\n"
    "                              blocks found from the graph's spectrum,\n"
    "                              dependencies first, each wrong-way (upward)\n"
    "                              dependency listed with its cycle\n"
    "  --svg <file>                Also draw the matrix to file as SVG, a row\n"
    "                              depending on a column (implies --dsm)\n"
    "  --blocks <k>                Blocks per connected component for --dsm\n"
    "                              (default: from the largest eigengap)\n"
    "  --direction <bottom-up|top-down>\n"
    "                              Edge direction for --emit-plan\n"
    "                              (default: bottom-up)\n"
    "  --group-by <file|dir>       Unit for --emit-plan and --dsm (default: file)\n"
    "  --lock-shared               Also lock direct shared dependencies in\n"
    "                              --emit-plan\n"
    "  --strict-acyclic            Exit 1 in --emit-plan if cycles exist instead of\n"
    "                              collapsing SCCs\n"
    "  -h, --help                  Show this help text\n";

struct DepsArgs {
    bool help = false;
    std::string root = ".";
    bool hasExplicitRoot = false;
    ScanConfig scan;
    std::vector<std::string> ofPaths;
    std::vector<std::string> rdepsOfPaths;
    std::optional<std::size_t> depth;
    bool failOnCycle = false;
    bool text = false;
    bool mermaid = false;
    bool emitPlan = false;
    EmitPlanOptions planOpts;
    bool dsm = false;                     // --dsm, or implied by --svg
    std::string svgPath;                  // --svg: the picture's path; empty for none
    std::optional<std::size_t> dsmBlocks; // --blocks: blocks per component instead of the eigengap's
};

std::expected<DepsArgs, std::string> parseDepsArgs(std::span<const std::string_view> args)
{
    DepsArgs a;
    bool optionsDone = false;

    auto needVal = [&](std::size_t& i, std::string_view opt, std::string_view attached, bool hasAttached) -> std::expected<std::string_view, std::string> {
        if (hasAttached)
            return attached;
        if (i + 1 >= args.size())
            return std::unexpected("forge deps: " + std::string(opt) + " needs a value");
        return args[++i];
    };

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (!optionsDone && arg == "--") {
            optionsDone = true;
            continue;
        }
        if (!optionsDone && (arg == "-h" || arg == "--help")) {
            a.help = true;
            continue;
        }
        if (!optionsDone && arg.starts_with("-I")) {
            std::string_view val;
            if (arg.size() > 2) {
                val = arg.substr(2);
            } else {
                if (i + 1 >= args.size())
                    return std::unexpected("forge deps: -I needs a directory");
                val = args[++i];
            }
            a.scan.extraIncludeDirs.emplace_back(val);
            continue;
        }
        if (!optionsDone && arg.starts_with("-")) {
            std::string_view name = arg;
            std::string_view attached;
            bool hasAttached = false;
            if (arg.starts_with("--")) {
                if (std::size_t eq = arg.find('='); eq != std::string_view::npos) {
                    name = arg.substr(0, eq);
                    attached = arg.substr(eq + 1);
                    hasAttached = true;
                }
            }
            auto rejectAttached = [&]() -> std::optional<std::string> {
                if (hasAttached)
                    return "forge deps: " + std::string(name) + " takes no value";
                return std::nullopt;
            };

            if (name == "--root") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.root = std::string(*v);
                a.hasExplicitRoot = true;
            } else if (name == "--lang") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                auto lang = parseLangFilter(*v);
                if (!lang)
                    return std::unexpected("forge deps: unknown --lang '" + std::string(*v) + "' (expected cpp, js, ts, or python)");
                a.scan.langs.push_back(*lang);
            } else if (name == "--exclude") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (auto r = parseGrepIgnoreLine(*v))
                    a.scan.excludes.push_back(std::move(*r));
            } else if (name == "--test-glob") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (auto r = parseGrepIgnoreLine(*v))
                    a.scan.testGlobs.push_back(std::move(*r));
            } else if (name == "--compile-commands") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.scan.compileCommandsPath = std::string(*v);
            } else if (name == "--tsconfig") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.scan.tsconfigPath = std::string(*v);
            } else if (name == "--python-path") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.scan.extraPythonPaths.emplace_back(*v);
            } else if (name == "--of") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.ofPaths.emplace_back(*v);
            } else if (name == "--rdeps-of") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.rdepsOfPaths.emplace_back(*v);
            } else if (name == "--depth") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                auto n = parseNonNegNumber("forge deps", name, *v);
                if (!n) return std::unexpected(n.error());
                a.depth = *n;
            } else if (name == "-j" || name == "--jobs") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                auto n = parseNonNegNumber("forge deps", name, *v);
                if (!n || *n == 0 || *n > 64)
                    return std::unexpected("forge deps: " + std::string(name) + " expects 1..64");
                a.scan.threads = static_cast<unsigned>(*n);
            } else if (name == "--direction") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (*v == "bottom-up")
                    a.planOpts.direction = PlanDirection::bottomUp;
                else if (*v == "top-down")
                    a.planOpts.direction = PlanDirection::topDown;
                else
                    return std::unexpected("forge deps: --direction expects bottom-up or top-down, got '" + std::string(*v) + "'");
            } else if (name == "--group-by") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (*v == "file")
                    a.planOpts.groupBy = PlanGroupBy::file;
                else if (*v == "dir")
                    a.planOpts.groupBy = PlanGroupBy::dir;
                else
                    return std::unexpected("forge deps: --group-by expects file or dir, got '" + std::string(*v) + "'");
            } else if (name == "--dsm") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.dsm = true;
            } else if (name == "--svg") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (v->empty())
                    return std::unexpected(std::string("forge deps: --svg needs a file"));
                a.svgPath = std::string(*v);
                a.dsm = true;
            } else if (name == "--blocks") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                auto n = parseNonNegNumber("forge deps", name, *v);
                if (!n || *n == 0)
                    return std::unexpected("forge deps: --blocks expects a count of 1 or more, got '" + std::string(*v) + "'");
                a.dsmBlocks = *n;
            } else if (name == "--no-ignore") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.scan.noIgnore = true;
            } else if (name == "--no-compile-commands") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.scan.noCompileCommands = true;
            } else if (name == "--fail-on-cycle") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.failOnCycle = true;
            } else if (name == "--text") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.text = true;
            } else if (name == "--mermaid") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.mermaid = true;
            } else if (name == "--emit-plan") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.emitPlan = true;
            } else if (name == "--lock-shared") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.planOpts.lockShared = true;
            } else if (name == "--strict-acyclic") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.planOpts.strictAcyclic = true;
            } else if (auto retired = retiredOption("deps", name)) {
                return std::unexpected("forge deps: " + *retired);
            } else {
                return std::unexpected("forge deps: unknown option '" + std::string(name) + "'");
            }
            continue;
        }

        // Positional argument: at most one root directory.
        if (a.hasExplicitRoot)
            return std::unexpected("forge deps: unexpected extra positional argument '" + std::string(arg) + "' (use --of / --rdeps-of to focus on files)");
        a.root = std::string(arg);
        a.hasExplicitRoot = true;
    }

    if (a.help)
        return a;
    int modeCount = static_cast<int>(a.text) + static_cast<int>(a.mermaid) + static_cast<int>(a.emitPlan) + static_cast<int>(a.dsm);
    if (modeCount > 1)
        return std::unexpected("forge deps: --text, --mermaid, --emit-plan, and --dsm (or --svg) are mutually exclusive");
    if (a.dsmBlocks && !a.dsm)
        return std::unexpected(std::string("forge deps: --blocks needs --dsm or --svg"));
    return a;
}

std::expected<int, std::string> resolveSeedNodeInGraph(const DepGraph& g, std::string_view rawPath, std::string_view cmdName)
{
    std::string norm = normalizeLexicalPath(rawPath);
    if (int hit = g.findNode(norm); hit >= 0)
        return hit;
    // Try resolving relative to root or current working directory.
    if (auto rel = relativizeUnderRoot(rawPath, g.rootAbs, g.rootAbs)) {
        if (int hit = g.findNode(*rel); hit >= 0)
            return hit;
    }
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::weakly_canonical(pathFromUtf8(rawPath), ec);
    if (!ec) {
        if (auto rel = underRoot(normalizeLexicalPath(pathToUtf8(abs)), g.rootAbs)) {
            if (int hit = g.findNode(*rel); hit >= 0)
                return hit;
        }
    }
    return std::unexpected(std::string(cmdName) + ": file not found in dependency graph: " + std::string(rawPath));
}

void bfsCollect(const DepGraph& g, const std::vector<int>& seeds, bool forward, std::optional<std::size_t> maxDepth,
                std::unordered_set<int>& visited)
{
    std::queue<std::pair<int, std::size_t>> q;
    std::unordered_map<int, std::size_t> dist;
    for (int s : seeds) {
        visited.insert(s);
        if (!dist.contains(s)) {
            dist[s] = 0;
            q.push({ s, 0 });
        }
    }
    while (!q.empty()) {
        auto [u, d] = q.front();
        q.pop();
        if (maxDepth && d >= *maxDepth)
            continue;
        const auto& nexts = forward ? g.nodes[static_cast<std::size_t>(u)].deps
                                    : g.nodes[static_cast<std::size_t>(u)].rdeps;
        for (int v : nexts) {
            visited.insert(v);
            if (!dist.contains(v)) {
                dist[v] = d + 1;
                q.push({ v, d + 1 });
            }
        }
    }
}

void renderDepsText(const DepGraph& g, const std::vector<int>& activeNodes, const std::unordered_set<int>& activeSet,
                    const std::vector<CycleInfo>& cycles, const std::vector<LockGroup>& lockGroups, Sink out)
{
    std::size_t edgeCount = 0;
    std::size_t unresolvedCount = 0;
    for (int u : activeNodes) {
        for (int v : g.nodes[static_cast<std::size_t>(u)].deps)
            if (activeSet.contains(v))
                ++edgeCount;
        unresolvedCount += g.nodes[static_cast<std::size_t>(u)].unresolved.size();
    }

    std::string buf;
    buf += "forge deps (" + g.rootAbs + ")\n";
    buf += "  nodes: " + std::to_string(activeNodes.size()) +
           "  edges: " + std::to_string(edgeCount) +
           "  cycles: " + std::to_string(cycles.size()) +
           "  unresolved: " + std::to_string(unresolvedCount) +
           "  lockGroups: " + std::to_string(lockGroups.size()) + "\n";

    if (!activeNodes.empty()) {
        buf += "\nFiles:\n";
        for (int u : activeNodes) {
            const FileNode& fn = g.nodes[static_cast<std::size_t>(u)];
            std::size_t dCount = 0, rCount = 0;
            for (int v : fn.deps)
                if (activeSet.contains(v))
                    ++dCount;
            for (int v : fn.rdeps)
                if (activeSet.contains(v))
                    ++rCount;
            buf += "  " + fn.file + " [" + std::string(langName(fn.lang)) + ", " + fn.role + "] deps=" +
                   std::to_string(dCount) + " rdeps=" + std::to_string(rCount) + "\n";
        }
    }
    if (!cycles.empty()) {
        buf += "\nCycles:\n";
        for (const CycleInfo& c : cycles) {
            buf += "  ";
            for (std::size_t i = 0; i < c.cycle.size(); ++i) {
                if (i > 0)
                    buf += " -> ";
                buf += g.nodes[static_cast<std::size_t>(c.cycle[i])].file;
            }
            buf += "\n";
        }
    }
    if (unresolvedCount > 0) {
        buf += "\nUnresolved:\n";
        for (int u : activeNodes) {
            const FileNode& fn = g.nodes[static_cast<std::size_t>(u)];
            for (const UnresolvedRef& ur : fn.unresolved)
                buf += "  " + fn.file + ":" + std::to_string(ur.line) + " -> " + ur.specifier + "\n";
        }
    }
    if (!lockGroups.empty()) {
        buf += "\nLock Groups:\n";
        for (const LockGroup& lg : lockGroups) {
            buf += "  " + lg.id + " (" + lg.reason + "): " + std::to_string(lg.files.size()) +
                   " file(s), shared with " + std::to_string(lg.sharedWith.size()) + "\n";
        }
    }
    say(out, buf);
}

void renderMermaid(const DepGraph& g, const std::vector<int>& activeNodes, const std::unordered_set<int>& activeSet,
                   const std::unordered_set<int>* changedSet, Sink out)
{
    std::string buf = "graph TD\n";
    for (int u : activeNodes) {
        const FileNode& fn = g.nodes[static_cast<std::size_t>(u)];
        buf += "  n" + std::to_string(u) + "[\"" + mermaidEscapeLabel(fn.file) + "\"]\n";
    }
    for (int u : activeNodes) {
        for (int v : g.nodes[static_cast<std::size_t>(u)].deps) {
            if (activeSet.contains(v))
                buf += "  n" + std::to_string(u) + " --> n" + std::to_string(v) + "\n";
        }
    }
    if (changedSet != nullptr && !changedSet->empty()) {
        buf += "  classDef changed fill:#ffdddd,stroke:#cc0000,stroke-width:2px\n";
        buf += "  classDef test fill:#ddf3ff,stroke:#0066aa\n";
        for (int u : activeNodes) {
            if (changedSet->contains(u))
                buf += "  class n" + std::to_string(u) + " changed\n";
            else if (g.nodes[static_cast<std::size_t>(u)].role == "test")
                buf += "  class n" + std::to_string(u) + " test\n";
        }
    }
    say(out, buf);
}

// --- forge impact command ---

constexpr std::string_view impactHelpText =
    "usage: forge impact [options] [changed-path...]\n"
    "\n"
    "Computes reverse-dependency blast radius, affected tests/targets, shortest\n"
    "dependency chains, lock groups, and an optional forge plan DAG from changed\n"
    "files.\n"
    "\n"
    "change sources (default when none given: --diff against git HEAD + untracked):\n"
    "  [changed-path...]           Explicit changed file paths\n"
    "  --diff                      Changed files from git status vs HEAD\n"
    "                              (+ untracked)\n"
    "  --base <rev>                Changed files from git diff --name-only <rev>\n"
    "  --stdin                     Read newline-separated changed file paths\n"
    "                              from stdin\n"
    "\n"
    "blast radius & filtering:\n"
    "  --root <dir>                Workspace root directory (default: .)\n"
    "  --depth <N>                 Max reverse-dependency hops (default: unlimited)\n"
    "  --top <N>                   Cap affected entries returned (0 = unlimited;\n"
    "                              summary stays exact)\n"
    "  --target-glob <glob>        Additional build/entry target glob pattern\n"
    "                              (repeatable)\n"
    "  --lang <cpp|js|ts|python>   Filter workspace scan to language(s) (repeatable)\n"
    "  --exclude <glob>            Exclude paths matching gitignore glob (repeatable)\n"
    "  --no-ignore                 Do not read .gitignore files\n"
    "                              (.git is always skipped)\n"
    "  --compile-commands <path>   Explicit compile_commands.json path\n"
    "  --no-compile-commands       Disable compile_commands.json auto-discovery\n"
    "  --tsconfig <path>           Explicit tsconfig.json / jsconfig.json path\n"
    "  -I <dir>                    Additional C/C++ include search directory\n"
    "                              (repeatable)\n"
    "  --python-path <dir>         Additional Python module search root (repeatable)\n"
    "  --test-glob <glob>          Additional test-file glob pattern (repeatable)\n"
    "  -j, --jobs <N>              Worker threads for parsing (1..64;\n"
    "                              deterministic output)\n"
    "\n"
    "output & plan interoperability:\n"
    "  (default)                   Compact JSON blast-radius report\n"
    "  --text                      Human-readable blast-radius summary\n"
    "  --mermaid                   Mermaid graph TD diagram of impacted subgraph\n"
    "  --emit-plan                 Emit a valid forge plan JSON DAG for impacted\n"
    "                              files\n"
    "  --direction <bottom-up|top-down>\n"
    "                              Edge direction for --emit-plan\n"
    "                              (default: bottom-up)\n"
    "  --group-by <file|dir>       Task granularity for --emit-plan (default: file)\n"
    "  --lock-shared               Also lock direct shared dependencies in\n"
    "                              --emit-plan\n"
    "  --strict-acyclic            Exit 1 in --emit-plan if cycles exist instead of\n"
    "                              collapsing SCCs\n"
    "  -h, --help                  Show this help text\n";

struct ImpactArgs {
    bool help = false;
    std::string root = ".";
    ScanConfig scan;
    std::vector<GrepIgnoreRule> targetGlobs;
    std::vector<std::string> positionalPaths;
    bool useDiff = false;
    std::string baseRev;
    bool useStdin = false;
    std::optional<std::size_t> depth;
    std::size_t limit = 0; // 0 = unlimited
    bool text = false;
    bool mermaid = false;
    bool emitPlan = false;
    EmitPlanOptions planOpts;
};

std::expected<ImpactArgs, std::string> parseImpactArgs(std::span<const std::string_view> args)
{
    ImpactArgs a;
    bool optionsDone = false;

    auto needVal = [&](std::size_t& i, std::string_view opt, std::string_view attached, bool hasAttached) -> std::expected<std::string_view, std::string> {
        if (hasAttached)
            return attached;
        if (i + 1 >= args.size())
            return std::unexpected("forge impact: " + std::string(opt) + " needs a value");
        return args[++i];
    };

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (!optionsDone && arg == "--") {
            optionsDone = true;
            continue;
        }
        if (!optionsDone && (arg == "-h" || arg == "--help")) {
            a.help = true;
            continue;
        }
        if (!optionsDone && arg.starts_with("-I")) {
            std::string_view val;
            if (arg.size() > 2) {
                val = arg.substr(2);
            } else {
                if (i + 1 >= args.size())
                    return std::unexpected("forge impact: -I needs a directory");
                val = args[++i];
            }
            a.scan.extraIncludeDirs.emplace_back(val);
            continue;
        }
        if (!optionsDone && arg.starts_with("-") && arg != "-") {
            std::string_view name = arg;
            std::string_view attached;
            bool hasAttached = false;
            if (arg.starts_with("--")) {
                if (std::size_t eq = arg.find('='); eq != std::string_view::npos) {
                    name = arg.substr(0, eq);
                    attached = arg.substr(eq + 1);
                    hasAttached = true;
                }
            }
            auto rejectAttached = [&]() -> std::optional<std::string> {
                if (hasAttached)
                    return "forge impact: " + std::string(name) + " takes no value";
                return std::nullopt;
            };

            if (name == "--root") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.root = std::string(*v);
            } else if (name == "--base") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (v->empty())
                    return std::unexpected("forge impact: --base revision cannot be empty");
                a.baseRev = std::string(*v);
            } else if (name == "--diff") {
                if (hasAttached) {
                    if (attached.empty())
                        return std::unexpected("forge impact: --diff= revision cannot be empty");
                    a.baseRev = std::string(attached);
                } else {
                    a.useDiff = true;
                }
            } else if (name == "--stdin") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.useStdin = true;
            } else if (name == "--depth") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                auto n = parseNonNegNumber("forge impact", name, *v);
                if (!n) return std::unexpected(n.error());
                a.depth = *n;
            } else if (name == "--top") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                auto n = parseNonNegNumber("forge impact", name, *v);
                if (!n) return std::unexpected(n.error());
                a.limit = *n;
            } else if (name == "--lang") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                auto lang = parseLangFilter(*v);
                if (!lang)
                    return std::unexpected("forge impact: unknown --lang '" + std::string(*v) + "' (expected cpp, js, ts, or python)");
                a.scan.langs.push_back(*lang);
            } else if (name == "--exclude") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (auto r = parseGrepIgnoreLine(*v))
                    a.scan.excludes.push_back(std::move(*r));
            } else if (name == "--test-glob") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (auto r = parseGrepIgnoreLine(*v))
                    a.scan.testGlobs.push_back(std::move(*r));
            } else if (name == "--target-glob") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (auto r = parseGrepIgnoreLine(*v))
                    a.targetGlobs.push_back(std::move(*r));
            } else if (name == "--compile-commands") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.scan.compileCommandsPath = std::string(*v);
            } else if (name == "--tsconfig") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.scan.tsconfigPath = std::string(*v);
            } else if (name == "--python-path") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                a.scan.extraPythonPaths.emplace_back(*v);
            } else if (name == "-j" || name == "--jobs") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                auto n = parseNonNegNumber("forge impact", name, *v);
                if (!n || *n == 0 || *n > 64)
                    return std::unexpected("forge impact: " + std::string(name) + " expects 1..64");
                a.scan.threads = static_cast<unsigned>(*n);
            } else if (name == "--direction") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (*v == "bottom-up")
                    a.planOpts.direction = PlanDirection::bottomUp;
                else if (*v == "top-down")
                    a.planOpts.direction = PlanDirection::topDown;
                else
                    return std::unexpected("forge impact: --direction expects bottom-up or top-down, got '" + std::string(*v) + "'");
            } else if (name == "--group-by") {
                auto v = needVal(i, name, attached, hasAttached);
                if (!v) return std::unexpected(v.error());
                if (*v == "file")
                    a.planOpts.groupBy = PlanGroupBy::file;
                else if (*v == "dir")
                    a.planOpts.groupBy = PlanGroupBy::dir;
                else
                    return std::unexpected("forge impact: --group-by expects file or dir, got '" + std::string(*v) + "'");
            } else if (name == "--no-ignore") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.scan.noIgnore = true;
            } else if (name == "--no-compile-commands") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.scan.noCompileCommands = true;
            } else if (name == "--text") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.text = true;
            } else if (name == "--mermaid") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.mermaid = true;
            } else if (name == "--emit-plan") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.emitPlan = true;
            } else if (name == "--lock-shared") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.planOpts.lockShared = true;
            } else if (name == "--strict-acyclic") {
                if (auto e = rejectAttached()) return std::unexpected(*e);
                a.planOpts.strictAcyclic = true;
            } else if (auto retired = retiredOption("impact", name)) {
                return std::unexpected("forge impact: " + *retired);
            } else {
                return std::unexpected("forge impact: unknown option '" + std::string(name) + "'");
            }
            continue;
        }

        if (arg == "-") {
            a.useStdin = true;
        } else {
            a.positionalPaths.emplace_back(arg);
        }
    }

    if (a.help)
        return a;

    int seedSources = static_cast<int>(!a.positionalPaths.empty()) + static_cast<int>(a.useDiff) +
                      static_cast<int>(!a.baseRev.empty()) + static_cast<int>(a.useStdin);
    if (seedSources > 1)
        return std::unexpected("forge impact: positional paths, --diff, --base, and --stdin cannot be combined");

    int modeCount = static_cast<int>(a.text) + static_cast<int>(a.mermaid) + static_cast<int>(a.emitPlan);
    if (modeCount > 1)
        return std::unexpected("forge impact: --text, --mermaid, and --emit-plan are mutually exclusive");

    return a;
}

std::expected<std::string, std::string> gitTopLevel(std::string_view rootAbs)
{
    std::vector<std::string> gitArgs = { "-C", std::string(rootAbs), "rev-parse", "--show-toplevel" };
    auto res = runProcess("git", gitArgs, "");
    if (!res)
        return std::unexpected("forge impact: failed to run git: " + res.error());
    if (res->exitCode != 0)
        return std::unexpected("forge impact: git rev-parse failed (not a git repository?): " + std::string(trim(res->err)));
    std::string rawTop = std::string(trim(res->out));
    std::error_code ec;
    std::filesystem::path canTop = std::filesystem::weakly_canonical(pathFromUtf8(rawTop), ec);
    std::string top = normalizeLexicalPath(ec ? rawTop : pathToUtf8(canTop));
    while (top.size() > 1 && top.back() == '/' && !(top.size() == 3 && top[1] == ':'))
        top.pop_back();
    return top;
}

std::expected<std::vector<std::string>, std::string> gitChangedFromStatus(std::string_view rootAbs)
{
    auto top = gitTopLevel(rootAbs);
    if (!top)
        return std::unexpected(top.error());

    std::vector<std::string> gitArgs = { "-C", std::string(rootAbs), "status", "--porcelain=v1", "-z", "-uall" };
    auto res = runProcess("git", gitArgs, "");
    if (!res)
        return std::unexpected("forge impact: failed to run git: " + res.error());
    if (res->exitCode != 0)
        return std::unexpected("forge impact: git status failed: " + std::string(trim(res->err)));

    std::vector<std::string> out;
    const std::string_view bytes = res->out;
    std::size_t pos = 0;
    while (pos < bytes.size()) {
        std::size_t nul = bytes.find('\0', pos);
        if (nul == std::string_view::npos)
            break;
        std::string_view entry = bytes.substr(pos, nul - pos);
        pos = nul + 1;
        if (entry.size() < 4)
            continue;
        char x = entry[0];
        char y = entry[1];
        std::string_view path = entry.substr(3);
        // For rename/copy records in porcelain -z, git writes a second NUL-terminated origPath.
        if (x == 'R' || x == 'C' || y == 'R' || y == 'C') {
            std::size_t nul2 = bytes.find('\0', pos);
            if (nul2 != std::string_view::npos)
                pos = nul2 + 1;
        }
        if (x == '!' && y == '!')
            continue;
        std::string absPath = normalizeLexicalPath(joinPath(*top, path));
        if (auto rel = underRoot(absPath, rootAbs))
            out.push_back(std::move(*rel));
    }
    return out;
}

std::expected<std::vector<std::string>, std::string> gitChangedFromBase(std::string_view rootAbs, std::string_view baseRev)
{
    if (baseRev.empty() || baseRev.starts_with('-'))
        return std::unexpected("forge impact: invalid --base revision '" + std::string(baseRev) + "'");
    auto top = gitTopLevel(rootAbs);
    if (!top)
        return std::unexpected(top.error());

    std::vector<std::string> gitArgs = { "-C", std::string(rootAbs), "diff", "--name-only", "-z", std::string(baseRev), "--" };
    auto res = runProcess("git", gitArgs, "");
    if (!res)
        return std::unexpected("forge impact: failed to run git: " + res.error());
    if (res->exitCode != 0)
        return std::unexpected("forge impact: git diff failed for base '" + std::string(baseRev) + "': " + std::string(trim(res->err)));

    std::vector<std::string> out;
    const std::string_view bytes = res->out;
    std::size_t pos = 0;
    while (pos < bytes.size()) {
        std::size_t nul = bytes.find('\0', pos);
        if (nul == std::string_view::npos)
            break;
        std::string_view path = bytes.substr(pos, nul - pos);
        pos = nul + 1;
        if (path.empty())
            continue;
        std::string absPath = normalizeLexicalPath(joinPath(*top, path));
        if (auto rel = underRoot(absPath, rootAbs))
            out.push_back(std::move(*rel));
    }
    return out;
}

struct AffectedEntry {
    int node = -1;
    int distance = 0;
    std::vector<int> via; // [changedSeed, ..., node]
};

void renderImpactText(const DepGraph& g, std::string_view sourceName,
                      const std::vector<int>& changedNodes, const std::vector<std::string>& outsideGraph,
                      const std::vector<AffectedEntry>& direct, const std::vector<AffectedEntry>& transitive,
                      const std::vector<int>& affectedTests, const std::vector<int>& affectedTargets,
                      const std::vector<LockGroup>& lockGroups, bool truncated, std::size_t totalAffected,
                      Sink out)
{
    std::size_t totalImpacted = changedNodes.size() + totalAffected;
    double ratio = g.nodes.empty() ? 0.0 : (static_cast<double>(totalImpacted) / static_cast<double>(g.nodes.size()));
    char ratioBuf[32];
    std::snprintf(ratioBuf, sizeof(ratioBuf), "%.1f%%", ratio * 100.0);

    std::string buf;
    buf += "forge impact (" + g.rootAbs + ", source=" + std::string(sourceName) + ")\n";
    buf += "  changed: " + std::to_string(changedNodes.size()) +
           " (outside graph: " + std::to_string(outsideGraph.size()) + ")" +
           "  direct: " + std::to_string(direct.size()) +
           "  transitive: " + std::to_string(transitive.size()) +
           "  impacted: " + std::to_string(totalImpacted) + "/" + std::to_string(g.nodes.size()) +
           " (" + std::string(ratioBuf) + ")\n";
    buf += "  affected tests: " + std::to_string(affectedTests.size()) +
           "  affected targets: " + std::to_string(affectedTargets.size()) + "\n";

    if (!changedNodes.empty()) {
        buf += "\nChanged:\n";
        for (int u : changedNodes)
            buf += "  " + g.nodes[static_cast<std::size_t>(u)].file + "\n";
    }
    if (!outsideGraph.empty()) {
        buf += "\nOutside Graph:\n";
        for (const std::string& p : outsideGraph)
            buf += "  " + p + "\n";
    }
    auto printVia = [&](const AffectedEntry& e) {
        buf += "  [d=" + std::to_string(e.distance) + "] " + g.nodes[static_cast<std::size_t>(e.node)].file + " (via: ";
        for (std::size_t i = 0; i < e.via.size(); ++i) {
            if (i > 0)
                buf += " -> ";
            buf += g.nodes[static_cast<std::size_t>(e.via[i])].file;
        }
        buf += ")\n";
    };
    if (!direct.empty()) {
        buf += "\nDirectly Affected:\n";
        for (const auto& e : direct)
            printVia(e);
    }
    if (!transitive.empty()) {
        buf += "\nTransitively Affected:\n";
        for (const auto& e : transitive)
            printVia(e);
    }
    if (truncated)
        buf += "  ... truncated (" + std::to_string(direct.size() + transitive.size()) + " of " +
               std::to_string(totalAffected) + " affected shown)\n";
    if (!affectedTests.empty()) {
        buf += "\nAffected Tests:\n";
        for (int u : affectedTests)
            buf += "  " + g.nodes[static_cast<std::size_t>(u)].file + "\n";
    }
    if (!affectedTargets.empty()) {
        buf += "\nAffected Targets:\n";
        for (int u : affectedTargets)
            buf += "  " + g.nodes[static_cast<std::size_t>(u)].file + "\n";
    }
    if (!lockGroups.empty()) {
        buf += "\nLock Groups:\n";
        for (const LockGroup& lg : lockGroups)
            buf += "  " + lg.id + " (" + lg.reason + ")\n";
    }
    say(out, buf);
}

// --- forge deps --dsm: units, JSON and SVG ---

// The matrix's units (files, or the directories holding them) and the dependencies between them.
struct DsmUnits {
    std::vector<std::string> labels;     // ascending
    std::vector<std::vector<int>> files; // per unit: its graph nodes, ascending
    std::vector<std::size_t> unitOf;     // per graph node: its unit; SIZE_MAX when not active
    std::vector<DsmArc> arcs;            // merged, self-loops included
};

// The units of the active nodes: each file, or with byDirectory each directory ("." for the root,
// as --emit-plan groups). activeNodes, activeSet: the nodes kept, ascending and as a set.
DsmUnits buildDsmUnits(const DepGraph& g, const std::vector<int>& activeNodes, const std::unordered_set<int>& activeSet, bool byDirectory)
{
    DsmUnits u;
    u.unitOf.assign(g.nodes.size(), std::numeric_limits<std::size_t>::max());
    std::map<std::string, std::vector<int>> byName;
    for (int f : activeNodes) {
        const std::string& file = g.nodes[static_cast<std::size_t>(f)].file;
        std::string name = byDirectory ? parentDirOf(file) : file;
        byName[name.empty() ? std::string(".") : name].push_back(f);
    }
    for (auto& [name, files] : byName) {
        for (int f : files)
            u.unitOf[static_cast<std::size_t>(f)] = u.labels.size();
        u.labels.push_back(name);
        u.files.push_back(std::move(files));
    }
    std::map<std::pair<std::size_t, std::size_t>, std::uint64_t> merged;
    for (int f : activeNodes)
        for (int d : g.nodes[static_cast<std::size_t>(f)].deps)
            if (activeSet.contains(d))
                ++merged[{ u.unitOf[static_cast<std::size_t>(f)], u.unitOf[static_cast<std::size_t>(d)] }];
    for (const auto& [pair, count] : merged)
        u.arcs.push_back({ pair.first, pair.second, count });
    return u;
}

// A block's name from its units' directories: when they share their first two levels, the longest
// directory they share; otherwise the most common two-level directory and its share of the units.
std::string dsmBlockLabel(const DsmUnits& u, const std::vector<std::size_t>& members, bool byDirectory)
{
    std::vector<std::vector<std::string_view>> dirs;
    for (std::size_t m : members) {
        std::string_view dir = u.labels[m];
        if (!byDirectory) {
            const std::size_t slash = dir.rfind('/');
            dir = slash == std::string_view::npos ? std::string_view(".") : dir.substr(0, slash);
        }
        std::vector<std::string_view> parts;
        for (std::size_t start = 0; start <= dir.size();) {
            const std::size_t slash = std::min(dir.find('/', start), dir.size());
            parts.push_back(dir.substr(start, slash - start));
            start = slash + 1;
        }
        dirs.push_back(std::move(parts));
    }
    auto join = [](const std::vector<std::string_view>& parts, std::size_t count) {
        std::string out;
        for (std::size_t i = 0; i < count && i < parts.size(); ++i)
            out.append(i > 0 ? "/" : "").append(parts[i]);
        return out;
    };
    std::map<std::string, std::size_t> tally; // two-level directory -> units
    for (const auto& parts : dirs)
        ++tally[join(parts, 2)];
    if (tally.size() == 1) {
        std::size_t common = dirs.front().size();
        for (const auto& parts : dirs) {
            std::size_t i = 0;
            while (i < common && i < parts.size() && parts[i] == dirs.front()[i])
                ++i;
            common = i;
        }
        return join(dirs.front(), common);
    }
    auto top = std::max_element(tally.begin(), tally.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    return top->first + " " + std::to_string(top->second * 100 / members.size()) + "%";
}

// The matrix as JSON: summary counts, the order, each component's spectrum, the blocks, the cycles
// with their upward dependencies (with the file pairs behind each when units are directories), and
// the isolated units. blockLabels: one per block.
void writeDsmJson(JsonWriter& w, const DepGraph& g, const DsmUnits& u, const DsmResult& r, const std::vector<std::string>& blockLabels,
                  bool byDirectory)
{
    std::uint64_t dependencies = 0, upward = 0;
    for (const DsmArc& a : u.arcs)
        dependencies += a.from != a.to ? a.count : 0;
    for (const DsmCycle& c : r.cycles)
        for (const DsmArc& a : c.upward)
            upward += a.count;
    w.beginObject();
    w.key("root").string(g.rootAbs);
    w.key("unit").string(byDirectory ? "dir" : "file");
    w.key("summary").beginObject();
    w.key("units").integer(u.labels.size());
    w.key("dependencies").integer(dependencies);
    w.key("components").integer(r.components.size());
    w.key("isolated").integer(r.isolated.size());
    w.key("blocks").integer(r.blocks.size());
    w.key("cycles").integer(r.cycles.size());
    w.key("upward").integer(upward);
    w.endObject();
    w.key("order").beginArray();
    for (std::size_t m : r.order)
        w.string(u.labels[m]);
    w.endArray();
    w.key("components").beginArray();
    for (std::size_t c = 0; c < r.components.size(); ++c) {
        const DsmComponent& comp = r.components[c];
        w.beginObject();
        w.key("units").integer(comp.units.size());
        w.key("k").integer(comp.k);
        w.key("kFrom").string(comp.eigengap ? "eigengap" : "--blocks");
        w.key("gap").number(comp.gap);
        w.key("fiedlerUnique").boolean(comp.fiedlerUnique);
        w.key("iterations").integer(comp.iterations);
        w.key("runs").integer(comp.runs);
        w.key("complete").boolean(comp.complete);
        w.key("eigenvalues").beginArray();
        for (std::size_t i = 0; i < comp.eigenvalues.size(); ++i)
            w.beginObject().key("value").number(comp.eigenvalues[i]).key("residual").number(comp.residuals[i]).endObject();
        w.endArray();
        w.key("blocks").beginArray();
        for (std::size_t b = 0; b < r.blocks.size(); ++b)
            if (r.blocks[b].component == c)
                w.integer(b);
        w.endArray();
        w.endObject();
    }
    w.endArray();
    w.key("blocks").beginArray();
    for (std::size_t b = 0; b < r.blocks.size(); ++b) {
        const DsmBlock& block = r.blocks[b];
        w.beginObject();
        w.key("label").string(blockLabels[b]);
        w.key("component").integer(block.component);
        w.key("internal").integer(block.internal);
        w.key("external").integer(block.external);
        w.key("members").beginArray();
        for (std::size_t m : block.members)
            w.string(u.labels[m]);
        w.endArray();
        w.endObject();
    }
    w.endArray();
    w.key("cycles").beginArray();
    for (const DsmCycle& c : r.cycles) {
        w.beginObject();
        w.key("between").string(c.ofBlocks ? "blocks" : "units");
        w.key("order").string(c.exact ? "exact" : "heuristic");
        w.key("members").beginArray();
        for (std::size_t m : c.members) {
            if (c.ofBlocks)
                w.integer(m);
            else
                w.string(u.labels[m]);
        }
        w.endArray();
        w.key("upward").beginArray();
        for (const DsmArc& a : c.upward) {
            w.beginObject();
            w.key("from").string(u.labels[a.from]);
            w.key("to").string(u.labels[a.to]);
            w.key("count").integer(a.count);
            if (byDirectory) {
                w.key("files").beginArray();
                for (int f : u.files[a.from])
                    for (int d : g.nodes[static_cast<std::size_t>(f)].deps)
                        if (u.unitOf[static_cast<std::size_t>(d)] == a.to)
                            w.beginArray().string(g.nodes[static_cast<std::size_t>(f)].file).string(g.nodes[static_cast<std::size_t>(d)].file).endArray();
                w.endArray();
            }
            w.endObject();
        }
        w.endArray();
        w.endObject();
    }
    w.endArray();
    w.key("isolated").beginArray();
    for (std::size_t m : r.isolated)
        w.string(u.labels[m]);
    w.endArray();
    w.endObject();
}

std::string xmlEscape(std::string_view s)
{
    std::string out;
    for (char c : s) {
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '"')
            out += "&quot;";
        else
            out += c;
    }
    return out;
}

// The matrix as SVG without script: the row depends on the column, the DSM order on both axes, so
// upward dependencies sit above the diagonal. Above dsmSvgMaxRows drawn units, runs of consecutive
// units of one block share a row and a column (a cell sums their dependencies; blocks never share
// one); isolated units are left out. blockLabels: one per block.
std::string renderDsmSvg(const DsmUnits& u, const DsmResult& r, const std::vector<std::string>& blockLabels, bool byDirectory)
{
    // 400 rows of at least 3 pixels fill a 1,400-pixel matrix (README: readable at 2,000 units).
    constexpr std::size_t dsmSvgMaxRows = 400;
    constexpr std::size_t matrixPixels = 1400;
    const std::string unit = byDirectory ? "directory" : "file";
    const std::string units = byDirectory ? "directories" : "files";
    const std::size_t drawn = r.order.size() - r.isolated.size();
    const std::size_t perBin = std::max<std::size_t>(1, (drawn + dsmSvgMaxRows - 1) / dsmSvgMaxRows);
    const std::size_t none = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> binOf(u.labels.size(), none), pos(u.labels.size(), none);
    std::vector<std::size_t> blockFirstBin, blockBins;
    std::size_t bins = 0;
    for (const DsmBlock& block : r.blocks) {
        blockFirstBin.push_back(bins);
        for (std::size_t i = 0; i < block.members.size(); ++i)
            binOf[block.members[i]] = bins + i / perBin;
        bins += (block.members.size() + perBin - 1) / perBin;
        blockBins.push_back(bins - blockFirstBin.back());
    }
    for (std::size_t i = 0; i < r.order.size(); ++i)
        pos[r.order[i]] = i;
    const std::size_t cell = std::clamp<std::size_t>(bins == 0 ? 20 : matrixPixels / bins, 2, 20);
    const bool perRow = perBin == 1 && cell >= 10; // a name on every row
    const std::size_t font = perRow ? std::min<std::size_t>(cell - 2, 12) : 11;
    auto textWidth = [](std::size_t chars, std::size_t size) { return chars * size * 6 / 10; }; // average glyph 0.6 em
    std::size_t longestUnit = 0, longestBlock = 0;
    for (std::size_t m : r.order)
        longestUnit = std::max(longestUnit, u.labels[m].size());
    for (std::size_t b = 0; b < r.blocks.size(); ++b)
        longestBlock = std::max(longestBlock, blockLabels[b].size() + 12); // with "B12 " and " (123)"
    const std::size_t leftWidth = std::min<std::size_t>(420, 16 + textWidth(perRow ? longestUnit : longestBlock, perRow ? font : 11));
    const std::size_t rightWidth = perRow ? std::min<std::size_t>(420, 16 + textWidth(longestBlock, 11)) : 0;
    const std::size_t top = 92, matrix = bins * cell;
    const std::size_t width = std::max<std::size_t>(leftWidth + matrix + rightWidth + 24, 900), height = top + matrix + 24;
    const std::size_t x0 = leftWidth, y0 = top;

    std::uint64_t upwardTotal = 0;
    for (const DsmCycle& c : r.cycles)
        for (const DsmArc& a : c.upward)
            upwardTotal += a.count;
    std::map<std::pair<std::size_t, std::size_t>, std::uint64_t> cells;
    std::set<std::pair<std::size_t, std::size_t>> upwardCells;
    std::uint64_t most = 1;
    for (const DsmArc& a : u.arcs) {
        if (binOf[a.from] == none || binOf[a.to] == none)
            continue;
        const auto key = std::pair(binOf[a.from], binOf[a.to]);
        most = std::max(most, cells[key] += a.count);
        if (pos[a.from] < pos[a.to])
            upwardCells.insert(key);
    }

    std::string s;
    auto px = [](std::size_t v) { return std::to_string(v); };
    auto counted = [](std::uint64_t n, const std::string& one, const std::string& many) { return std::to_string(n) + " " + (n == 1 ? one : many); };
    s += "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" + px(width) + "\" height=\"" + px(height) + "\" viewBox=\"0 0 " + px(width) + " " +
         px(height) + "\" font-family=\"Segoe UI, Helvetica, Arial, sans-serif\">\n";
    s += "<rect width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>\n";
    const std::string line1 = "forge deps --dsm: " + counted(drawn, unit, units) + " in " + counted(r.blocks.size(), "block", "blocks") + " of " +
                              counted(r.components.size(), "connected component", "connected components") + ", " +
                              counted(upwardTotal, "upward dependency", "upward dependencies");
    const std::string line2 = "Cell (row, column): the row depends on the column. Dependencies come first, so a dependency on a later " + unit +
                              " lies above the diagonal, in red.";
    std::string line3 = "Black boxes: blocks. Orange: cycles of " + units + " (shaded) and of blocks (dashed). Darker blue: more dependencies.";
    if (perBin > 1)
        line3 += " A cell sums up to " + std::to_string(perBin) + " x " + std::to_string(perBin) + " " + units + ".";
    if (!r.isolated.empty())
        line3 += " Not drawn: " + counted(r.isolated.size(), unit, units) + " with no dependency to or from another " + unit + ".";
    s += "<text x=\"12\" y=\"22\" font-size=\"15\" font-weight=\"bold\">" + xmlEscape(line1) + "</text>\n";
    s += "<text x=\"12\" y=\"42\" font-size=\"12\">" + xmlEscape(line2) + "</text>\n";
    s += "<text x=\"12\" y=\"58\" font-size=\"12\">" + xmlEscape(line3) + "</text>\n";
    s += "<rect x=\"" + px(x0) + "\" y=\"" + px(y0) + "\" width=\"" + px(matrix) + "\" height=\"" + px(matrix) + "\" fill=\"#fbfbfb\" stroke=\"#9a9a9a\"/>\n";

    // Cycles of units shaded behind the cells; cycles of blocks only outlined over them, since one
    // can span the whole matrix (seven forced blocks of nektar++ directories do) and a shade there
    // would hide the cycles of units.
    auto cycleBox = [&](const DsmCycle& c) {
        const std::size_t first = c.ofBlocks ? blockFirstBin[c.members.front()] : binOf[c.members.front()];
        const std::size_t last = c.ofBlocks ? blockFirstBin[c.members.back()] + blockBins[c.members.back()] - 1 : binOf[c.members.back()];
        const std::size_t lo = std::min(first, last), side = (std::max(first, last) - lo + 1) * cell;
        s += "<rect x=\"" + px(x0 + lo * cell) + "\" y=\"" + px(y0 + lo * cell) + "\" width=\"" + px(side) + "\" height=\"" + px(side) +
             (c.ofBlocks ? "\" fill=\"none\" stroke=\"#ff7f0e\" stroke-width=\"2\" stroke-dasharray=\"6 3\"/>\n"
                         : "\" fill=\"#ff7f0e\" fill-opacity=\"0.18\" stroke=\"#ff7f0e\"/>\n");
    };
    for (const DsmCycle& c : r.cycles)
        if (!c.ofBlocks)
            cycleBox(c);
    // Cells: red where a dependency points upward, else blue, or gray on the diagonal. The shade
    // grows with log(1 + count), so one heavy cell does not wash out the rest.
    for (const auto& [key, count] : cells) {
        const bool up = upwardCells.contains(key);
        const double shade = 0.3 + 0.7 * std::log1p(static_cast<double>(count)) / std::log1p(static_cast<double>(most));
        const std::string color = up ? "#d62728" : key.first == key.second ? "#6b6b6b"
                                                                           : "#1f4e79";
        char opacity[16];
        std::snprintf(opacity, sizeof opacity, "%.2f", up ? 1.0 : shade);
        s += "<rect x=\"" + px(x0 + key.second * cell) + "\" y=\"" + px(y0 + key.first * cell) + "\" width=\"" + px(cell) + "\" height=\"" + px(cell) +
             "\" fill=\"" + color + "\" fill-opacity=\"" + opacity + "\"/>\n";
    }
    for (const DsmCycle& c : r.cycles)
        if (c.ofBlocks)
            cycleBox(c);
    // Blocks: outlines with their counts as a tooltip, a number above, the name beside.
    for (std::size_t b = 0; b < r.blocks.size(); ++b) {
        const std::size_t start = blockFirstBin[b] * cell, side = blockBins[b] * cell;
        const DsmBlock& block = r.blocks[b];
        const std::string name = "B" + std::to_string(b + 1) + " " + blockLabels[b] + " (" + std::to_string(block.members.size()) + ")";
        s += "<rect x=\"" + px(x0 + start) + "\" y=\"" + px(y0 + start) + "\" width=\"" + px(side) + "\" height=\"" + px(side) +
             "\" fill=\"none\" stroke=\"#222222\" stroke-width=\"1.2\"><title>" +
             xmlEscape(name + ": " + std::to_string(block.internal) + " internal, " + std::to_string(block.external) + " external dependencies") +
             "</title></rect>\n";
        if (side >= 16)
            s += "<text x=\"" + px(x0 + start + side / 2) + "\" y=\"" + px(y0 - 6) + "\" font-size=\"10\" text-anchor=\"middle\">B" + std::to_string(b + 1) +
                 "</text>\n";
        if (side >= 11) {
            const std::size_t x = perRow ? x0 + matrix + 8 : x0 - 6;
            s += "<text x=\"" + px(x) + "\" y=\"" + px(y0 + start + side / 2 + 4) + "\" font-size=\"11\" text-anchor=\"" + (perRow ? "start" : "end") + "\">" +
                 xmlEscape(name) + "</text>\n";
        }
    }
    if (perRow) {
        const std::size_t fit = std::max<std::size_t>(8, (leftWidth - 16) * 10 / (font * 6));
        for (std::size_t m : r.order) {
            if (binOf[m] == none)
                continue;
            const std::string& label = u.labels[m];
            const std::string shown = label.size() <= fit ? label : "..." + label.substr(label.size() - (fit - 3));
            s += "<text x=\"" + px(x0 - 6) + "\" y=\"" + px(y0 + binOf[m] * cell + cell - 2) + "\" font-size=\"" + px(font) + "\" text-anchor=\"end\"><title>" +
                 xmlEscape(label) + "</title>" + xmlEscape(shown) + "</text>\n";
        }
    }
    s += "</svg>\n";
    return s;
}

} // namespace

// --- Exported command entry points ---

int runDepsWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    (void)io;
    auto parsedArgs = parseDepsArgs(args);
    if (!parsedArgs) {
        say(err, parsedArgs.error() + "\n");
        return 2;
    }
    DepsArgs& opt = *parsedArgs;
    if (opt.help) {
        sayHelp(out, depsHelpText);
        return 0;
    }

    auto rootAbs = resolveWorkspaceRoot(opt.root, "forge deps");
    if (!rootAbs) {
        say(err, rootAbs.error() + "\n");
        return 1;
    }
    opt.scan.rootAbs = *rootAbs;

    auto graph = buildDependencyGraph(opt.scan);
    if (!graph) {
        say(err, "forge deps: " + graph.error() + "\n");
        return 1;
    }
    const DepGraph& g = *graph;

    // Determine active node set (full graph or focused subgraph via --of / --rdeps-of).
    std::vector<int> activeNodes;
    std::unordered_set<int> activeSet;
    std::vector<int> ofSeeds;
    std::vector<int> rdepsSeeds;
    const bool hasFocus = !opt.ofPaths.empty() || !opt.rdepsOfPaths.empty();

    if (hasFocus) {
        for (const std::string& p : opt.ofPaths) {
            auto idx = resolveSeedNodeInGraph(g, p, "forge deps");
            if (!idx) {
                say(err, idx.error() + "\n");
                return 1;
            }
            ofSeeds.push_back(*idx);
        }
        for (const std::string& p : opt.rdepsOfPaths) {
            auto idx = resolveSeedNodeInGraph(g, p, "forge deps");
            if (!idx) {
                say(err, idx.error() + "\n");
                return 1;
            }
            rdepsSeeds.push_back(*idx);
        }
        if (!ofSeeds.empty())
            bfsCollect(g, ofSeeds, true, opt.depth, activeSet);
        if (!rdepsSeeds.empty())
            bfsCollect(g, rdepsSeeds, false, opt.depth, activeSet);
        activeNodes.assign(activeSet.begin(), activeSet.end());
        std::sort(activeNodes.begin(), activeNodes.end());
    } else {
        activeNodes.reserve(g.nodes.size());
        for (std::size_t i = 0; i < g.nodes.size(); ++i) {
            activeNodes.push_back(static_cast<int>(i));
            activeSet.insert(static_cast<int>(i));
        }
    }

    // Filter cycles and lock groups to the active subgraph.
    std::vector<CycleInfo> activeCycles;
    for (const CycleInfo& cyc : g.cycles) {
        bool allIn = true;
        for (int u : cyc.nodes) {
            if (!activeSet.contains(u)) {
                allIn = false;
                break;
            }
        }
        if (allIn)
            activeCycles.push_back(cyc);
    }

    std::vector<LockGroup> activeLockGroups;
    for (const LockGroup& lg : g.lockGroups) {
        bool anyIn = false;
        for (int u : lg.files) {
            if (activeSet.contains(u)) {
                anyIn = true;
                break;
            }
        }
        if (anyIn)
            activeLockGroups.push_back(lg);
    }

    if (opt.dsm) {
        const bool byDirectory = opt.planOpts.groupBy == PlanGroupBy::dir;
        const DsmUnits units = buildDsmUnits(g, activeNodes, activeSet, byDirectory);
        auto dsm = analyzeDsm(units.labels, units.arcs, opt.dsmBlocks);
        if (!dsm) {
            say(err, "forge deps: " + dsm.error() + "\n");
            return 1;
        }
        std::vector<std::string> blockLabels;
        for (const DsmBlock& block : dsm->blocks)
            blockLabels.push_back(dsmBlockLabel(units, block.members, byDirectory));
        if (!opt.svgPath.empty()) {
            if (auto written = writeFileAtomically(opt.svgPath, renderDsmSvg(units, *dsm, blockLabels, byDirectory)); !written) {
                say(err, "forge deps: --svg: " + written.error() + "\n");
                return 1;
            }
        }
        JsonWriter w;
        writeDsmJson(w, g, units, *dsm, blockLabels, byDirectory);
        say(out, w.text() + "\n");
        return (opt.failOnCycle && !activeCycles.empty()) ? 1 : 0;
    }

    if (opt.emitPlan) {
        ImpactMetaForPlan none;
        auto planJson = emitForgePlanJson(g, activeNodes, opt.planOpts, none, "forge deps");
        if (!planJson) {
            say(err, "forge deps: " + planJson.error() + "\n");
            return 1;
        }
        say(out, *planJson);
        return (opt.failOnCycle && !activeCycles.empty()) ? 1 : 0;
    }

    if (opt.mermaid) {
        renderMermaid(g, activeNodes, activeSet, nullptr, out);
        return (opt.failOnCycle && !activeCycles.empty()) ? 1 : 0;
    }

    if (opt.text) {
        renderDepsText(g, activeNodes, activeSet, activeCycles, activeLockGroups, out);
        return (opt.failOnCycle && !activeCycles.empty()) ? 1 : 0;
    }

    // Compact JSON output
    std::size_t edgeCount = 0;
    std::size_t unresolvedCount = 0;
    std::size_t testCount = 0;
    std::size_t headerCount = 0;
    std::size_t entryCount = 0;
    std::set<std::string> allExternals;

    struct SharedInfo {
        int node;
        std::vector<int> dependents;
    };
    std::vector<SharedInfo> sharedFiles;

    for (int u : activeNodes) {
        const FileNode& fn = g.nodes[static_cast<std::size_t>(u)];
        for (int v : fn.deps)
            if (activeSet.contains(v))
                ++edgeCount;
        unresolvedCount += fn.unresolved.size();
        for (const std::string& e : fn.external)
            allExternals.insert(e);
        if (fn.role == "test")
            ++testCount;
        else if (fn.role == "header")
            ++headerCount;
        else if (fn.role == "entry")
            ++entryCount;

        std::vector<int> actRdeps;
        for (int r : fn.rdeps)
            if (activeSet.contains(r))
                actRdeps.push_back(r);
        if (actRdeps.size() >= 2)
            sharedFiles.push_back({ u, std::move(actRdeps) });
    }
    std::sort(sharedFiles.begin(), sharedFiles.end(), [&](const SharedInfo& a, const SharedInfo& b) {
        if (a.dependents.size() != b.dependents.size())
            return a.dependents.size() > b.dependents.size();
        return g.nodes[static_cast<std::size_t>(a.node)].file < g.nodes[static_cast<std::size_t>(b.node)].file;
    });

    JsonWriter w;
    w.beginObject();
    w.key("root").string(g.rootAbs);
    if (hasFocus) {
        w.key("focus").beginObject();
        w.key("of").beginArray();
        for (int s : ofSeeds)
            w.string(g.nodes[static_cast<std::size_t>(s)].file);
        w.endArray();
        w.key("rdepsOf").beginArray();
        for (int s : rdepsSeeds)
            w.string(g.nodes[static_cast<std::size_t>(s)].file);
        w.endArray();
        w.key("depth");
        if (opt.depth)
            w.integer(*opt.depth);
        else
            w.null();
        w.endObject();
    }
    w.key("stats");
    writeStatsJson(w, g.stats);
    w.key("summary").beginObject()
        .key("nodes").integer(activeNodes.size())
        .key("edges").integer(edgeCount)
        .key("cycles").integer(activeCycles.size())
        .key("unresolved").integer(unresolvedCount)
        .key("external").integer(allExternals.size())
        .key("tests").integer(testCount)
        .key("headers").integer(headerCount)
        .key("entries").integer(entryCount)
        .endObject();

    w.key("nodes").beginArray();
    for (int u : activeNodes) {
        const FileNode& fn = g.nodes[static_cast<std::size_t>(u)];
        w.beginObject()
            .key("file").string(fn.file)
            .key("language").string(langName(fn.lang))
            .key("role").string(fn.role)
            .key("compileUnit").boolean(fn.compileUnit)
            .key("deps").beginArray();
        for (int v : fn.deps)
            if (activeSet.contains(v))
                w.string(g.nodes[static_cast<std::size_t>(v)].file);
        w.endArray()
            .key("rdeps").beginArray();
        for (int r : fn.rdeps)
            if (activeSet.contains(r))
                w.string(g.nodes[static_cast<std::size_t>(r)].file);
        w.endArray()
            .key("external").beginArray();
        for (const std::string& e : fn.external)
            w.string(e);
        w.endArray()
            .key("unresolved").beginArray();
        for (const UnresolvedRef& ur : fn.unresolved) {
            w.beginObject()
                .key("specifier").string(ur.specifier)
                .key("line").integer(ur.line)
                .endObject();
        }
        w.endArray()
            .key("dynamicImports").integer(fn.dynamicImports)
            .endObject();
    }
    w.endArray();

    w.key("edges").beginArray();
    for (int u : activeNodes) {
        const FileNode& fn = g.nodes[static_cast<std::size_t>(u)];
        for (int v : fn.deps) {
            if (!activeSet.contains(v))
                continue;
            w.beginObject()
                .key("from").string(fn.file)
                .key("to").string(g.nodes[static_cast<std::size_t>(v)].file)
                .endObject();
        }
    }
    w.endArray();

    w.key("cycles").beginArray();
    for (const CycleInfo& cyc : activeCycles) {
        w.beginObject()
            .key("nodes").beginArray();
        for (int u : cyc.nodes)
            w.string(g.nodes[static_cast<std::size_t>(u)].file);
        w.endArray()
            .key("cycle").beginArray();
        for (int u : cyc.cycle)
            w.string(g.nodes[static_cast<std::size_t>(u)].file);
        w.endArray()
            .key("shortestInScc").boolean(cyc.shortestInScc)
            .endObject();
    }
    w.endArray();

    w.key("unresolved").beginArray();
    for (int u : activeNodes) {
        const FileNode& fn = g.nodes[static_cast<std::size_t>(u)];
        for (const UnresolvedRef& ur : fn.unresolved) {
            w.beginObject()
                .key("file").string(fn.file)
                .key("specifier").string(ur.specifier)
                .key("line").integer(ur.line)
                .endObject();
        }
    }
    w.endArray();

    w.key("sharedFiles").beginArray();
    for (const SharedInfo& sh : sharedFiles) {
        const FileNode& fn = g.nodes[static_cast<std::size_t>(sh.node)];
        w.beginObject()
            .key("file").string(fn.file)
            .key("language").string(langName(fn.lang))
            .key("role").string(fn.role)
            .key("fanIn").integer(sh.dependents.size())
            .key("dependents").beginArray();
        for (int d : sh.dependents)
            w.string(g.nodes[static_cast<std::size_t>(d)].file);
        w.endArray()
            .endObject();
    }
    w.endArray();

    w.key("lockGroups");
    writeLockGroupsJson(w, g, activeLockGroups);
    w.endObject();

    say(out, w.text() + "\n");
    return (opt.failOnCycle && !activeCycles.empty()) ? 1 : 0;
}

int depsCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    return runDepsWithIo(args, out, err, JsonIo{ readRealStdin, realStdinIsTty });
}

int runImpactWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    auto parsedArgs = parseImpactArgs(args);
    if (!parsedArgs) {
        say(err, parsedArgs.error() + "\n");
        return 2;
    }
    ImpactArgs& opt = *parsedArgs;
    if (opt.help) {
        sayHelp(out, impactHelpText);
        return 0;
    }

    auto rootAbs = resolveWorkspaceRoot(opt.root, "forge impact");
    if (!rootAbs) {
        say(err, rootAbs.error() + "\n");
        return 1;
    }
    opt.scan.rootAbs = *rootAbs;

    // Collect changed file paths from selected source.
    std::string_view sourceName = "diff";
    std::vector<std::string> rawChanged;

    if (opt.useStdin) {
        sourceName = "stdin";
        if (io.stdinIsTty && io.stdinIsTty()) {
            say(err, "forge impact: --stdin cannot read from an interactive terminal\n");
            return 2;
        }
        auto stdinData = io.readStdin ? io.readStdin() : std::unexpected(std::string("stdin reader unavailable"));
        if (!stdinData) {
            say(err, "forge impact: failed reading stdin: " + stdinData.error() + "\n");
            return 1;
        }
        for (std::string_view rawLine : splitLines(*stdinData)) {
            std::string_view trimmed = trim(rawLine);
            if (!trimmed.empty())
                rawChanged.emplace_back(trimmed);
        }
    } else if (!opt.positionalPaths.empty()) {
        sourceName = "paths";
        rawChanged = opt.positionalPaths;
    } else if (!opt.baseRev.empty()) {
        sourceName = "base";
        auto changed = gitChangedFromBase(*rootAbs, opt.baseRev);
        if (!changed) {
            say(err, changed.error() + "\n");
            return 1;
        }
        rawChanged = std::move(*changed);
    } else {
        sourceName = "diff";
        auto changed = gitChangedFromStatus(*rootAbs);
        if (!changed) {
            say(err, changed.error() + "\n");
            return 1;
        }
        rawChanged = std::move(*changed);
    }

    auto graph = buildDependencyGraph(opt.scan);
    if (!graph) {
        say(err, "forge impact: " + graph.error() + "\n");
        return 1;
    }
    const DepGraph& g = *graph;

    // Classify changed paths into graph nodes vs outsideGraph (never silently dropped).
    std::set<int> changedNodeSet;
    std::set<std::string> outsideGraphSet;

    for (const std::string& p : rawChanged) {
        std::string norm = normalizeLexicalPath(p);
        int hit = g.findNode(norm);
        if (hit < 0) {
            if (auto rel = relativizeUnderRoot(p, g.rootAbs, g.rootAbs)) {
                hit = g.findNode(*rel);
                if (hit < 0)
                    norm = *rel;
            }
        }
        if (hit < 0) {
            std::error_code ec;
            std::filesystem::path abs = std::filesystem::weakly_canonical(pathFromUtf8(p), ec);
            if (!ec) {
                if (auto rel = underRoot(normalizeLexicalPath(pathToUtf8(abs)), g.rootAbs)) {
                    hit = g.findNode(*rel);
                    if (hit < 0)
                        norm = *rel;
                }
            }
        }
        if (hit >= 0)
            changedNodeSet.insert(hit);
        else
            outsideGraphSet.insert(norm);
    }

    std::vector<int> changedNodes(changedNodeSet.begin(), changedNodeSet.end());
    std::vector<std::string> outsideGraph(outsideGraphSet.begin(), outsideGraphSet.end());

    // BFS along reverse edges (rdeps) with exact shortest dependency witness `via`.
    const std::size_t n = g.nodes.size();
    std::vector<int> dist(n, -1);
    std::vector<int> parent(n, -1);
    std::queue<int> q;
    for (int seed : changedNodes) {
        dist[static_cast<std::size_t>(seed)] = 0;
        q.push(seed);
    }
    while (!q.empty()) {
        int u = q.front();
        q.pop();
        int du = dist[static_cast<std::size_t>(u)];
        if (opt.depth && static_cast<std::size_t>(du) >= *opt.depth)
            continue;
        // rdeps are already sorted lexicographically by file path, so BFS visits in deterministic order.
        for (int v : g.nodes[static_cast<std::size_t>(u)].rdeps) {
            std::size_t vu = static_cast<std::size_t>(v);
            if (dist[vu] == -1) {
                dist[vu] = du + 1;
                parent[vu] = u;
                q.push(v);
            }
        }
    }

    std::vector<AffectedEntry> directAll;
    std::vector<AffectedEntry> transitiveAll;
    std::vector<int> impactedNodes;
    std::unordered_set<int> impactedSet;
    ImpactMetaForPlan impMeta;
    impMeta.isImpact = true;

    for (std::size_t u = 0; u < n; ++u) {
        if (dist[u] < 0)
            continue;
        int ui = static_cast<int>(u);
        impactedNodes.push_back(ui);
        impactedSet.insert(ui);
        impMeta.nodeDistance[ui] = dist[u];
        if (dist[u] == 0)
            continue;
        AffectedEntry e;
        e.node = ui;
        e.distance = dist[u];
        int cur = ui;
        while (cur != -1) {
            e.via.push_back(cur);
            cur = parent[static_cast<std::size_t>(cur)];
        }
        std::reverse(e.via.begin(), e.via.end());
        if (dist[u] == 1)
            directAll.push_back(std::move(e));
        else
            transitiveAll.push_back(std::move(e));
    }

    std::sort(directAll.begin(), directAll.end(), [&](const AffectedEntry& a, const AffectedEntry& b) {
        return g.nodes[static_cast<std::size_t>(a.node)].file < g.nodes[static_cast<std::size_t>(b.node)].file;
    });
    std::sort(transitiveAll.begin(), transitiveAll.end(), [&](const AffectedEntry& a, const AffectedEntry& b) {
        if (a.distance != b.distance)
            return a.distance < b.distance;
        return g.nodes[static_cast<std::size_t>(a.node)].file < g.nodes[static_cast<std::size_t>(b.node)].file;
    });

    // Affected tests & build/entry targets (computed over full exact impacted set before --top).
    std::vector<int> affectedTests;
    std::vector<int> affectedTargets;
    for (int u : impactedNodes) {
        const FileNode& fn = g.nodes[static_cast<std::size_t>(u)];
        if (fn.role == "test")
            affectedTests.push_back(u);
        bool explicitTarget = matchesAnyGlob(opt.targetGlobs, fn.file, false);
        if (explicitTarget || (fn.role != "test" && (fn.compileUnit || fn.role == "entry")))
            affectedTargets.push_back(u);
    }

    // Lock groups intersecting impacted set.
    std::vector<LockGroup> impactedLocks;
    for (const LockGroup& lg : g.lockGroups) {
        bool touches = false;
        for (int f : lg.files) {
            if (impactedSet.contains(f)) {
                touches = true;
                break;
            }
        }
        if (touches)
            impactedLocks.push_back(lg);
    }

    if (opt.emitPlan) {
        auto planJson = emitForgePlanJson(g, impactedNodes, opt.planOpts, impMeta, "forge impact");
        if (!planJson) {
            say(err, "forge impact: " + planJson.error() + "\n");
            return 1;
        }
        say(out, *planJson);
        return 0;
    }

    if (opt.mermaid) {
        std::unordered_set<int> chSet(changedNodes.begin(), changedNodes.end());
        renderMermaid(g, impactedNodes, impactedSet, &chSet, out);
        return 0;
    }

    // Apply --top to displayed affected lists while preserving exact summary counts.
    const std::size_t totalDirect = directAll.size();
    const std::size_t totalTransitive = transitiveAll.size();
    const std::size_t totalAffected = totalDirect + totalTransitive;
    bool truncated = false;
    std::vector<AffectedEntry> directOut = directAll;
    std::vector<AffectedEntry> transitiveOut = transitiveAll;
    if (opt.limit > 0 && totalAffected > opt.limit) {
        truncated = true;
        if (directOut.size() >= opt.limit) {
            directOut.resize(opt.limit);
            transitiveOut.clear();
        } else {
            transitiveOut.resize(opt.limit - directOut.size());
        }
    }

    if (opt.text) {
        renderImpactText(g, sourceName, changedNodes, outsideGraph, directOut, transitiveOut,
                         affectedTests, affectedTargets, impactedLocks, truncated, totalAffected, out);
        return 0;
    }

    // Compact JSON output
    const std::size_t totalImpacted = changedNodes.size() + totalAffected;
    double impactRatio = g.nodes.empty() ? 0.0 : (static_cast<double>(totalImpacted) / static_cast<double>(g.nodes.size()));

    JsonWriter w;
    w.beginObject();
    w.key("root").string(g.rootAbs);
    w.key("source").string(sourceName);
    w.key("depth");
    if (opt.depth)
        w.integer(*opt.depth);
    else
        w.null();
    w.key("stats");
    writeStatsJson(w, g.stats);
    w.key("summary").beginObject()
        .key("changedCount").integer(changedNodes.size())
        .key("outsideGraphCount").integer(outsideGraph.size())
        .key("directCount").integer(totalDirect)
        .key("transitiveCount").integer(totalTransitive)
        .key("totalAffected").integer(totalAffected)
        .key("totalImpacted").integer(totalImpacted)
        .key("totalNodes").integer(g.nodes.size())
        .key("impactRatio").number(impactRatio, 4)
        .key("affectedTestCount").integer(affectedTests.size())
        .key("affectedTargetCount").integer(affectedTargets.size())
        .endObject();

    w.key("changed").beginArray();
    for (int u : changedNodes)
        w.string(g.nodes[static_cast<std::size_t>(u)].file);
    w.endArray();

    w.key("outsideGraph").beginArray();
    for (const std::string& p : outsideGraph)
        w.string(p);
    w.endArray();

    auto writeAffectedList = [&](const std::vector<AffectedEntry>& list) {
        w.beginArray();
        for (const AffectedEntry& e : list) {
            const FileNode& fn = g.nodes[static_cast<std::size_t>(e.node)];
            w.beginObject()
                .key("file").string(fn.file)
                .key("language").string(langName(fn.lang))
                .key("role").string(fn.role)
                .key("distance").integer(e.distance)
                .key("via").beginArray();
            for (int v : e.via)
                w.string(g.nodes[static_cast<std::size_t>(v)].file);
            w.endArray()
                .endObject();
        }
        w.endArray();
    };

    w.key("directlyAffected");
    writeAffectedList(directOut);
    w.key("transitivelyAffected");
    writeAffectedList(transitiveOut);
    w.key("truncated").boolean(truncated);

    w.key("affectedTests").beginArray();
    for (int u : affectedTests)
        w.string(g.nodes[static_cast<std::size_t>(u)].file);
    w.endArray();

    w.key("affectedTargets").beginArray();
    for (int u : affectedTargets)
        w.string(g.nodes[static_cast<std::size_t>(u)].file);
    w.endArray();

    w.key("lockGroups");
    writeLockGroupsJson(w, g, impactedLocks);
    w.endObject();

    say(out, w.text() + "\n");
    return 0;
}

int impactCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    return runImpactWithIo(args, out, err, JsonIo{ readRealStdin, realStdinIsTty });
}

// --- forge deps --dsm: the normalized Laplacian's smallest eigenpairs ---

namespace {

// The normalized Laplacian L = I - S of one connected graph, S = D^-1/2 A D^-1/2 in compressed
// rows.
struct NormalizedLaplacian {
    std::size_t n = 0;
    std::vector<std::size_t> rowStart; // n + 1 entries
    std::vector<std::size_t> column;
    std::vector<double> scaled; // w_ij / sqrt(d_i d_j)
    std::vector<double> sqrtDegree;

    // y = L x. x, y: n entries each, distinct.
    void apply(std::span<const double> x, std::span<double> y) const
    {
        for (std::size_t i = 0; i < n; ++i) {
            double s = 0;
            for (std::size_t k = rowStart[i]; k < rowStart[i + 1]; ++k)
                s += scaled[k] * x[column[k]];
            y[i] = x[i] - s;
        }
    }
};

double dotProduct(std::span<const double> a, std::span<const double> b)
{
    double s = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        s += a[i] * b[i];
    return s;
}

// Removes from w its components along the orthonormal vectors `basis`, by modified Gram-Schmidt run
// twice: one pass leaves a component of order epsilon times ||w|| / ||projected w|| along the basis,
// and the second pass removes that ("twice is enough", Parlett, "The Symmetric Eigenvalue Problem",
// section 6.9).
void orthogonalize(std::vector<double>& w, std::span<const std::vector<double>* const> basis)
{
    for (int pass = 0; pass < 2; ++pass) {
        for (const std::vector<double>* b : basis) {
            const double c = dotProduct(*b, w);
            for (std::size_t i = 0; i < w.size(); ++i)
                w[i] -= c * (*b)[i];
        }
    }
}

// sqrt(a^2 + b^2) by the correctly rounded square root, so every platform gets the same bits (C
// libraries' `hypot` may differ in the last one). No overflow: QL's entries stay near ||T|| <= 2, all
// but the shift ratio, which is below 1 / epsilon wherever QL has not deflated.
double planeNorm(double a, double b)
{
    return std::sqrt(a * a + b * b);
}

// Eigenvalues of the symmetric tridiagonal matrix with diagonal d and off-diagonal e (e[i] couples i
// and i + 1; e has d's size, its last entry unused) by the implicit QL method with Wilkinson's shift
// (EISPACK tql2 as in Numerical Recipes' `tqli`). Each plane rotation is applied to the columns of z,
// `rows` rows of d.size() entries, row-major: rows of the identity in give the same rows of the
// eigenvector matrix out (the last row alone: each eigenvector's last component, for Lanczos'
// residual estimates; every row: the eigenvectors as columns). An off-diagonal entry at most epsilon
// times the matrix's largest |d_i| + |e_i| is taken as zero, so each eigenvalue is exact to rounding
// of that norm. False when an eigenvalue takes more than 30 iterations (EISPACK's limit; typically 1
// or 2). On return d holds the eigenvalues, unsorted.
bool tridiagonalQl(std::vector<double>& d, std::vector<double>& e, std::vector<double>& z, std::size_t rows)
{
    const std::size_t n = d.size();
    if (n == 0)
        return true;
    e[n - 1] = 0;
    double norm = 0;
    for (std::size_t i = 0; i < n; ++i)
        norm = std::max(norm, std::fabs(d[i]) + std::fabs(e[i]));
    const double negligible = std::numeric_limits<double>::epsilon() * norm;
    for (std::size_t l = 0; l < n; ++l) {
        int iterations = 0;
        std::size_t m = l;
        do {
            for (m = l; m + 1 < n; ++m)
                if (std::fabs(e[m]) <= negligible)
                    break;
            if (m == l)
                break;
            if (iterations++ == 30)
                return false;
            double g = (d[l + 1] - d[l]) / (2.0 * e[l]);
            double r = planeNorm(g, 1.0);
            g = d[m] - d[l] + e[l] / (g + (g >= 0 ? r : -r));
            double s = 1, c = 1, p = 0;
            bool underflow = false;
            for (std::size_t i = m; i-- > l;) {
                double f = s * e[i];
                const double b = c * e[i];
                r = planeNorm(f, g);
                e[i + 1] = r;
                if (r == 0) { // recover from underflow: deflate here and restart this eigenvalue
                    d[i + 1] -= p;
                    e[m] = 0;
                    underflow = true;
                    break;
                }
                s = f / r;
                c = g / r;
                g = d[i + 1] - p;
                r = (d[i] - g) * s + 2.0 * c * b;
                p = s * r;
                d[i + 1] = g + p;
                g = c * r - b;
                for (std::size_t k = 0; k < rows; ++k) {
                    double* zk = &z[k * n];
                    f = zk[i + 1];
                    zk[i + 1] = s * zk[i] + c * f;
                    zk[i] = c * zk[i] - s * f;
                }
            }
            if (underflow)
                continue;
            d[l] -= p;
            e[l] = g;
            e[m] = 0;
        } while (m != l);
    }
    return true;
}

// Entry of the start vector of Lanczos run `run` for the node with `seed`: uniform in [-1, 1) from
// SplitMix64, so the start depends only on node names and the run, never on the platform.
double startEntry(std::uint64_t seed, std::uint64_t run)
{
    const std::uint64_t x = splitmix64(seed ^ splitmix64(run + 0x5eedULL));
    return static_cast<double>(x >> 11) * 0x1.0p-52 - 1.0;
}

// The Ritz values of Lanczos' tridiagonal matrix (alpha diagonal, beta off-diagonal), ascending,
// each with the last component of its eigenvector (one row) or the whole eigenvector (every row).
struct RitzSystem {
    std::vector<double> values;
    std::vector<std::vector<double>> vectors; // vectors[i]: rows entries (the last component when rows == 1)
};

std::optional<RitzSystem> ritzSystem(const std::vector<double>& alpha, const std::vector<double>& beta, bool wholeVectors)
{
    const std::size_t j = alpha.size();
    const std::size_t rows = wholeVectors ? j : 1;
    std::vector<double> d = alpha, e(j, 0.0), z(rows * j, 0.0);
    for (std::size_t i = 0; i + 1 < j; ++i)
        e[i] = beta[i];
    for (std::size_t r = 0; r < rows; ++r)
        z[r * j + (wholeVectors ? r : j - 1)] = 1.0;
    if (!tridiagonalQl(d, e, z, rows))
        return std::nullopt;
    std::vector<std::size_t> idx(j);
    std::iota(idx.begin(), idx.end(), std::size_t{ 0 });
    std::sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return d[a] < d[b] || (d[a] == d[b] && a < b); });
    RitzSystem out;
    for (std::size_t c : idx) {
        out.values.push_back(d[c]);
        std::vector<double> col(rows);
        for (std::size_t r = 0; r < rows; ++r)
            col[r] = z[r * j + c];
        out.vectors.push_back(std::move(col));
    }
    return out;
}

} // namespace

std::expected<LaplacianSpectrum, std::string> smallestLaplacianEigenpairs(std::size_t n, std::span<const UndirectedEdge> edges,
                                                                          std::span<const std::uint64_t> seeds, std::size_t count)
{
    if (n == 0 || seeds.size() != n)
        return std::unexpected(std::string("Laplacian: need at least one node and one seed per node"));
    NormalizedLaplacian op;
    op.n = n;
    std::vector<double> degree(n, 0.0);
    std::vector<std::vector<std::pair<std::size_t, double>>> rows(n);
    for (const UndirectedEdge& e : edges) {
        if (e.a >= n || e.b >= n)
            return std::unexpected("Laplacian: edge names node " + std::to_string(std::max(e.a, e.b)) + " of " + std::to_string(n));
        if (e.a == e.b)
            return std::unexpected("Laplacian: self-loop at node " + std::to_string(e.a));
        if (!(e.weight > 0) || !std::isfinite(e.weight))
            return std::unexpected(std::string("Laplacian: an edge weight is not positive and finite"));
        rows[e.a].push_back({ e.b, e.weight });
        rows[e.b].push_back({ e.a, e.weight });
        degree[e.a] += e.weight;
        degree[e.b] += e.weight;
    }
    {
        std::vector<bool> seen(n, false);
        std::vector<std::size_t> stack{ 0 };
        seen[0] = true;
        std::size_t reached = 1;
        while (!stack.empty()) {
            const std::size_t u = stack.back();
            stack.pop_back();
            for (const auto& [v, w] : rows[u])
                if (!seen[v]) {
                    seen[v] = true;
                    ++reached;
                    stack.push_back(v);
                }
        }
        if (reached != n)
            return std::unexpected(std::string("Laplacian: the graph is not connected"));
    }

    LaplacianSpectrum out;
    if (n == 1) { // Chung's convention: L = 0 for an isolated node
        out.pairs.push_back({ 0.0, 0.0, { 1.0 } });
        out.complete = true;
        return out;
    }
    op.sqrtDegree.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        op.sqrtDegree[i] = std::sqrt(degree[i]);
    op.rowStart.assign(n + 1, 0);
    for (std::size_t i = 0; i < n; ++i) {
        op.rowStart[i + 1] = op.rowStart[i] + rows[i].size();
        for (const auto& [j, w] : rows[i]) {
            op.column.push_back(j);
            op.scaled.push_back(w / (op.sqrtDegree[i] * op.sqrtDegree[j]));
        }
    }

    std::vector<double> scratch(n);
    auto residualOf = [&](const std::vector<double>& v, double value) {
        op.apply(v, scratch);
        double s = 0;
        for (std::size_t i = 0; i < n; ++i)
            s += (scratch[i] - value * v[i]) * (scratch[i] - value * v[i]);
        return std::sqrt(s);
    };

    // The null vector D^1/2 1, exact; every Lanczos vector is kept orthogonal to it.
    std::vector<double> nullVector = op.sqrtDegree;
    {
        const double norm = std::sqrt(dotProduct(nullVector, nullVector));
        for (double& x : nullVector)
            x /= norm;
    }
    out.pairs.push_back({ 0.0, residualOf(nullVector, 0.0), nullVector });

    const std::size_t wanted = std::min(count, n) - std::min<std::size_t>(1, std::min(count, n));
    const std::size_t maxVectors = dsmLanczosBytes / (sizeof(double) * n);
    std::vector<LaplacianEigenpair> locked;
    auto lockedValueAt = [&](std::size_t rank) { // rank-th smallest locked value, rank < locked.size()
        std::vector<double> values;
        for (const auto& p : locked)
            values.push_back(p.value);
        std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(rank), values.end());
        return values[rank];
    };

    for (std::uint64_t run = 0; wanted > 0; ++run) {
        const std::size_t space = n - 1 - locked.size(); // dimension orthogonal to null and locked vectors
        if (space == 0) {
            out.complete = true;
            break;
        }
        const bool verifying = locked.size() >= wanted;
        // A value below this is new; within the residual bounds of it, a copy of the wanted-th
        // smallest.
        double threshold = std::numeric_limits<double>::infinity(), thresholdResidual = 0;
        if (verifying) {
            threshold = lockedValueAt(wanted - 1);
            for (const auto& p : locked)
                if (p.value == threshold)
                    thresholdResidual = std::max(thresholdResidual, p.residual);
        }
        const std::size_t target = verifying ? 1 : wanted - locked.size();

        std::vector<const std::vector<double>*> fixed{ &nullVector };
        for (const auto& p : locked)
            fixed.push_back(&p.vector);

        std::vector<std::vector<double>> q;
        std::vector<double> alpha, beta;
        {
            std::vector<double> start(n);
            double norm = 0;
            for (std::uint64_t salt = 0; salt < 8 && norm == 0; ++salt) {
                for (std::size_t i = 0; i < n; ++i)
                    start[i] = startEntry(seeds[i], run * 8 + salt);
                const double before = std::sqrt(dotProduct(start, start));
                orthogonalize(start, fixed);
                const double after = std::sqrt(dotProduct(start, start));
                norm = after > 1e-6 * before ? after : 0; // else the start lies in the locked span
            }
            if (norm == 0)
                return std::unexpected(std::string("Laplacian: no start vector outside the converged eigenvectors"));
            for (double& x : start)
                x /= norm;
            q.push_back(std::move(start));
        }
        ++out.runs;

        std::size_t nextCheck = 1;
        std::vector<LaplacianEigenpair> found;
        bool exhausted = false;
        while (true) {
            const std::size_t j = q.size() - 1;
            std::vector<double> w(n);
            op.apply(q[j], w);
            const double a = dotProduct(q[j], w);
            for (std::size_t i = 0; i < n; ++i)
                w[i] -= a * q[j][i] + (j > 0 ? beta[j - 1] * q[j - 1][i] : 0.0);
            std::vector<const std::vector<double>*> basis = fixed;
            for (const auto& v : q)
                basis.push_back(&v);
            orthogonalize(w, basis);
            const double b = std::sqrt(dotProduct(w, w));
            alpha.push_back(a);
            ++out.iterations;
            const std::size_t steps = q.size();
            // Breakdown: span(q) is invariant to within the tolerance, so every Ritz pair has
            // passed.
            const bool breakdown = b <= dsmResidualTolerance || steps == space;
            if (breakdown || steps >= nextCheck) {
                nextCheck = steps + std::max<std::size_t>(1, steps / 16);
                auto last = ritzSystem(alpha, beta, false);
                if (!last)
                    return std::unexpected(std::string("Laplacian: the tridiagonal QL iteration did not converge"));
                // Residual estimates b |s_last| (exact in exact arithmetic) pick the Ritz pairs to check.
                std::vector<std::size_t> candidates;
                bool done = breakdown;
                if (!breakdown) {
                    done = last->values.size() >= target;
                    for (std::size_t i = 0; i < std::min(target, last->values.size()); ++i)
                        done = done && b * std::fabs(last->vectors[i][0]) <= dsmResidualTolerance;
                    // The run's smallest Ritz value passed and lies above the threshold: nothing
                    // new.
                    if (b * std::fabs(last->vectors[0][0]) <= dsmResidualTolerance && last->values[0] >= threshold)
                        done = true;
                }
                if (done) {
                    for (std::size_t i = 0; i < last->values.size() && candidates.size() < wanted; ++i)
                        if ((breakdown || b * std::fabs(last->vectors[i][0]) <= dsmResidualTolerance) && last->values[i] < threshold)
                            candidates.push_back(i);
                    auto whole = ritzSystem(alpha, beta, true);
                    if (!whole)
                        return std::unexpected(std::string("Laplacian: the tridiagonal QL iteration did not converge"));
                    bool allPassed = true;
                    found.clear();
                    for (std::size_t i : candidates) {
                        std::vector<double> y(n, 0.0);
                        for (std::size_t r = 0; r < steps; ++r)
                            for (std::size_t t = 0; t < n; ++t)
                                y[t] += whole->vectors[i][r] * q[r][t];
                        const double norm = std::sqrt(dotProduct(y, y));
                        for (double& x : y)
                            x /= norm;
                        const double value = dotProduct(y, [&] {
                            std::vector<double> ly(n);
                            op.apply(y, ly);
                            return ly;
                        }());
                        const double residual = residualOf(y, value);
                        if (residual > dsmResidualTolerance) {
                            allPassed = false;
                            continue;
                        }
                        // Within the residual bounds of the threshold: a copy of it, not a new
                        // value.
                        if (value + residual >= threshold - thresholdResidual)
                            continue;
                        found.push_back({ value, residual, std::move(y) });
                    }
                    if (allPassed || breakdown) {
                        if (!allPassed)
                            return std::unexpected(std::string("Laplacian: a Ritz pair failed the residual test at breakdown"));
                        exhausted = steps == space;
                        break;
                    }
                }
            }
            if (breakdown)
                break;
            if (q.size() + locked.size() + 1 >= maxVectors)
                return std::unexpected("Laplacian: Lanczos needs more than " + std::to_string(maxVectors) + " vectors of " +
                                       std::to_string(n) + " entries (dsmLanczosBytes)");
            beta.push_back(b);
            for (double& x : w)
                x /= b;
            q.push_back(std::move(w));
        }
        const bool added = !found.empty();
        for (auto& p : found)
            locked.push_back(std::move(p));
        if (exhausted) { // the runs spanned the space: every eigenvalue is a locked or a Ritz value
            out.complete = true;
            break;
        }
        if (!added && verifying)
            break;
    }

    std::sort(locked.begin(), locked.end(), [](const LaplacianEigenpair& a, const LaplacianEigenpair& b) { return a.value < b.value; });
    for (std::size_t i = 0; i < locked.size() && i < wanted; ++i)
        out.pairs.push_back(std::move(locked[i]));
    return out;
}

// --- forge deps --dsm: order, blocks and direction ---

namespace {

// Steps the exact order's dynamic program may take: 2^s (s + e) for s units and e arcs. At the
// limit (20 units, 44 arcs) it adds 0.29 s to a run on a 4-core laptop (README), and its tables
// take 2^s * 9 bytes; a strongly connected set has e >= s, so s <= 20 and at most 9 MiB.
constexpr std::uint64_t dsmExactOrderSteps = std::uint64_t{ 1 } << 26;

struct FeedbackOrder {
    std::vector<std::size_t> order;
    bool exact = true;
};

// The order of nodes 0..s-1 with the least total count of upward arcs: arc (u, v) means u depends
// on v and is upward when v comes after u. That is a minimum weighted feedback arc set, NP-hard
// (Karp 1972). arcs: merged (one per ordered pair), no self-loops. Exact by dynamic programming
// over subsets when 2^s (s + e) <= dsmExactOrderSteps: best(S) = min over v in S of best(S - v) +
// the count of arcs from S - v into v (v last among S). Otherwise the greedy of Eades, Lin and
// Smyth (1993), then single nodes moved to their best place until no move lowers the count. Ties
// put the smaller index first (callers number nodes in spectral order).
FeedbackOrder leastUpwardOrder(std::size_t s, const std::vector<DsmArc>& arcs)
{
    FeedbackOrder out;
    std::vector<std::vector<std::pair<std::size_t, std::uint64_t>>> into(s), from(s);
    for (const DsmArc& a : arcs) {
        into[a.to].push_back({ a.from, a.count });
        from[a.from].push_back({ a.to, a.count });
    }
    if (s < 32 && (std::uint64_t{ 1 } << s) * (s + arcs.size()) <= dsmExactOrderSteps) {
        const std::size_t full = (std::size_t{ 1 } << s) - 1;
        std::vector<std::uint64_t> best(full + 1, std::numeric_limits<std::uint64_t>::max());
        std::vector<std::uint8_t> last(full + 1, 0);
        best[0] = 0;
        for (std::size_t set = 1; set <= full; ++set) {
            for (std::size_t v = s; v-- > 0;) { // from the top, so a tie leaves the larger index last
                if (((set >> v) & 1) == 0)
                    continue;
                const std::size_t rest = set ^ (std::size_t{ 1 } << v);
                std::uint64_t cost = best[rest];
                for (const auto& [u, w] : into[v])
                    cost += ((rest >> u) & 1) != 0 ? w : 0;
                if (cost < best[set]) {
                    best[set] = cost;
                    last[set] = static_cast<std::uint8_t>(v);
                }
            }
        }
        for (std::size_t set = full; set != 0; set ^= std::size_t{ 1 } << last[set])
            out.order.push_back(last[set]);
        std::reverse(out.order.begin(), out.order.end());
        return out;
    }

    out.exact = false;
    // Eades-Lin-Smyth: a node nothing left depends on goes last, one depending on nothing left goes
    // first, else the one most depended on net of its own dependencies goes first.
    std::vector<std::uint64_t> dependedOn(s, 0), dependsOn(s, 0); // counts among nodes left
    for (const DsmArc& a : arcs) {
        dependsOn[a.from] += a.count;
        dependedOn[a.to] += a.count;
    }
    std::vector<bool> left(s, true);
    std::vector<std::size_t> head, tail;
    std::size_t remaining = s;
    auto take = [&](std::size_t x) {
        left[x] = false;
        --remaining;
        for (const auto& [u, w] : into[x])
            if (left[u])
                dependsOn[u] -= w;
        for (const auto& [v, w] : from[x])
            if (left[v])
                dependedOn[v] -= w;
    };
    while (remaining > 0) {
        for (bool moved = true; moved;) {
            moved = false;
            for (std::size_t x = s; x-- > 0;)
                if (left[x] && dependedOn[x] == 0) {
                    tail.push_back(x);
                    take(x);
                    moved = true;
                }
            for (std::size_t x = 0; x < s; ++x)
                if (left[x] && dependsOn[x] == 0) {
                    head.push_back(x);
                    take(x);
                    moved = true;
                }
        }
        if (remaining == 0)
            break;
        std::size_t pick = s;
        for (std::size_t x = 0; x < s; ++x) {
            if (!left[x])
                continue;
            const auto net = [&](std::size_t y) { return static_cast<std::int64_t>(dependedOn[y]) - static_cast<std::int64_t>(dependsOn[y]); };
            if (pick == s || net(x) > net(pick))
                pick = x;
        }
        head.push_back(pick);
        take(pick);
    }
    out.order = head;
    out.order.insert(out.order.end(), tail.rbegin(), tail.rend());

    // Insertion moves: take a node out and put it back where the fewest of its arcs point upward;
    // the total is a nonnegative integer that every accepted move lowers, so this ends.
    std::vector<std::uint64_t> outWeight(s, 0), inWeight(s, 0);
    for (bool improved = true; improved;) {
        improved = false;
        for (std::size_t x = 0; x < s; ++x) {
            const std::size_t at = static_cast<std::size_t>(std::find(out.order.begin(), out.order.end(), x) - out.order.begin());
            std::vector<std::size_t> others;
            others.reserve(s - 1);
            for (std::size_t y : out.order)
                if (y != x)
                    others.push_back(y);
            std::uint64_t cost = 0;
            for (const auto& [v, w] : from[x]) {
                outWeight[v] += w;
                cost += w;
            }
            for (const auto& [u, w] : into[x])
                inWeight[u] += w;
            // cost: upward count of x's arcs with x inserted before others[q]; q = 0 puts it first.
            std::uint64_t best = cost, current = cost;
            std::size_t bestAt = 0;
            for (std::size_t q = 1; q < s; ++q) {
                const std::size_t y = others[q - 1];
                cost = cost - outWeight[y] + inWeight[y];
                if (cost < best) {
                    best = cost;
                    bestAt = q;
                }
                if (q == at)
                    current = cost;
            }
            for (const auto& [v, w] : from[x])
                outWeight[v] = 0;
            for (const auto& [u, w] : into[x])
                inWeight[u] = 0;
            if (best < current) {
                others.insert(others.begin() + static_cast<std::ptrdiff_t>(bestAt), x);
                out.order = std::move(others);
                improved = true;
            }
        }
    }
    return out;
}

// The arcs among `members` (indices into a graph whose merged arcs are `arcs`), renumbered by
// members' positions, merged.
std::vector<DsmArc> arcsAmong(const std::vector<std::size_t>& members, const std::map<std::pair<std::size_t, std::size_t>, std::uint64_t>& arcs)
{
    std::unordered_map<std::size_t, std::size_t> local;
    for (std::size_t i = 0; i < members.size(); ++i)
        local.emplace(members[i], i);
    std::vector<DsmArc> out;
    for (const auto& [pair, count] : arcs) {
        auto a = local.find(pair.first), b = local.find(pair.second);
        if (a != local.end() && b != local.end())
            out.push_back({ a->second, b->second, count });
    }
    return out;
}

// `members` (0..m-1 in spectral order, arcs merged among them) in topological order of their
// strongly connected components, dependencies first, the smaller spectral index first among ready
// ones; each cyclic component in leastUpwardOrder. Returns the order and, per cyclic component, its
// members in that order and whether that order is exact.
struct DirectedOrder {
    std::vector<std::size_t> order;
    std::vector<std::pair<std::vector<std::size_t>, bool>> cycles;
};

DirectedOrder orderByDirection(std::size_t m, const std::vector<DsmArc>& arcs)
{
    std::vector<std::vector<std::size_t>> succ(m);
    for (const DsmArc& a : arcs)
        succ[a.from].push_back(a.to);
    const auto sccs = stronglyConnectedComponents(succ);
    std::vector<std::size_t> sccOf(m), rank(sccs.size());
    for (std::size_t c = 0; c < sccs.size(); ++c) {
        rank[c] = sccs[c].front(); // members ascend: the smallest spectral index
        for (std::size_t u : sccs[c])
            sccOf[u] = c;
    }
    std::vector<std::vector<std::size_t>> before(sccs.size()); // before[c]: components that come after c
    for (const DsmArc& a : arcs)
        if (sccOf[a.from] != sccOf[a.to])
            before[sccOf[a.to]].push_back(sccOf[a.from]); // a.from depends on a.to: a.to first
    DirectedOrder out;
    for (std::size_t c : topologicalOrder(before, rank)) {
        const auto& members = sccs[c];
        if (members.size() == 1) {
            out.order.push_back(members[0]);
            continue;
        }
        std::map<std::pair<std::size_t, std::size_t>, std::uint64_t> merged;
        for (const DsmArc& a : arcs)
            if (sccOf[a.from] == c && sccOf[a.to] == c)
                merged[{ a.from, a.to }] += a.count;
        const FeedbackOrder inner = leastUpwardOrder(members.size(), arcsAmong(members, merged));
        std::vector<std::size_t> placed;
        for (std::size_t i : inner.order)
            placed.push_back(members[i]);
        out.order.insert(out.order.end(), placed.begin(), placed.end());
        out.cycles.push_back({ std::move(placed), inner.exact });
    }
    return out;
}

} // namespace

std::size_t dsmEigengapBlocks(std::span<const double> values, std::span<const double> residuals)
{
    std::size_t top = 1;
    for (std::size_t i = 2; i < values.size(); ++i)
        if (values[i] - values[i - 1] > values[top] - values[top - 1])
            top = i;
    const double widest = values[top] - values[top - 1];
    for (std::size_t i = 1; i < top; ++i)
        if (values[i] - values[i - 1] >= widest - (residuals[i] + residuals[i - 1] + residuals[top] + residuals[top - 1]))
            return i;
    return top;
}

std::expected<DsmResult, std::string> analyzeDsm(std::span<const std::string> labels, std::span<const DsmArc> arcs,
                                                 std::optional<std::size_t> blocks)
{
    const std::size_t n = labels.size();
    if (blocks && *blocks == 0)
        return std::unexpected(std::string("dsm: the block count must be at least 1"));
    std::map<std::pair<std::size_t, std::size_t>, std::uint64_t> directed;
    std::vector<std::uint64_t> selfCount(n, 0);
    for (const DsmArc& a : arcs) {
        if (a.from >= n || a.to >= n)
            return std::unexpected("dsm: a dependency names unit " + std::to_string(std::max(a.from, a.to)) + " of " + std::to_string(n));
        if (a.from == a.to)
            selfCount[a.from] += a.count;
        else if (a.count > 0)
            directed[{ a.from, a.to }] += a.count;
    }
    std::vector<std::size_t> byLabel(n);
    std::iota(byLabel.begin(), byLabel.end(), std::size_t{ 0 });
    std::sort(byLabel.begin(), byLabel.end(), [&](std::size_t a, std::size_t b) { return labels[a] < labels[b]; });
    std::vector<std::size_t> labelRank(n);
    for (std::size_t i = 0; i < n; ++i)
        labelRank[byLabel[i]] = i;

    // Undirected weights: dependencies in either direction.
    std::map<std::pair<std::size_t, std::size_t>, std::uint64_t> undirected;
    for (const auto& [pair, count] : directed)
        undirected[{ std::min(pair.first, pair.second), std::max(pair.first, pair.second) }] += count;
    std::vector<std::vector<std::pair<std::size_t, std::uint64_t>>> neighbors(n);
    for (const auto& [pair, count] : undirected) {
        neighbors[pair.first].push_back({ pair.second, count });
        neighbors[pair.second].push_back({ pair.first, count });
    }

    // Connected components, members by label.
    std::vector<std::vector<std::size_t>> components;
    DsmResult result;
    {
        std::vector<bool> seen(n, false);
        for (std::size_t start : byLabel) {
            if (seen[start])
                continue;
            if (neighbors[start].empty()) {
                seen[start] = true;
                result.isolated.push_back(start);
                continue;
            }
            std::vector<std::size_t> members{ start }, stack{ start };
            seen[start] = true;
            while (!stack.empty()) {
                const std::size_t u = stack.back();
                stack.pop_back();
                for (const auto& [v, w] : neighbors[u])
                    if (!seen[v]) {
                        seen[v] = true;
                        members.push_back(v);
                        stack.push_back(v);
                    }
            }
            std::sort(members.begin(), members.end(), [&](std::size_t a, std::size_t b) { return labelRank[a] < labelRank[b]; });
            components.push_back(std::move(members));
        }
    }
    std::stable_sort(components.begin(), components.end(), [](const auto& a, const auto& b) { return a.size() > b.size(); });

    for (const auto& units : components) {
        const std::size_t nc = units.size();
        std::unordered_map<std::size_t, std::size_t> local;
        for (std::size_t i = 0; i < nc; ++i)
            local.emplace(units[i], i);
        std::vector<UndirectedEdge> edges;
        std::vector<std::uint64_t> degree(nc, 0), seeds(nc);
        for (std::size_t i = 0; i < nc; ++i) {
            seeds[i] = fnv1a64(labels[units[i]]);
            for (const auto& [v, w] : neighbors[units[i]]) {
                degree[i] += w;
                if (units[i] < v)
                    edges.push_back({ i, local.at(v), static_cast<double>(w) });
            }
        }
        auto spectrum = smallestLaplacianEigenpairs(nc, edges, seeds, dsmEigenvalueCount);
        if (!spectrum)
            return std::unexpected("dsm: component of " + std::to_string(nc) + " units: " + spectrum.error());
        if (spectrum->pairs.size() < 2)
            return std::unexpected("dsm: component of " + std::to_string(nc) + " units: no Fiedler vector");
        DsmComponent comp;
        for (const auto& p : spectrum->pairs) {
            comp.eigenvalues.push_back(p.value);
            comp.residuals.push_back(p.residual);
        }
        comp.iterations = spectrum->iterations;
        comp.runs = spectrum->runs;
        comp.complete = spectrum->complete;
        const auto& value = comp.eigenvalues;
        const auto& residual = comp.residuals;
        const std::size_t count = value.size();
        if (blocks) {
            comp.k = std::min(*blocks, nc);
            comp.eigengap = false;
        } else {
            comp.k = dsmEigengapBlocks(value, residual);
        }
        comp.gap = comp.k < count ? value[comp.k] - value[comp.k - 1] : 0.0;
        comp.fiedlerUnique = count < 3 || value[2] - value[1] > residual[1] + residual[2];

        // Fiedler order: y = D^-1/2 v_1 (the relaxed normalized-cut indicator, Shi and Malik 2000),
        // its sign chosen so that, weighted by count, dependencies get smaller entries than their
        // dependents and come first. The sign only breaks ties of the topological order below;
        // where the dependencies are symmetric the balance is rounding and the sign arbitrary,
        // though the same on every run.
        std::vector<double> y(nc);
        for (std::size_t i = 0; i < nc; ++i)
            y[i] = spectrum->pairs[1].vector[i] / std::sqrt(static_cast<double>(degree[i]));
        double balance = 0;
        for (const auto& [pair, count2] : directed) {
            auto a = local.find(pair.first), b = local.find(pair.second);
            if (a != local.end() && b != local.end())
                balance += static_cast<double>(count2) * (y[a->second] - y[b->second]);
        }
        if (balance < 0)
            for (double& x : y)
                x = -x;
        std::vector<std::size_t> spectral(nc);
        std::iota(spectral.begin(), spectral.end(), std::size_t{ 0 });
        std::sort(spectral.begin(), spectral.end(), [&](std::size_t a, std::size_t b) { return y[a] < y[b] || (y[a] == y[b] && a < b); });
        std::vector<std::size_t> position(nc);
        for (std::size_t i = 0; i < nc; ++i)
            position[spectral[i]] = i;

        // Blocks: k contiguous ranges of the Fiedler order with the least normalized cut, the sum
        // over blocks B of cut(B) / vol(B), by dynamic programming over the end of the last block.
        // With blocks ending at b, inner[a] is the weight inside [a, b), updated from the new
        // unit's edges in O(b) by suffix sums; cut = vol - 2 inner. O(k n^2) time, O(k n) memory.
        const std::size_t k = comp.k;
        std::vector<std::uint64_t> volume(nc + 1, 0), inner(nc + 1, 0), added(nc, 0);
        for (std::size_t i = 0; i < nc; ++i)
            volume[i + 1] = volume[i] + degree[spectral[i]];
        const double infinity = std::numeric_limits<double>::infinity();
        std::vector<double> best((k + 1) * (nc + 1), infinity);
        std::vector<std::size_t> cutAt((k + 1) * (nc + 1), 0);
        best[0] = 0;
        for (std::size_t b = 0; b < nc; ++b) {
            for (const auto& [v, w] : neighbors[units[spectral[b]]]) {
                const std::size_t t = position[local.at(v)];
                if (t < b)
                    added[t] += w;
            }
            std::uint64_t running = 0;
            for (std::size_t a = b; a-- > 0;) {
                running += added[a];
                inner[a] += running;
                added[a] = 0;
            }
            inner[b] = 0;
            for (std::size_t j = 1; j <= std::min(k, b + 1); ++j) {
                double& cell = best[j * (nc + 1) + b + 1];
                for (std::size_t a = j - 1; a <= b; ++a) {
                    const double previous = best[(j - 1) * (nc + 1) + a];
                    if (previous == infinity)
                        continue;
                    const std::uint64_t vol = volume[b + 1] - volume[a];
                    const double cost = previous + static_cast<double>(vol - 2 * inner[a]) / static_cast<double>(vol);
                    if (cost < cell) {
                        cell = cost;
                        cutAt[j * (nc + 1) + b + 1] = a;
                    }
                }
            }
        }
        std::vector<std::pair<std::size_t, std::size_t>> ranges(k); // [first, end) in spectral order
        for (std::size_t j = k, b = nc; j > 0; --j) {
            const std::size_t a = cutAt[j * (nc + 1) + b];
            ranges[j - 1] = { a, b };
            b = a;
        }
        std::vector<std::size_t> blockOf(nc);
        for (std::size_t t = 0; t < k; ++t)
            for (std::size_t i = ranges[t].first; i < ranges[t].second; ++i)
                blockOf[spectral[i]] = t;

        // Direction: blocks, then each block's units, in topological order of their strongly
        // connected components, dependencies first, ties to the spectral order.
        std::map<std::pair<std::size_t, std::size_t>, std::uint64_t> blockArcs;
        std::vector<std::map<std::pair<std::size_t, std::size_t>, std::uint64_t>> insideArcs(k);
        for (const auto& [pair, count2] : directed) {
            auto a = local.find(pair.first), b = local.find(pair.second);
            if (a == local.end() || b == local.end())
                continue;
            const std::size_t ta = blockOf[a->second], tb = blockOf[b->second];
            if (ta != tb)
                blockArcs[{ ta, tb }] += count2;
            else
                insideArcs[ta][{ position[a->second] - ranges[ta].first, position[b->second] - ranges[ta].first }] += count2;
        }
        std::vector<DsmArc> blockArcList;
        for (const auto& [pair, count2] : blockArcs)
            blockArcList.push_back({ pair.first, pair.second, count2 });
        const DirectedOrder blockOrder = orderByDirection(k, blockArcList);

        const std::size_t componentIndex = result.components.size();
        const std::size_t firstBlock = result.blocks.size();
        std::vector<std::size_t> globalBlock(k);
        for (std::size_t i = 0; i < k; ++i)
            globalBlock[blockOrder.order[i]] = firstBlock + i;
        std::vector<std::size_t> componentOrder;
        std::vector<DsmCycle> unitCycles;
        for (std::size_t t : blockOrder.order) {
            const std::size_t size = ranges[t].second - ranges[t].first;
            std::vector<DsmArc> inside;
            for (const auto& [pair, count2] : insideArcs[t])
                inside.push_back({ pair.first, pair.second, count2 });
            const DirectedOrder unitOrder = orderByDirection(size, inside);
            DsmBlock block;
            block.component = componentIndex;
            for (std::size_t i : unitOrder.order)
                block.members.push_back(units[spectral[ranges[t].first + i]]);
            componentOrder.insert(componentOrder.end(), block.members.begin(), block.members.end());
            for (const auto& [members, exact] : unitOrder.cycles) {
                DsmCycle cycle;
                cycle.exact = exact;
                for (std::size_t i : members)
                    cycle.members.push_back(units[spectral[ranges[t].first + i]]);
                unitCycles.push_back(std::move(cycle));
            }
            result.blocks.push_back(std::move(block));
        }
        for (const auto& [members, exact] : blockOrder.cycles) {
            DsmCycle cycle;
            cycle.ofBlocks = true;
            cycle.exact = exact;
            for (std::size_t t : members)
                cycle.members.push_back(globalBlock[t]);
            result.cycles.push_back(std::move(cycle));
        }
        result.cycles.insert(result.cycles.end(), unitCycles.begin(), unitCycles.end());
        comp.units = componentOrder;
        result.order.insert(result.order.end(), componentOrder.begin(), componentOrder.end());
        result.components.push_back(std::move(comp));
    }
    result.order.insert(result.order.end(), result.isolated.begin(), result.isolated.end());

    // Positions, block of each unit, then counts and upward dependencies.
    std::vector<std::size_t> pos(n), blockIndex(n, std::numeric_limits<std::size_t>::max());
    for (std::size_t i = 0; i < result.order.size(); ++i)
        pos[result.order[i]] = i;
    for (std::size_t b = 0; b < result.blocks.size(); ++b)
        for (std::size_t u : result.blocks[b].members) {
            blockIndex[u] = b;
            result.blocks[b].internal += selfCount[u];
        }
    for (const auto& [pair, count] : directed) {
        const std::size_t ba = blockIndex[pair.first], bb = blockIndex[pair.second];
        if (ba == bb) {
            result.blocks[ba].internal += count;
        } else {
            result.blocks[ba].external += count;
            result.blocks[bb].external += count;
        }
    }
    std::vector<std::size_t> cycleOfUnit(n, std::numeric_limits<std::size_t>::max()), cycleOfBlock(result.blocks.size(), std::numeric_limits<std::size_t>::max());
    for (std::size_t c = 0; c < result.cycles.size(); ++c)
        for (std::size_t m : result.cycles[c].members)
            (result.cycles[c].ofBlocks ? cycleOfBlock[m] : cycleOfUnit[m]) = c;
    for (const auto& [pair, count] : directed) {
        if (pos[pair.first] > pos[pair.second])
            continue;
        const std::size_t ba = blockIndex[pair.first], bb = blockIndex[pair.second];
        const std::size_t c = ba == bb ? cycleOfUnit[pair.first] : cycleOfBlock[ba];
        if (c >= result.cycles.size())
            return std::unexpected(std::string("dsm: an upward dependency outside every cycle (internal error)"));
        result.cycles[c].upward.push_back({ pair.first, pair.second, count });
    }
    for (DsmCycle& c : result.cycles)
        std::sort(c.upward.begin(), c.upward.end(), [&](const DsmArc& a, const DsmArc& b) {
            return std::pair(pos[a.from], pos[a.to]) < std::pair(pos[b.from], pos[b.to]);
        });
    // Cycles in DSM order of their first unit; a block cycle before the unit cycles of its first
    // block.
    auto firstPosition = [&](const DsmCycle& c) {
        return c.ofBlocks ? pos[result.blocks[c.members.front()].members.front()] : pos[c.members.front()];
    };
    std::stable_sort(result.cycles.begin(), result.cycles.end(), [&](const DsmCycle& a, const DsmCycle& b) {
        return std::pair(firstPosition(a), !a.ofBlocks) < std::pair(firstPosition(b), !b.ofBlocks);
    });
    return result;
}
