// forge similar: compiling a unit to LLVM IR and reading its functions as canonical tokens (similar
// design, "Mechanism": "Input" and "Canonical form"), matching the repeats among them with a suffix
// array ("Matching"), and the command ("Commands").
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// --- Compile database paths and compiler style, shared with forge keys ---

bool isClStyle(const CompileCommand& command)
{
    if (command.arguments.empty())
        return false;
    std::string_view compiler = command.arguments.front();
    if (const std::size_t slash = compiler.find_last_of("/\\"); slash != std::string_view::npos)
        compiler.remove_prefix(slash + 1);
    // Compared without a lower-case copy: `Session::configure` asks it for each unit, and a copy of
    // a name longer than a string holds in place allocates.
    for (const std::string_view name : { "cl", "cl.exe", "clang-cl", "clang-cl.exe" })
        if (std::ranges::equal(compiler, name, [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; }))
            return true;
    return false;
}

std::string slashedOpenMp(std::string_view argument, bool clStyle)
{
    // The three spellings clang-cl 23.1.1 lists; it reads -openmp:llvm as -o with the file
    // "penmp:llvm" (measured with -###), so that one is left alone.
    if (clStyle && (argument == "-openmp" || argument == "-openmp-" || argument == "-openmp:experimental"))
        return "/" + std::string(argument.substr(1));
    return std::string(argument);
}

void joinInto(std::string& into, std::string_view directory, std::string_view name)
{
    into.assign(directory);
    if (!into.empty() && into.back() != '/' && into.back() != '\\')
        into += '/';
    into.append(name);
}

std::string joinPath(std::string_view directory, std::string_view name)
{
    std::string joined;
    joinInto(joined, directory, name);
    return joined;
}

bool isAbsolutePath(std::string_view path)
{
    return !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
}

bool namesFile(std::string_view argument, std::string_view file, std::string_view directory)
{
    // A path as it is compared: itself when absolute, else directory, a slash and the path, read in
    // place, since `ClangJobPlans` asks it of each argument of each unit.
    struct Joined {
        std::string_view head, separator, tail;
        std::size_t size() const { return head.size() + separator.size() + tail.size(); }
        char operator[](std::size_t i) const
        {
            return i < head.size() ? head[i] : i < head.size() + separator.size() ? separator[i - head.size()]
                                                                                  : tail[i - head.size() - separator.size()];
        }
    };
    auto joined = [&](std::string_view path) {
        if (isAbsolutePath(path))
            return Joined{ path, {}, {} };
        const bool slash = !directory.empty() && directory.back() != '/' && directory.back() != '\\';
        return Joined{ directory, slash ? "/" : "", path };
    };
    auto comparable = [](char c) {
        if (c == '\\')
            return '/';
#ifdef _WIN32
        // Windows paths ignore case.
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#else
        return c;
#endif
    };
    const Joined a = joined(argument), b = joined(file);
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (comparable(a[i]) != comparable(b[i]))
            return false;
    return true;
}

// --- Cache keys, shared with forge keys ---

std::filesystem::path pathFromUtf8(std::string_view text)
{
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

std::expected<void, std::string> hashFile(Hasher& hasher, std::string_view path)
{
    hasher.add(path);
    auto contents = readFile(path);
    hasher.add(static_cast<std::uint64_t>(contents.has_value()));
    if (!contents)
        return std::unexpected(contents.error());
    hasher.add(*contents);
    return {};
}

namespace {

std::int64_t racyGuardWindowTicks()
{
#ifdef _WIN32
    return 2LL * 10'000'000LL; // 2 seconds in 100 ns FILETIME ticks
#else
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::filesystem::file_time_type::duration>(std::chrono::seconds(2)).count());
#endif
}

CachedDirListing readDirectoryListing(const std::string& path)
{
    CachedDirListing listing;
    std::error_code error;
    std::filesystem::directory_iterator entries(pathFromUtf8(path), error);
    for (; !error && entries != std::filesystem::directory_iterator(); entries.increment(error))
        listing.names.push_back(pathToUtf8(entries->path().filename()));
    listing.ok = !error;
    std::sort(listing.names.begin(), listing.names.end());
    return listing;
}

void hashCachedDirectoryListing(Hasher& hasher, const std::string& path, const CachedDirListing& listing,
                                const std::set<std::string>* only = nullptr)
{
    hasher.add(path);
    std::vector<std::string_view> kept;
    kept.reserve(listing.names.size());
    for (const std::string& name : listing.names)
        if (only == nullptr || only->contains(lowered(name)))
            kept.push_back(name);
    hasher.add(static_cast<std::uint64_t>(listing.ok ? 1 : 0));
    hasher.add(static_cast<std::uint64_t>(kept.size()));
    for (std::string_view name : kept)
        hasher.add(name);
}

} // namespace

// Validating N passes or units reads each unique header and lists each unique directory once
// instead of N times.
std::shared_ptr<ValidationCache::FileEntry> ValidationCache::getFile(const std::string& path)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (auto it = files.find(path); it != files.end())
            return it->second;
    }
    auto entry = std::make_shared<FileEntry>();
    entry->meta = statFileMeta(path);
    auto bytes = readFile(path);
    if (bytes) {
        entry->ok = true;
        entry->contentHash = contentHash(*bytes);
        entry->contentsOrError = std::move(*bytes);
    } else {
        entry->ok = false;
        entry->contentsOrError = bytes.error();
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto [it, inserted] = files.try_emplace(path, std::move(entry));
    return it->second;
}

std::shared_ptr<CachedDirListing> ValidationCache::getDir(const std::string& path)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (auto it = dirs.find(path); it != dirs.end())
            return it->second;
    }
    auto listing = std::make_shared<CachedDirListing>(readDirectoryListing(path));
    std::lock_guard<std::mutex> lock(mutex);
    auto [it, inserted] = dirs.try_emplace(path, std::move(listing));
    return it->second;
}

namespace {

std::vector<std::string> extractIncludeDirectories(const CompileCommand& command, std::string_view relativeTo)
{
    // Longest first, so that no option hides a longer one it is a prefix of.
    constexpr std::string_view options[] = { "/external:I", "-external:I", "-idirafter", "-isystem", "-iquote", "/imsvc", "-I", "/I" };
    std::vector<std::string> directories;
    for (std::size_t i = 1; i < command.arguments.size(); ++i) {
        const std::string& argument = command.arguments[i];
        for (std::string_view option : options) {
            if (!argument.starts_with(option))
                continue;
            std::string raw;
            if (argument.size() > option.size())
                raw = argument.substr(option.size());
            else if (i + 1 < command.arguments.size())
                raw = command.arguments[++i];
            else
                break;
            directories.push_back(isAbsolutePath(raw) ? raw : joinPath(relativeTo, raw));
            break;
        }
    }
    return directories;
}

// Adds a directory's path and its sorted entry names to hasher. only: when given, the entries kept,
// by name with ASCII capitals lowered; every entry otherwise.
void hashDirectoryListing(Hasher& hasher, const std::string& path, const std::set<std::string>* only = nullptr,
                          ValidationCache* cache = nullptr)
{
    if (cache != nullptr) {
        auto listing = cache->getDir(path);
        hashCachedDirectoryListing(hasher, path, *listing, only);
        return;
    }
    CachedDirListing listing = readDirectoryListing(path);
    hashCachedDirectoryListing(hasher, path, listing, only);
}

// The directories holding a set of files and the lowered components of their paths. A header that
// shadows `#include "x/mode.h"` or `"mode.h"` beside an including file is named by the spelling's
// first component, which is a component of the path of the file the include reached. Only entries
// with such a name can shadow, so a build output or an editor's file appearing beside a source
// changes nothing. Lowered, because Windows matches names regardless of case.
struct ShadowScope {
    std::set<std::string> directories;
    std::set<std::string> components;

    // Adds file's directory and the components of its path.
    void add(const std::string& file)
    {
        std::filesystem::path path = pathFromUtf8(file);
        directories.insert(pathToUtf8(path.parent_path()));
        for (const std::filesystem::path& component : path.relative_path())
            components.insert(lowered(pathToUtf8(component)));
    }
};

} // namespace

// Adds the listing of each directory holding one of files, kept to the entries that can shadow
// (ShadowScope).
void hashDirectoriesOf(Hasher& hasher, const std::vector<std::string>& files, ValidationCache* cache)
{
    ShadowScope scope;
    for (const std::string& file : files)
        scope.add(file);
    hasher.add(static_cast<std::uint64_t>(scope.directories.size()));
    for (const std::string& directory : scope.directories)
        hashDirectoryListing(hasher, directory, &scope.components, cache);
}

// Adds the full listing of each include directory command names, relative ones resolved against
// relativeTo.
void hashIncludeDirectories(Hasher& hasher, const CompileCommand& command, std::string_view relativeTo,
                            ValidationCache* cache)
{
    std::vector<std::string> directories = extractIncludeDirectories(command, relativeTo);
    hasher.add(static_cast<std::uint64_t>(directories.size()));
    for (const std::string& directory : directories)
        hashDirectoryListing(hasher, directory, nullptr, cache);
}

// --- The per-unit result cache of forge keys, headers, layout, odr, traits and traps ---

KeyedFile keyedFileOnDisk(const std::string& path, ValidationCache* cache)
{
    if (cache != nullptr) {
        auto entry = cache->getFile(path);
        return { path, entry->ok ? std::optional<std::uint64_t>(entry->contentHash) : std::nullopt };
    }
    auto bytes = readFile(path);
    return { path, bytes ? std::optional<std::uint64_t>(contentHash(*bytes)) : std::nullopt };
}

namespace {

// Adds files to a key: their count, then each one's path, whether it could be read and its content
// hash.
void hashKeyedFiles(Hasher& hasher, std::span<const KeyedFile> files)
{
    hasher.add(static_cast<std::uint64_t>(files.size()));
    for (const KeyedFile& file : files) {
        hasher.add(file.path);
        hasher.add(static_cast<std::uint64_t>(file.contentHash.has_value()));
        if (file.contentHash)
            hasher.add(*file.contentHash);
    }
}

} // namespace

std::string resultKey(std::string_view context, const CompileCommand& command, std::span<const KeyedFile> files,
                      std::span<const KeyedFile> extraFiles, ValidationCache* cache)
{
    Hasher hasher;
    hasher.add(context);
    hasher.add(command.directory);
    hasher.add(command.file);
    hasher.add(static_cast<std::uint64_t>(command.arguments.size()));
    for (const std::string& argument : command.arguments) {
        hasher.add(argument);
        // clang-cl adds the directories a variable these name holds as system include directories.
        for (std::string_view option : { std::string_view("/external:env:"), std::string_view("-external:env:") })
            if (argument.starts_with(option))
                hasher.add(environmentValue(std::string_view(argument).substr(option.size())));
    }
    hashKeyedFiles(hasher, files);
    hashKeyedFiles(hasher, extraFiles);
    hashIncludeDirectories(hasher, command, command.directory, cache);
    std::vector<std::string> paths;
    paths.reserve(files.size());
    for (const KeyedFile& file : files)
        paths.push_back(file.path);
    hashDirectoriesOf(hasher, paths, cache);
    return hasher.hex();
}

// Every byte of the executable rather than forgeVersion, which names every build of a dirty tree
// alike. Reading and hashing the 15,978,496-byte forge.exe took 28 ms (7.1 ms reading, 20.4 ms
// hashing; minimum of 15, i5-1035G4, 2026-12-10), once per run that has a unit to look up.
std::expected<std::string, std::string> forgeIdentity()
{
    static const std::expected<std::string, std::string> identity = []() -> std::expected<std::string, std::string> {
#ifdef _WIN32
        std::wstring path(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0 || length >= path.size())
            return std::unexpected("cannot name forge's own executable: Windows error " + std::to_string(GetLastError()));
        path.resize(length);
        auto bytes = readFile(utf16ToUtf8(path));
#else
        auto bytes = readFile("/proc/self/exe");
#endif
        if (!bytes)
            return std::unexpected(bytes.error());
        Hasher hasher;
        hasher.add(*bytes);
        return hasher.hex();
    }();
    return identity;
}

std::string resultCacheContext(std::string_view identity, std::string_view command, std::string_view root,
                               std::string_view libclang, std::span<const std::string> options)
{
    Hasher hasher;
    hasher.add(identity);
    hasher.add(command);
    hasher.add(root);
    hasher.add(libclang);
    hasher.add(static_cast<std::uint64_t>(options.size()));
    for (const std::string& option : options)
        hasher.add(option);
    for (std::string_view name : resultCacheEnvironment) {
        hasher.add(name);
        hasher.add(environmentValue(name));
    }
    return hasher.hex();
}

std::expected<std::vector<std::string>, std::string> keyedArguments(std::span<const std::string_view> args,
                                                                    std::span<const std::string_view> valued,
                                                                    std::span<const std::string_view> unkeyed,
                                                                    std::span<const std::string> paths)
{
    const auto listed = [](std::span<const std::string_view> list, std::string_view name) {
        return std::find(list.begin(), list.end(), name) != list.end();
    };
    std::vector<std::string> keyed;
    std::vector<std::string> found;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view argument = args[i];
        if (!argument.starts_with('-')) {
            found.emplace_back(argument);
            continue;
        }
        const std::string_view name = argument.substr(0, argument.find('='));
        const bool takesNext = name == argument && listed(valued, name) && i + 1 < args.size();
        if (!listed(unkeyed, name)) {
            keyed.emplace_back(argument);
            if (takesNext)
                keyed.emplace_back(args[i + 1]);
        }
        if (takesNext)
            ++i;
    }
    if (!std::equal(found.begin(), found.end(), paths.begin(), paths.end()))
        return std::unexpected("cannot key the cache: the arguments taken for unit paths are not the paths the "
                               "arguments name (an option that takes a value is missing from the cache's list)");
    return keyed;
}

std::string resultCacheHelp(std::string_view command, std::string_view keyedOptions)
{
    // Laid out for the longest folder, build/headers/, within 80 columns.
    const std::string folder = "build/" + std::string(command) + "/";
    return "Cache: each unit's result is kept in " + folder +
           " under the root and\n"
           "reused while its key is unchanged: this forge executable, libclang's path\n"
           "and version, the root, the options below, the unit's database entry, the\n"
           "contents of every file its parse read, the file names in its include\n"
           "directories and those beside the files read that could shadow one, and the\n"
           "variables INCLUDE, EXTERNAL_INCLUDE, CPATH, C_INCLUDE_PATH,\n"
           "CPLUS_INCLUDE_PATH, VCToolsInstallDir, VCINSTALLDIR, WindowsSdkDir,\n"
           "UniversalCRTSdkDir, WindowsSDKVersion, UCRTVersion and any /external:env:\n"
           "names. A toolset clang finds by itself (on PATH, through the Visual Studio\n"
           "setup API or the registry, or a GCC installation on Linux) is not keyed:\n"
           "after installing one side by side, delete " +
           folder +
           " to clear the\n"
           "cache, or a stale result can be served. The summary says how many units\n"
           "came from the cache.\n"
           "Keyed options: " +
           (keyedOptions.empty() ? std::string("none") : std::string(keyedOptions)) + ".\n";
}

// The folder is made before any key lists a directory. Made by the first store instead, it would
// change the listing of the root (or of build/) that keys made earlier in the run had hashed when a
// file read has build (or the command's name) as a component, so the next run would miss every slot
// this one stored (reasoned, not observed). A folder that cannot be made is named by the store that
// needs it.
ResultCache::ResultCache(std::string_view root, std::string_view command, std::string context)
    : directory_(joinPath(joinPath(root, "build"), command)), context_(std::move(context))
{
    std::error_code ignored;
    std::filesystem::create_directories(pathFromUtf8(directory_), ignored);
}

// The arguments give each database entry of one source its own slot: keyed by the source alone,
// each entry's result replaced the other's, and a second forge keys run over a 27-entry database
// took only its 11 sources listed once from the cache, not all 27 entries (2026-12-08).
std::string ResultCache::slotPath(const CompileCommand& command) const
{
    Hasher hasher;
    hasher.add(command.directory);
    hasher.add(command.file);
    for (const std::string& argument : command.arguments)
        hasher.add(argument);
    return joinPath(directory_, hasher.hex() + ".json");
}

std::optional<JsonValue> ResultCache::load(const CompileCommand& command)
{
    auto text = readFile(slotPath(command));
    if (!text)
        return std::nullopt;
    auto slot = parseJson(*text);
    if (!slot || !slot->isObject())
        return std::nullopt;
    const auto onDisk = [&](std::string_view name) -> std::optional<std::vector<KeyedFile>> {
        const JsonValue* list = slot->get(name);
        if (list == nullptr || !list->isArray())
            return std::nullopt;
        std::vector<KeyedFile> files;
        for (const JsonValue& path : list->arrVal) {
            if (!path.isString())
                return std::nullopt;
            files.push_back(keyedFileOnDisk(path.strVal, &validation_));
        }
        return files;
    };
    const JsonValue* key = slot->get("key");
    JsonValue* result = slot->getMut("result");
    if (key == nullptr || !key->isString() || result == nullptr)
        return std::nullopt;
    auto files = onDisk("files");
    auto extraFiles = onDisk("extraFiles");
    if (!files || !extraFiles || key->strVal != resultKey(context_, command, *files, *extraFiles, &validation_))
        return std::nullopt;
    return std::move(*result);
}

std::expected<void, std::string> ResultCache::store(const CompileCommand& command, std::span<const KeyedFile> files,
                                                    std::span<const std::string> extraFiles, const std::function<void(JsonWriter&)>& write)
{
    std::vector<KeyedFile> extra;
    extra.reserve(extraFiles.size());
    for (const std::string& path : extraFiles)
        extra.push_back(keyedFileOnDisk(path, &validation_));
    JsonWriter json;
    json.beginObject().key("key").string(resultKey(context_, command, files, extra, &validation_)).key("files").beginArray();
    for (const KeyedFile& file : files)
        json.string(file.path);
    json.endArray().key("extraFiles").beginArray();
    for (const KeyedFile& file : extra)
        json.string(file.path);
    json.endArray().key("result");
    write(json);
    json.endObject();
    std::error_code error;
    std::filesystem::create_directories(pathFromUtf8(directory_), error);
    if (error)
        return std::unexpected("cannot create " + directory_ + ": " + error.message());
    return writeFileAtomically(slotPath(command), json.text());
}

namespace {

// --- Cache ---

// Version of the canonicalizer + binary token cache format. Bumping this invalidates stale
// build/similar/ entries automatically, so tokens from an older canonicalizer are never mixed in.
// 3: a quoted name is a type only when it is a struct, class or union (`isTypeName`).
// 4: the tokens come from one front-end run per unit and an optimiser run on its bitcode for each
// pass, so the code of a pass that a flag of the unit adds (a sanitizer, profile counters) is gone.
constexpr std::uint32_t similarTokenFormatVersion = 4;

// The cache key of a unit: its format version, the arguments of the clang runs that make the entry
// (output paths left out), the contents of each file in the dependency list (resolved against
// command.directory when relative), the entries of each include directory and of each dependency's
// directory, or a named error when a listed file cannot be read. whole: the entry is
// compileUnitIr's one whole compile; otherwise it is the token cache's, made by the front end and
// an optimiser run.
std::expected<std::string, std::string> cacheKey(const CompileCommand& command, bool inlined,
                                                 const std::vector<std::string>& dependencies,
                                                 ValidationCache* cache = nullptr,
                                                 std::vector<std::string>* outResolvedDeps = nullptr, bool whole = false)
{
    Hasher hasher;
    hasher.add(static_cast<std::uint64_t>(similarTokenFormatVersion));
    hasher.add(command.directory);
    for (IrStage stage : { IrStage::Whole, IrStage::FrontEnd, IrStage::Optimise }) {
        if ((stage == IrStage::Whole) != whole)
            continue;
        auto arguments = irArguments(command, inlined, "", "", stage);
        if (!arguments)
            return std::unexpected(arguments.error());
        for (const std::string& argument : *arguments)
            hasher.add(argument);
    }
    std::vector<std::string> resolvedDeps;
    resolvedDeps.reserve(dependencies.size());
    for (const std::string& dependency : dependencies) {
        std::string full = isAbsolutePath(dependency) ? dependency : joinPath(command.directory, dependency);
        if (cache != nullptr) {
            auto entry = cache->getFile(full);
            hasher.add(full);
            hasher.add(static_cast<std::uint64_t>(entry->ok));
            if (!entry->ok)
                return std::unexpected(entry->contentsOrError);
            hasher.add(entry->contentsOrError);
        } else {
            if (auto hashed = hashFile(hasher, full); !hashed)
                return std::unexpected(hashed.error());
        }
        resolvedDeps.push_back(std::move(full));
    }
    hashIncludeDirectories(hasher, command, command.directory, cache);
    hashDirectoriesOf(hasher, resolvedDeps, cache);
    if (outResolvedDeps != nullptr)
        *outResolvedDeps = std::move(resolvedDeps);
    return hasher.hex();
}

// The first line of clang's stderr that holds an error, else its first non-empty line.
std::string firstErrorLine(std::string_view stderrText)
{
    std::string firstLine;
    for (std::string_view raw : splitLines(stderrText)) {
        std::string_view line = trim(raw);
        if (line.find("error") != std::string_view::npos)
            return std::string(line);
        if (firstLine.empty())
            firstLine = std::string(line);
    }
    return firstLine;
}

// --- Canonical form ---

bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

bool isWordChar(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// A name inside an identifier: word characters plus the '.', '$' and '-' LLVM allows unquoted.
bool isNameChar(char c)
{
    return isWordChar(c) || c == '.' || c == '$' || c == '-';
}

// The end of the quoted string that starts at text[start] == '"': the index after its closing
// quote, or text.size() when unterminated. A backslash escapes the next character.
std::size_t skipQuoted(std::string_view text, std::size_t start)
{
    std::size_t i = start + 1;
    while (i < text.size() && text[i] != '"')
        i += text[i] == '\\' ? 2 : 1;
    return std::min(i + 1, text.size());
}

} // namespace

std::string_view metadataField(std::string_view record, std::string_view key)
{
    std::size_t i = record.find('(');
    if (i == std::string_view::npos)
        return {};
    ++i;
    while (i < record.size()) {
        while (i < record.size() && (record[i] == ' ' || record[i] == ','))
            ++i;
        std::size_t colon = record.find(':', i);
        if (colon == std::string_view::npos || i >= record.size() || record[i] == ')')
            return {};
        std::string_view name = record.substr(i, colon - i);
        i = colon + 1;
        while (i < record.size() && record[i] == ' ')
            ++i;
        std::size_t start = i;
        if (i < record.size() && record[i] == '"')
            i = skipQuoted(record, i);
        else {
            int depth = 0;
            for (; i < record.size(); ++i) {
                char c = record[i];
                if (c == '(' || c == '{')
                    ++depth;
                else if (c == ')' || c == '}') {
                    if (depth == 0)
                        break;
                    --depth;
                } else if (c == ',' && depth == 0)
                    break;
            }
        }
        if (name == key)
            return record.substr(start, i - start);
    }
    return {};
}

long parseReference(std::string_view text)
{
    if (text.size() < 2 || text[0] != '!' || !isDigit(text[1]))
        return -1;
    long id = 0;
    for (std::size_t i = 1; i < text.size() && isDigit(text[i]); ++i)
        id = id * 10 + (text[i] - '0');
    return id;
}

std::string unquote(std::string_view text)
{
    if (text.size() < 2 || text.front() != '"')
        return std::string(text);
    text = text.substr(1, text.size() - 2);
    auto hexValue = [](char c) { return isDigit(c) ? c - '0' : (std::tolower(static_cast<unsigned char>(c)) - 'a' + 10); };
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\\') {
            out += '\\';
            ++i;
        } else if (text[i] == '\\' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
            out += static_cast<char>(hexValue(text[i + 1]) * 16 + hexValue(text[i + 2]));
            i += 2;
        } else
            out += text[i];
    }
    return out;
}

std::expected<std::vector<std::string_view>, std::string> readMetadataRecords(std::string_view ir)
{
    std::vector<std::string_view> records;
    for (std::string_view line : splitLines(ir)) {
        long id = parseReference(line);
        if (id < 0)
            continue;
        std::size_t equals = line.find(" = ");
        if (equals == std::string_view::npos)
            continue;
        // Records live in a table indexed by id, so a corrupt id must not size it. retro.cpp's IR,
        // the largest unit's, has 75,200 records, highest id 75,195; 2^26 is about 890 times that.
        if (id > (1 << 26))
            return std::unexpected("metadata id !" + std::to_string(id) + " is implausibly large");
        std::string_view body = line.substr(equals + 3);
        if (body.starts_with("distinct "))
            body.remove_prefix(9);
        while (!body.empty() && (body.back() == '\r' || body.back() == ' '))
            body.remove_suffix(1);
        if (records.size() <= static_cast<std::size_t>(id))
            records.resize(static_cast<std::size_t>(id) + 1);
        records[static_cast<std::size_t>(id)] = body;
    }
    return records;
}

// A character of a path in normalizedPath's form.
static char normalizedPathChar(char c)
{
    if (c == '\\')
        return '/';
#ifdef _WIN32
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#else
    return c;
#endif
}

void normalizePath(std::string& path)
{
    for (char& c : path)
        c = normalizedPathChar(c);
}

std::string normalizedPath(std::string path)
{
    normalizePath(path);
    return path;
}

bool isPathUnderRoot(std::string_view path, std::string_view root)
{
    // Compared character by character in normalizedPath's form, not copied into it: the copies
    // allocated 4 times for each path the preprocessor resolved, 1,400 times in `Ipopt`'s 390 units
    // after the first 20 (2026-12-19).
    while (root.size() > 1 && normalizedPathChar(root.back()) == '/')
        root.remove_suffix(1);
    if (path.size() < root.size())
        return false;
    for (std::size_t i = 0; i < root.size(); ++i)
        if (normalizedPathChar(path[i]) != normalizedPathChar(root[i]))
            return false;
    return path.size() == root.size() || normalizedPathChar(path[root.size()]) == '/';
}

std::string canonicalTop(std::string_view root)
{
    std::error_code error;
    const std::filesystem::path real = std::filesystem::canonical(pathFromUtf8(root), error);
    return error ? std::string(root) : pathToUtf8(real);
}

std::expected<std::string_view, std::string> metadataRecord(const std::vector<std::string_view>& records, long id)
{
    if (id < 0 || static_cast<std::size_t>(id) >= records.size() || records[static_cast<std::size_t>(id)].empty())
        return std::unexpected("!" + std::to_string(id) + " refers to metadata that does not exist");
    return records[static_cast<std::size_t>(id)];
}

std::string diFilePath(std::string_view record)
{
    std::string filename = unquote(metadataField(record, "filename"));
    std::string directory = unquote(metadataField(record, "directory"));
    return isAbsolutePath(filename) ? filename : joinPath(directory, filename);
}

std::expected<int, std::string> metadataInteger(std::string_view record, std::string_view key)
{
    const std::string_view text = metadataField(record, key);
    if (text.empty())
        return 0;
    const auto value = parseUnsignedInt64(text);
    if (!value || *value > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
        return std::unexpected(std::string(key) + ": " + std::string(text) + " is not a whole number up to " +
                               std::to_string(std::numeric_limits<int>::max()));
    return static_cast<int>(*value);
}

std::expected<std::string, std::string> scopeFile(const std::vector<std::string_view>& records, long id)
{
    // Scopes nest a few levels (lexical blocks inside a function); the bound stops a cycle.
    for (int depth = 0; depth < 4096; ++depth) {
        auto record = metadataRecord(records, id);
        if (!record)
            return std::unexpected(record.error());
        if (record->starts_with("!DIFile("))
            return slashes(diFilePath(*record));
        long file = parseReference(metadataField(*record, "file"));
        if (file >= 0) {
            auto fileRecord = metadataRecord(records, file);
            if (!fileRecord)
                return std::unexpected(fileRecord.error());
            if (!fileRecord->starts_with("!DIFile("))
                return std::unexpected("!" + std::to_string(file) + " is not a DIFile");
            return slashes(diFilePath(*fileRecord));
        }
        id = parseReference(metadataField(*record, "scope"));
        if (id < 0)
            return std::unexpected("a scope chain that names no file");
    }
    return std::unexpected("a cyclic scope chain");
}

std::string subprogramName(std::string_view subprogram, const std::vector<std::string_view>& records)
{
    std::string name = unquote(metadataField(subprogram, "name"));
    long scope = parseReference(metadataField(subprogram, "scope"));
    // Scopes nest a few levels; the bound stops a cycle in malformed IR.
    for (int depth = 0; depth < 256; ++depth) {
        const std::string_view record = metadataRecord(records, scope).value_or(std::string_view());
        const bool isNamespace = record.starts_with("!DINamespace(");
        if (!isNamespace && !record.starts_with("!DICompositeType("))
            break;
        const std::string part = unquote(metadataField(record, "name"));
        name = (part.empty() ? isNamespace ? "(anonymous namespace)" : "(anonymous)" : part) + "::" + name;
        scope = parseReference(metadataField(record, "scope"));
    }
    return name;
}

namespace {

// What the IR's debug metadata says about the unit: its records, which DIFile is the unit itself,
// and (memoised) what each location resolves to.
class UnitMetadata
{
public:
    // Reads every `!N = ...` record of ir. unitPath: the unit's source path.
    static std::expected<UnitMetadata, std::string> read(std::string_view ir, std::string_view unitPath);

    // The record !id, or a named error when the IR defines none.
    std::expected<std::string_view, std::string> record(long id) const { return metadataRecord(records, id); }

    // Whether the function whose !dbg is the DISubprogram !id is defined in the unit itself.
    std::expected<bool, std::string> isOwnFunction(long id) const
    {
        auto subprogram = subprogramInfo(id);
        if (!subprogram)
            return std::unexpected(subprogram.error());
        return (*subprogram)->own;
    }

    // Where one instruction's location !id comes from (design "Canonical form" rule 5). line: the
    // line of the innermost frame in the unit itself, so an own function inlined whole keeps its
    // own lines. callee: the name of the outermost foreign frame inlined directly into the unit's
    // code, null when the instruction is the unit's own code. site: that call site's identity.
    struct Origin {
        int line = 0;
        const std::string* callee = nullptr;
        long site = -1;
    };
    std::expected<Origin, std::string> origin(long id) const;

    bool foundUnit = false;

private:
    struct Subprogram {
        std::string name;
        bool own;
    };

    std::expected<const Subprogram*, std::string> subprogramInfo(long id) const;
    // The id of the DISubprogram that scope belongs to.
    std::expected<long, std::string> enclosingSubprogram(long scope) const;

    std::vector<std::string_view> records;
    std::string unit; // the unit's path, through normalizedPath
    mutable std::unordered_map<long, Subprogram> subprograms;
    mutable std::unordered_map<long, Origin> origins;
};

std::expected<UnitMetadata, std::string> UnitMetadata::read(std::string_view ir, std::string_view unitPath)
{
    UnitMetadata metadata;
    metadata.unit = normalizedPath(std::string(unitPath));
    auto records = readMetadataRecords(ir);
    if (!records)
        return std::unexpected(records.error());
    metadata.records = std::move(*records);
    for (std::string_view record : metadata.records)
        if (record.starts_with("!DIFile(") && normalizedPath(diFilePath(record)) == metadata.unit)
            metadata.foundUnit = true;
    return metadata;
}

std::expected<long, std::string> UnitMetadata::enclosingSubprogram(long scope) const
{
    // Scopes nest a few levels (lexical blocks inside a function); the bound stops a cycle.
    for (int depth = 0; depth < 4096; ++depth) {
        auto body = record(scope);
        if (!body)
            return std::unexpected(body.error());
        if (body->starts_with("!DISubprogram("))
            return scope;
        long parent = parseReference(metadataField(*body, "scope"));
        if (parent < 0)
            return std::unexpected("!" + std::to_string(scope) + " has no scope that leads to a DISubprogram");
        scope = parent;
    }
    return std::unexpected("scope chain of !" + std::to_string(scope) + " is cyclic");
}

std::expected<const UnitMetadata::Subprogram*, std::string> UnitMetadata::subprogramInfo(long id) const
{
    if (auto found = subprograms.find(id); found != subprograms.end())
        return &found->second;
    auto body = record(id);
    if (!body)
        return std::unexpected(body.error());
    if (!body->starts_with("!DISubprogram("))
        return std::unexpected("!" + std::to_string(id) + " is not a DISubprogram");
    auto file = scopeFile(records, id);
    if (!file)
        return std::unexpected("!" + std::to_string(id) + ": " + file.error());
    Subprogram subprogram{ unquote(metadataField(*body, "name")), normalizedPath(std::move(*file)) == unit };
    return &subprograms.emplace(id, std::move(subprogram)).first->second;
}

std::expected<UnitMetadata::Origin, std::string> UnitMetadata::origin(long id) const
{
    if (auto found = origins.find(id); found != origins.end())
        return found->second;

    // Frames run from the innermost (the instruction's own location) outwards through inlinedAt.
    struct Frame {
        int line;
        const Subprogram* subprogram;
        long inlinedAt;
    };
    std::vector<Frame> frames;
    for (long current = id; current >= 0;) {
        // Inlining nests a few calls deep; the bound stops a cycle.
        if (frames.size() > 4096)
            return std::unexpected("inlinedAt chain of !" + std::to_string(id) + " is cyclic");
        auto body = record(current);
        if (!body)
            return std::unexpected(body.error());
        if (!body->starts_with("!DILocation("))
            return std::unexpected("!" + std::to_string(current) + " is not a DILocation");
        long scope = parseReference(metadataField(*body, "scope"));
        if (scope < 0)
            return std::unexpected("!" + std::to_string(current) + " has no scope");
        auto subprogramId = enclosingSubprogram(scope);
        if (!subprogramId)
            return std::unexpected(subprogramId.error());
        auto subprogram = subprogramInfo(*subprogramId);
        if (!subprogram)
            return std::unexpected(subprogram.error());
        auto lineNumber = metadataInteger(*body, "line");
        if (!lineNumber)
            return std::unexpected("!" + std::to_string(current) + ": " + lineNumber.error());
        long next = parseReference(metadataField(*body, "inlinedAt"));
        frames.push_back(Frame{ *lineNumber, *subprogram, next });
        current = next;
    }

    Origin result;
    result.line = frames.back().line;
    for (std::size_t k = 0; k < frames.size(); ++k) {
        if (!frames[k].subprogram->own)
            continue;
        result.line = frames[k].line;
        if (k > 0) {
            result.callee = &frames[k - 1].subprogram->name;
            result.site = frames[k - 1].inlinedAt;
        }
        break;
    }
    origins.emplace(id, result);
    return result;
}

// One basic block: its label (empty for an unlabelled entry) and its instructions, each one line of
// text (a switch's cases are joined onto its line). lines: the body line each instruction starts
// on.
struct Block {
    std::string label;
    std::vector<std::string> instructions;
    std::vector<std::size_t> lines;
};

// The text with a trailing `; comment` removed. A semicolon inside a quoted string is not one.
std::string_view withoutComment(std::string_view text)
{
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '"')
            i = skipQuoted(text, i) - 1;
        else if (text[i] == ';')
            return text.substr(0, i);
    }
    return text;
}

// The label a block header line names: `7: ; preds = %2`, `entry:`, or `"quoted name":`.
std::string blockLabel(std::string_view line)
{
    if (line[0] == '"')
        return std::string(line.substr(1, skipQuoted(line, 0) - 2));
    return std::string(line.substr(0, line.find(':')));
}

// How many more '[' than ']' the text has outside quotes: positive while a switch's case list is
// still open.
int openBrackets(std::string_view text)
{
    int open = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '"')
            i = skipQuoted(text, i) - 1;
        else if (text[i] == '[')
            ++open;
        else if (text[i] == ']')
            --open;
    }
    return open;
}

// The blocks of a function body: a line that starts in the first column is a block label, an
// indented line an instruction. Comments are dropped, and so are `uselistorder` directives (the
// order of a value's uses, which the optimizer writes for the back end), and a switch's case lines
// are joined onto it. body: the lines between the `define` line and the closing brace.
std::vector<Block> bodyBlocks(std::span<const std::string_view> body)
{
    std::vector<Block> blocks;
    for (std::size_t i = 0; i < body.size(); ++i) {
        std::string_view text = withoutComment(body[i]);
        if (trim(text).empty())
            continue;
        if (text[0] != ' ' && text[0] != '\t') {
            blocks.push_back(Block{ blockLabel(text), {}, {} });
            continue;
        }
        if (trim(text).starts_with("uselistorder "))
            continue;
        if (blocks.empty())
            blocks.push_back(Block{ std::string(), {}, {} });
        blocks.back().lines.push_back(i);
        std::string instruction(trim(text));
        while (openBrackets(instruction) > 0 && i + 1 < body.size())
            instruction += " " + std::string(trim(withoutComment(body[++i])));
        blocks.back().instructions.push_back(std::move(instruction));
    }
    return blocks;
}

// The blocks a terminator passes control to in normal execution, in operand order (`label %7`,
// `label %"name"`); an `unwind label` target is left out, since only an exception reaches it.
std::vector<std::string> branchTargets(std::string_view terminator)
{
    std::vector<std::string> targets;
    for (std::size_t at = terminator.find("label %"); at != std::string_view::npos; at = terminator.find("label %", at)) {
        bool unwind = at >= 7 && terminator.substr(at - 7, 7) == "unwind ";
        at += 7;
        if (unwind)
            continue;
        if (at < terminator.size() && terminator[at] == '"') {
            targets.push_back(std::string(terminator.substr(at + 1, skipQuoted(terminator, at) - at - 2)));
            continue;
        }
        std::size_t end = at;
        while (end < terminator.size() && isNameChar(terminator[end]))
            ++end;
        targets.push_back(std::string(terminator.substr(at, end - at)));
    }
    return targets;
}

// Block indexes in the order of design "Canonical form" rule 2: a depth-first walk from the entry
// following branch targets in operand order. The layout is the compiler's choice, not the
// computation. A block the walk does not reach runs only while unwinding (the destructors of a
// cleanup pad), which is code the compiler wrote: such cleanups on `for` lines, 59 to 136 tokens
// each, outranked a real copy of a 5-line loop in a query on this repository (2026-10-21).
std::vector<std::size_t> canonicalBlockOrder(const std::vector<Block>& blocks)
{
    std::unordered_map<std::string, std::size_t> byLabel;
    for (std::size_t i = 0; i < blocks.size(); ++i)
        byLabel.emplace(blocks[i].label, i);
    std::vector<char> seen(blocks.size(), 0);
    std::vector<std::size_t> order;
    std::vector<std::size_t> stack;
    if (!blocks.empty())
        stack.push_back(0);
    while (!stack.empty()) {
        std::size_t block = stack.back();
        stack.pop_back();
        if (seen[block])
            continue;
        seen[block] = 1;
        order.push_back(block);
        if (blocks[block].instructions.empty())
            continue;
        std::vector<std::string> targets = branchTargets(blocks[block].instructions.back());
        for (auto target = targets.rbegin(); target != targets.rend(); ++target)
            if (auto found = byLabel.find(*target); found != byLabel.end())
                stack.push_back(found->second);
    }
    return order;
}

// The name after the '@' or '%' at text[at], without quotes, and the index after it.
std::string_view sigilName(std::string_view text, std::size_t at, std::size_t& after)
{
    std::size_t start = at + 1;
    if (start < text.size() && text[start] == '"') {
        after = skipQuoted(text, start);
        return text.substr(start + 1, after - start - 2);
    }
    after = start;
    while (after < text.size() && isNameChar(text[after]))
        ++after;
    return text.substr(start, after - start);
}

// Whether the '%' at text[at] starts a named type (`%"class.X"`, `%struct.X`) rather than a value.
// A quoted name is not always a type: for bitcode input clang keeps the names the optimiser gives
// values and blocks, and one made from a mangled name is quoted (`%"?f@@YAHXZ.exit"`). Counting
// every quoted name as a type gave an optimiser run on bitcode other tokens than a whole compile
// for the same instructions (fixtures, 2026-12-08).
bool isTypeName(std::string_view text, std::size_t at)
{
    std::string_view rest = text.substr(at + 1);
    if (rest.starts_with('"'))
        rest.remove_prefix(1);
    return rest.starts_with("struct.") || rest.starts_with("class.") || rest.starts_with("union.");
}

// The token of a call or invoke ("call <linkage name>", "call indirect") or empty when text is
// another instruction. The callee is the first '@' or value '%' outside parentheses after the call
// keyword; parentheses hold the function type and the arguments.
std::string callToken(std::string_view text)
{
    std::size_t at = 0;
    if (text.starts_with('%')) {
        std::size_t after;
        sigilName(text, 0, after);
        std::size_t equals = text.find(" = ", after);
        if (equals == std::string_view::npos)
            return {};
        at = equals + 3;
    }
    for (std::string_view prefix : { "tail ", "musttail ", "notail " })
        if (text.substr(at).starts_with(prefix))
            at += prefix.size();
    std::string_view rest = text.substr(at);
    if (rest.starts_with("call "))
        at += 5;
    else if (rest.starts_with("invoke "))
        at += 7;
    else
        return {};

    int depth = 0;
    for (std::size_t i = at; i < text.size(); ++i) {
        char c = text[i];
        if (c == '"')
            i = skipQuoted(text, i) - 1;
        else if (c == '(' || c == '{')
            ++depth;
        else if (c == ')' || c == '}')
            --depth;
        else if (depth == 0 && c == '@') {
            std::size_t after;
            return "call " + std::string(sigilName(text, i, after));
        } else if (depth == 0 && c == '%') {
            std::size_t after;
            sigilName(text, i, after);
            if (!isTypeName(text, i))
                return "call indirect";
            i = after - 1;
        }
    }
    return "call indirect";
}

// The index after a metadata attachment `!name !12` that starts at text[at], or at when there is
// none.
std::size_t attachmentEnd(std::string_view text, std::size_t at)
{
    std::size_t i = at;
    if (i >= text.size() || text[i] != '!')
        return at;
    ++i;
    std::size_t nameStart = i;
    while (i < text.size() && isNameChar(text[i]))
        ++i;
    if (i == nameStart || i + 2 >= text.size() || text[i] != ' ' || text[i + 1] != '!' || !isDigit(text[i + 2]))
        return at;
    i += 2;
    while (i < text.size() && isDigit(text[i]))
        ++i;
    return i;
}

// The computation one instruction performs (design "Canonical form" rule 4): opcode, flags,
// predicate and types as written; value names, labels, global names, integer constants, attribute
// groups and metadata attachments removed; a direct call keeps its callee's linkage name, which is
// an identity.
std::string instructionToken(std::string_view text)
{
    if (std::string call = callToken(text); !call.empty())
        return call;
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '"') {
            std::size_t end = skipQuoted(text, i);
            out.append(text.substr(i, end - i));
            i = end - 1;
        } else if (c == ',') {
            // `, !dbg !12`: an attachment, not part of the computation.
            std::size_t j = i + 1;
            while (j < text.size() && text[j] == ' ')
                ++j;
            std::size_t end = attachmentEnd(text, j);
            if (end > j)
                i = end - 1;
            else
                out += c;
        } else if (c == '#' && i + 1 < text.size() && isDigit(text[i + 1])) {
            while (i + 1 < text.size() && isDigit(text[i + 1]))
                ++i;
        } else if (c == '%') {
            std::size_t after;
            bool type = isTypeName(text, i);
            sigilName(text, i, after);
            out += type ? "%T" : "%v";
            i = after - 1;
        } else if (c == '@') {
            std::size_t after;
            sigilName(text, i, after);
            out += "@g";
            i = after - 1;
        } else if (isWordChar(c)) {
            std::size_t end = i;
            bool digits = true;
            for (; end < text.size() && isWordChar(text[end]); ++end)
                digits = digits && isDigit(text[end]);
            // Hex float / integer literals (`0x3FF8000000000000`, `0xH...`, `0xK...`).
            bool hexLiteral = false;
            if (!digits && end - i >= 3 && text[i] == '0' && (text[i + 1] == 'x' || text[i + 1] == 'X')) {
                std::size_t h = i + 2;
                if (h < end && (text[h] == 'H' || text[h] == 'K' || text[h] == 'L' || text[h] == 'M' || text[h] == 'R'))
                    ++h;
                hexLiteral = (h < end);
                for (; h < end; ++h)
                    if (!std::isxdigit(static_cast<unsigned char>(text[h])))
                        hexLiteral = false;
            }
            // Decimal / scientific floating-point literals (`1.500000e+00`, `3.14`).
            if (digits && end + 1 < text.size() && text[end] == '.' && isDigit(text[end + 1])) {
                end += 2;
                while (end < text.size() && isDigit(text[end]))
                    ++end;
                if (end < text.size() && (text[end] == 'e' || text[end] == 'E')) {
                    std::size_t exp = end + 1;
                    if (exp < text.size() && (text[exp] == '+' || text[exp] == '-'))
                        ++exp;
                    if (exp < text.size() && isDigit(text[exp])) {
                        end = exp + 1;
                        while (end < text.size() && isDigit(text[end]))
                            ++end;
                    }
                }
            }
            if (digits || hexLiteral) {
                if (!out.empty() && out.back() == '-')
                    out.pop_back();
                out += 'N';
            } else
                out.append(text.substr(i, end - i));
            i = end - 1;
        } else if (c == ' ' || c == '\t') {
            if (!out.empty() && out.back() != ' ')
                out += ' ';
        } else
            out += c;
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

// N of the last `!dbg !N` in an instruction, -1 when it has none.
long debugLocation(std::string_view instruction)
{
    std::size_t at = instruction.rfind("!dbg !");
    return at == std::string_view::npos ? -1 : parseReference(instruction.substr(at + 5));
}

// The canonical tokens of one function body (rules 2 to 5).
std::expected<std::vector<IrToken>, std::string> canonicalTokens(const UnitMetadata& metadata, const std::vector<Block>& blocks)
{
    std::vector<IrToken> tokens;
    long lastSite = -1;
    for (std::size_t index : canonicalBlockOrder(blocks)) {
        for (const std::string& instruction : blocks[index].instructions) {
            // Rule 3: stack-slot liveness markers are layout, not computation.
            if (instruction.find("@llvm.lifetime.") != std::string::npos)
                continue;
            long location = debugLocation(instruction);
            if (location < 0) {
                lastSite = -1;
                tokens.push_back(IrToken{ instructionToken(instruction), 0 });
                continue;
            }
            auto origin = metadata.origin(location);
            if (!origin)
                return std::unexpected(origin.error());
            // Rule 5: code inlined from another file is one token per call site.
            if (origin->callee != nullptr) {
                if (origin->site != lastSite)
                    tokens.push_back(IrToken{ "inl " + *origin->callee, origin->line });
                lastSite = origin->site;
                continue;
            }
            lastSite = -1;
            tokens.push_back(IrToken{ instructionToken(instruction), origin->line });
        }
    }
    return tokens;
}

} // namespace

std::string lexicallyNormal(std::string_view path)
{
    std::u8string text = pathFromUtf8(path).lexically_normal().generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

std::string longPath(std::string path)
{
#ifdef _WIN32
    if (path.find('~') == std::string::npos)
        return path;
    std::wstring wide = utf8ToUtf16(path);
    std::ranges::replace(wide, L'/', L'\\');
    // GetLongPathNameW fails on a path that does not exist: it is cut at each separator from the
    // end until what is left exists, or has no `~` left to expand.
    for (std::size_t end = wide.size(); end != std::wstring::npos && wide.find(L'~') < end; end = wide.find_last_of(L'\\', end - 1)) {
        const wchar_t cut = wide[end]; // the terminator when end is the size
        wide[end] = L'\0';
        std::wstring expanded(GetLongPathNameW(wide.c_str(), nullptr, 0), L'\0');
        const DWORD length = expanded.empty() ? 0 : GetLongPathNameW(wide.c_str(), expanded.data(), static_cast<DWORD>(expanded.size()));
        wide[end] = cut;
        if (length != 0 && length < expanded.size()) {
            expanded.resize(length);
            expanded.append(wide, end);
            return slashes(utf16ToUtf8(expanded));
        }
    }
#endif
    return path;
}

// --- Command lines and response files, as clang 23.1.1 splits and reads them ---

namespace {

bool isCommandLineSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool isWindowsSpace(char c)
{
    return isCommandLineSpace(c) || c == '\0';
}

// llvm's `parseBackslash`: the run of backslashes at text[i] and the double quote after it, if any.
// Before a double quote, each pair is one backslash, and an odd one out makes the quote literal;
// elsewhere every backslash is literal. Returns the index of the run's last character consumed.
std::size_t windowsBackslashes(std::string_view text, std::size_t i, std::string& token)
{
    std::size_t count = 0;
    do {
        ++i;
        ++count;
    } while (i != text.size() && text[i] == '\\');
    if (i != text.size() && text[i] == '"') {
        token.append(count / 2, '\\');
        if (count % 2 == 0)
            return i - 1;
        token.push_back('"');
        return i;
    }
    token.append(count, '\\');
    return i - 1;
}

} // namespace

std::vector<std::string> tokenizeGnuCommandLine(std::string_view text)
{
    std::vector<std::string> tokens;
    std::string token;
    bool inToken = false;
    for (std::size_t i = 0, end = text.size(); i != end; ++i) {
        if (!inToken) {
            while (i != end && isCommandLineSpace(text[i]))
                ++i;
            if (i == end)
                break;
            inToken = true;
        }
        const char c = text[i];
        if (i + 1 < end && c == '\\') {
            token.push_back(text[++i]);
            continue;
        }
        if (c == '"' || c == '\'') {
            ++i;
            while (i != end && text[i] != c) {
                if (text[i] == '\\' && i + 1 != end)
                    ++i;
                token.push_back(text[i]);
                ++i;
            }
            if (i == end)
                break;
            continue;
        }
        if (isCommandLineSpace(c)) {
            tokens.push_back(std::move(token));
            token.clear();
            inToken = false;
            continue;
        }
        token.push_back(c);
    }
    if (inToken)
        tokens.push_back(std::move(token));
    return tokens;
}

std::vector<std::string> tokenizeWindowsCommandLine(std::string_view text)
{
    std::vector<std::string> tokens;
    std::string token;
    enum class State { between,
                       unquoted,
                       quoted } state = State::between;
    for (std::size_t i = 0, end = text.size(); i < end; ++i) {
        switch (state) {
        case State::between: {
            while (i < end && isWindowsSpace(text[i]))
                ++i;
            if (i >= end)
                break;
            const std::size_t start = i;
            while (i < end && !isWindowsSpace(text[i]) && text[i] != '\\' && text[i] != '"')
                ++i;
            token.append(text.substr(start, i - start));
            if (i >= end || isWindowsSpace(text[i])) {
                tokens.push_back(std::move(token));
                token.clear();
            } else if (text[i] == '"') {
                state = State::quoted;
            } else {
                i = windowsBackslashes(text, i, token);
                state = State::unquoted;
            }
            break;
        }
        case State::unquoted:
            if (isWindowsSpace(text[i])) {
                tokens.push_back(std::move(token));
                token.clear();
                state = State::between;
            } else if (text[i] == '"') {
                state = State::quoted;
            } else if (text[i] == '\\') {
                i = windowsBackslashes(text, i, token);
            } else {
                token.push_back(text[i]);
            }
            break;
        case State::quoted:
            if (text[i] == '"') {
                if (i < end - 1 && text[i + 1] == '"') {
                    token.push_back('"');
                    ++i;
                } else {
                    state = State::unquoted;
                }
            } else if (text[i] == '\\') {
                i = windowsBackslashes(text, i, token);
            } else {
                token.push_back(text[i]);
            }
            break;
        }
    }
    if (state != State::between)
        tokens.push_back(std::move(token));
    return tokens;
}

std::vector<std::string> tokenizeToolingGnuCommand(std::string_view text)
{
    // A port of the parser's methods, each true while there is more text: `at` is the character
    // read, and the parser starts before the first.
    std::vector<std::string> tokens;
    std::size_t at = std::string_view::npos;
    auto next = [&] { return ++at != text.size(); };
    auto skipEscape = [&] { return text[at] != '\\' || next(); };
    auto doubleQuoted = [&](std::string& token) {
        if (!next())
            return false;
        while (text[at] != '"') {
            if (!skipEscape())
                return false;
            token.push_back(text[at]);
            if (!next())
                return false;
        }
        return next();
    };
    auto singleQuoted = [&](std::string& token) {
        if (!next())
            return false;
        while (text[at] != '\'') {
            token.push_back(text[at]);
            if (!next())
                return false;
        }
        return next();
    };
    auto unquoted = [&](std::string& token) {
        do {
            if (!skipEscape())
                return false;
            token.push_back(text[at]);
            if (!next())
                return false;
        } while (text[at] != ' ' && text[at] != '"' && text[at] != '\'');
        return true;
    };
    auto argument = [&](std::string& token) {
        do {
            const bool more = text[at] == '"' ? doubleQuoted(token) : text[at] == '\'' ? singleQuoted(token)
                                                                                       : unquoted(token);
            if (!more)
                return false;
        } while (text[at] != ' ');
        return true;
    };
    auto nextNonSpace = [&] {
        do {
            if (!next())
                return false;
        } while (text[at] == ' ');
        return true;
    };
    for (bool more = true; more && nextNonSpace();) {
        std::string token;
        more = argument(token);
        tokens.push_back(std::move(token));
    }
    return tokens;
}

std::vector<std::string> tokenizeDatabaseCommand(std::string_view command)
{
#ifdef _WIN32
    return tokenizeWindowsCommandLine(command);
#else
    return tokenizeToolingGnuCommand(command);
#endif
}

namespace {

// The problem of an argument holding a NUL: clang reads each as a C string and ends it there, while
// forge would check the whole of it.
std::expected<void, std::string> checkNoNul(std::span<const std::string> arguments)
{
    for (const std::string& argument : arguments)
        if (const std::size_t nul = argument.find('\0'); nul != std::string::npos)
            return std::unexpected("argument holding a NUL character is not passed: clang would end it at the NUL, after " + argument.substr(0, nul));
    return {};
}

// Whether a response file's name is absolute as llvm's `sys::path::is_absolute` takes it on this
// host, which clang asks before it puts a relative one under the working directory with
// `sys::path::append`: on Windows a root name and a root directory both (`C:\x`, `\\host\share\x`),
// so that `/x.rsp` and `C:x.rsp` are put under it; elsewhere a leading `/`.
bool responseFileNameIsAbsolute(std::string_view name)
{
#ifdef _WIN32
    auto separator = [](char c) { return c == '/' || c == '\\'; };
    if (name.size() > 2 && std::isalpha(static_cast<unsigned char>(name[0])) && name[1] == ':')
        return separator(name[2]);
    if (name.size() > 2 && separator(name[0]) && separator(name[1]) && !separator(name[2]))
        return name.find_first_of("/\\", 2) != std::string_view::npos;
    return false;
#else
    return name.starts_with('/');
#endif
}

} // namespace

std::expected<std::vector<std::string>, std::string> expandResponseFiles(const CompileCommand& command, ResponseFileRule rule)
{
    std::vector<std::string> arguments = command.arguments;
    if (auto clean = checkNoNul(arguments); !clean)
        return std::unexpected(clean.error());
    if (std::ranges::none_of(arguments, [](std::string_view argument) { return argument.starts_with('@'); }))
        return arguments;
    bool windows = false;
#ifdef _WIN32
    windows = rule == ResponseFileRule::tooling;
#endif
    bool clMode = false;
    if (rule == ResponseFileRule::driver) {
        // clang's `expandResponseFiles`: clang-cl's mode (its name, or the last --driver-mode= on
        // the command line as written) reads them as Windows does, and --rsp-quoting= overrides it.
        std::string_view mode;
        enum class Quoting { unset,
                             posix,
                             windows } quoting = Quoting::unset;
        for (std::size_t i = 1; i < arguments.size(); ++i) {
            const std::string_view argument = arguments[i];
            if (argument.starts_with("--driver-mode="))
                mode = argument.substr(14);
            else if (argument == "--rsp-quoting=posix")
                quoting = Quoting::posix;
            else if (argument == "--rsp-quoting=windows")
                quoting = Quoting::windows;
        }
        clMode = mode.empty() ? isClStyle(command) : mode == "cl";
        windows = quoting == Quoting::windows || (quoting == Quoting::unset && clMode);
    }
    // llvm's `ExpansionContext::expandResponseFiles`: each file's arguments replace it in place and
    // are read in turn, so a nested file is expanded too. clang sets no `RelativeNames`, so a
    // nested relative name is under the working directory, as a top-level one is, not under the
    // file that names it (measured, `-###`). llvm bounds the nesting by refusing a file already
    // being expanded (`recursive expansion of`), not by a depth: without a cycle, the files bound
    // it.
    struct Open {
        std::filesystem::path file;
        std::size_t end;
    };
    std::vector<Open> open;
    for (std::size_t i = 0; i < arguments.size();) {
        while (!open.empty() && i == open.back().end)
            open.pop_back();
        if (!arguments[i].starts_with('@')) {
            ++i;
            continue;
        }
        const std::string name = arguments[i].substr(1);
        const std::filesystem::path file = pathFromUtf8(responseFileNameIsAbsolute(name) ? name : joinPath(command.directory, name));
        std::error_code error;
        if (!std::filesystem::exists(file, error))
            return std::unexpected("response file " + name + " does not exist, so clang would take @" + name + " as a file to compile");
        for (const Open& outer : open) {
            const bool same = std::filesystem::equivalent(file, outer.file, error);
            if (error)
                return std::unexpected("response file " + name + ": " + error.message());
            if (same)
                return std::unexpected("response file " + name + " is already being expanded, from " + pathToUtf8(outer.file) + ": clang refuses its recursive expansion");
        }
        auto text = readFile(pathToUtf8(file));
        if (!text)
            return std::unexpected("response file " + name + ": " + text.error());
        std::string_view read = *text;
        if (read.starts_with("\xFF\xFE") || read.starts_with("\xFE\xFF"))
            return std::unexpected("response file " + name + " is UTF-16; forge reads response files in UTF-8");
        if (read.starts_with("\xEF\xBB\xBF"))
            read.remove_prefix(3);
        std::vector<std::string> expanded = windows ? tokenizeWindowsCommandLine(read) : tokenizeGnuCommandLine(read);
        if (auto clean = checkNoNul(expanded); !clean)
            return std::unexpected("response file " + name + ": " + clean.error());
        // clang-cl ends /link's arguments at the end of the response file's line, by either split
        // (measured, `-###`; clang marks the ends of lines in clang-cl's mode alone, `MarkEOLs`): a
        // list of arguments has no lines to end them at.
        if (clMode)
            for (const std::string& argument : expanded)
                if (argument.starts_with("/link") || argument.starts_with("-link"))
                    return std::unexpected("response file " + name + " holds " + argument + ", which clang-cl ends at the end of its line: forge cannot pass it as clang reads it");
        for (Open& outer : open)
            outer.end += expanded.size() - 1;
        open.push_back({ file, i + expanded.size() });
        arguments.erase(arguments.begin() + static_cast<std::ptrdiff_t>(i));
        arguments.insert(arguments.begin() + static_cast<std::ptrdiff_t>(i), std::make_move_iterator(expanded.begin()), std::make_move_iterator(expanded.end()));
    }
    return arguments;
}

std::expected<std::vector<CompileCommand>, std::string> parseCompileCommands(std::string_view json, std::string_view databaseDirectory)
{
    auto root = parseJson(json);
    if (!root)
        return std::unexpected("compile_commands.json is not valid JSON");
    if (!root->isArray())
        return std::unexpected("compile_commands.json is not a JSON array");
    std::vector<CompileCommand> commands;
    for (std::size_t i = 0; i < root->arrVal.size(); ++i) {
        const JsonValue& entry = root->arrVal[i];
        std::string where = "compile_commands.json entry " + std::to_string(i);
        if (!entry.isObject())
            return std::unexpected(where + " is not an object");
        const JsonValue* file = entry.get("file");
        if (file == nullptr || !file->isString())
            return std::unexpected(where + " has no \"file\" string");
        where += " (" + file->strVal + ")";
        const JsonValue* directory = entry.get("directory");
        if (directory == nullptr || !directory->isString())
            return std::unexpected(where + " has no \"directory\" string");
        // The JSON compilation database format does not say what a relative "directory" is relative
        // to; the database file's directory is the one place the file itself fixes. clang-tidy
        // 23.1.1 matched no file to such an entry, run from that directory or below it with -p
        // relative or absolute, and skipped the unit (2026-12-08).
        std::string workingDirectory = directory->strVal;
        if (!isAbsolutePath(workingDirectory)) {
            workingDirectory = lexicallyNormal(joinPath(databaseDirectory, workingDirectory));
            if (workingDirectory.size() > 1 && workingDirectory.ends_with('/') && !workingDirectory.ends_with(":/"))
                workingDirectory.pop_back(); // "." normalizes to a trailing separator
        }
        CompileCommand command{ std::move(workingDirectory), file->strVal, {} };
        const JsonValue* arguments = entry.get("arguments");
        if (arguments != nullptr) {
            if (!arguments->isArray() || arguments->arrVal.empty())
                return std::unexpected(where + " has \"arguments\" that is not a non-empty array");
            for (const JsonValue& argument : arguments->arrVal) {
                if (!argument.isString())
                    return std::unexpected(where + " has an \"arguments\" element that is not a string");
                command.arguments.push_back(argument.strVal);
            }
        } else if (const JsonValue* cmd = entry.get("command"); cmd != nullptr) {
            if (!cmd->isString())
                return std::unexpected(where + " has \"command\" that is not a string");
            command.arguments = tokenizeDatabaseCommand(cmd->strVal);
            if (command.arguments.empty())
                return std::unexpected(where + " has an empty \"command\" string");
        } else {
            return std::unexpected(where + " has neither \"arguments\" nor \"command\"");
        }
        commands.push_back(std::move(command));
    }
    return commands;
}

std::expected<std::vector<std::string>, std::string> irArguments(const CompileCommand& command, bool inlined, std::string_view irPath,
                                                                 std::string_view depPath, IrStage stage, std::string_view bitcodePath)
{
    // Vectorisation and unrolling copy one loop into several (a vector body, a scalar remainder,
    // unrolled bodies): the optimiser's choice of code size, not the computation. With them on, a
    // 3-line loop that turns '\\' into '/' was 270 tokens and the top group of this repository; the
    // vector and remainder copies of one loop also matched each other (2026-10-21).
    std::vector<std::string> extra{ "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops" };
    if (stage == IrStage::Optimise) {
        // The bitcode holds what the command's flags decided (language, macros, includes, target),
        // so none is repeated, and no configuration file may add one.
        const bool clStyle = isClStyle(command);
        extra.push_back("-gline-tables-only");
        if (!inlined)
            extra.insert(extra.end(), { "-mllvm", "-force-attribute=noinline" });
        const std::array<std::string, 1> level{ clStyle ? "/O2" : "-O2" };
        return irStageArguments(level, clStyle, false, extra, bitcodePath, irPath);
    }
    if (stage == IrStage::FrontEnd)
        extra.insert(extra.end(), { "-Xclang", "-disable-llvm-passes" });
    else if (!inlined)
        extra.push_back("-fno-inline");
    const UnitOutput output = stage == IrStage::FrontEnd ? UnitOutput::bitcode : UnitOutput::textIr;
    return unitCompileArguments(command, output, UnitFlags::analysisAtO2, extra, irPath, depPath);
}

namespace {

// The driver findPinnedClang searches for to compile command.
std::string pinnedClangName(const CompileCommand& command)
{
    return isClStyle(command) ? "clang-cl" : command.file.ends_with(".c") ? "clang"
                                                                          : "clang++";
}

} // namespace

std::expected<std::string, std::string> findPinnedClang(const CompileCommand& command)
{
    const std::string tool = pinnedClangName(command);
    auto driver = selectTool(tool, findToolCandidates(tool));
#ifdef _WIN32
    // The pinned Windows archive ships clang.exe but not the clang++.exe alias.
    // With -S and no link step, clang selects C++ from the input extension or the database's -x
    // flag.
    if (!driver && tool == "clang++")
        return selectTool("clang", findToolCandidates("clang"));
#endif
    return driver;
}

std::expected<std::string, std::string> PinnedClangs::find(const CompileCommand& command)
{
    std::string name = pinnedClangName(command);
    if (auto known = found.find(name); known != found.end())
        return known->second;
    auto driver = findPinnedClang(command);
    if (driver)
        found.emplace(std::move(name), *driver);
    return driver;
}

namespace {

// Creates cacheRoot's build/similar, the directory of every similar cache, holding a .gitignore of
// "*" so that nothing in it shows in `git status` of a repository that does not ignore build/.
// cacheRoot: the repository root.
std::expected<void, std::string> makeSimilarCacheDirectory(std::string_view cacheRoot)
{
    const std::string dir = joinPath(cacheRoot, "build/similar");
    std::error_code ec;
    std::filesystem::create_directories(pathFromUtf8(dir), ec);
    if (ec)
        return std::unexpected("cannot create " + dir + ": " + ec.message());
    // Compile workers get here in parallel, and two atomic replacements of one file at once fail.
    static std::mutex writing;
    std::lock_guard<std::mutex> lock(writing);
    const std::string ignore = joinPath(dir, ".gitignore");
    if (std::filesystem::exists(pathFromUtf8(ignore), ec))
        return {};
    return writeFileAtomically(ignore, "*\n");
}

std::string cacheSlotPrefix(const CompileCommand& command, bool inlined, std::string_view cacheRoot)
{
    std::error_code ec;
    std::filesystem::path dir = pathFromUtf8(joinPath(cacheRoot, "build/similar"));
    std::filesystem::path absDir = std::filesystem::absolute(dir, ec);
    std::string base = ec ? pathToUtf8(dir) : pathToUtf8(absDir);
    // The arguments give each database entry of one source its own files: keyed by the source
    // alone, two entries compiled at once wrote the same .ll and .d (a database listing sources
    // twice, 2026-12-08: "clang wrote no IR", "permission denied").
    Hasher hasher;
    hasher.add(command.directory);
    hasher.add(command.file);
    for (const std::string& argument : command.arguments)
        hasher.add(argument);
    hasher.add(std::string_view(inlined ? "inlined" : "separate"));
    return joinPath(base, hasher.hex());
}

void appendU32(std::string& out, std::uint32_t v)
{
    char buf[4];
    buf[0] = static_cast<char>(v & 0xffu);
    buf[1] = static_cast<char>((v >> 8) & 0xffu);
    buf[2] = static_cast<char>((v >> 16) & 0xffu);
    buf[3] = static_cast<char>((v >> 24) & 0xffu);
    out.append(buf, 4);
}

bool readU32(std::string_view data, std::size_t& pos, std::uint32_t& out)
{
    if (pos + 4 > data.size())
        return false;
    auto b = [&](std::size_t k) { return static_cast<std::uint32_t>(static_cast<unsigned char>(data[pos + k])); };
    out = b(0) | (b(1) << 8) | (b(2) << 16) | (b(3) << 24);
    pos += 4;
    return true;
}

bool writeTokenCache(std::string_view tokPath, const std::vector<IrFunction>& functions)
{
    std::unordered_map<std::string_view, std::uint32_t> stringIds;
    std::vector<std::string_view> strings;
    for (const IrFunction& fn : functions) {
        for (const IrToken& tok : fn.tokens) {
            if (auto [it, inserted] = stringIds.try_emplace(tok.text, static_cast<std::uint32_t>(strings.size())); inserted)
                strings.push_back(tok.text);
        }
    }
    std::string bytes;
    bytes.reserve(strings.size() * 24 + functions.size() * 64);
    bytes.append("FSTK", 4);
    appendU32(bytes, similarTokenFormatVersion);
    appendU32(bytes, static_cast<std::uint32_t>(strings.size()));
    appendU32(bytes, static_cast<std::uint32_t>(functions.size()));
    for (std::string_view s : strings) {
        appendU32(bytes, static_cast<std::uint32_t>(s.size()));
        bytes.append(s);
    }
    for (const IrFunction& fn : functions) {
        appendU32(bytes, static_cast<std::uint32_t>(fn.name.size()));
        bytes.append(fn.name);
        appendU32(bytes, static_cast<std::uint32_t>(fn.tokens.size()));
        for (const IrToken& tok : fn.tokens) {
            appendU32(bytes, stringIds.at(tok.text));
            appendU32(bytes, static_cast<std::uint32_t>(static_cast<std::int32_t>(tok.line)));
        }
    }
    std::ofstream file(pathFromUtf8(tokPath), std::ios::binary);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();
    return static_cast<bool>(file);
}

std::optional<std::vector<IrFunction>> readTokenCache(std::string_view tokPath)
{
    auto raw = readFile(tokPath);
    if (!raw || raw->size() < 16 || std::string_view(*raw).substr(0, 4) != "FSTK")
        return std::nullopt;
    std::size_t pos = 4;
    std::uint32_t version = 0, stringCount = 0, funcCount = 0;
    if (!readU32(*raw, pos, version) || version != similarTokenFormatVersion ||
        !readU32(*raw, pos, stringCount) || !readU32(*raw, pos, funcCount))
        return std::nullopt;
    if (stringCount > (1u << 24) || funcCount > (1u << 22))
        return std::nullopt;
    std::vector<std::string> strings;
    strings.reserve(stringCount);
    for (std::uint32_t i = 0; i < stringCount; ++i) {
        std::uint32_t len = 0;
        if (!readU32(*raw, pos, len) || pos + len > raw->size())
            return std::nullopt;
        strings.emplace_back(raw->data() + pos, len);
        pos += len;
    }
    std::vector<IrFunction> functions;
    functions.reserve(funcCount);
    for (std::uint32_t i = 0; i < funcCount; ++i) {
        std::uint32_t nameLen = 0, tokCount = 0;
        if (!readU32(*raw, pos, nameLen) || pos + nameLen > raw->size())
            return std::nullopt;
        IrFunction fn;
        fn.name.assign(raw->data() + pos, nameLen);
        pos += nameLen;
        if (!readU32(*raw, pos, tokCount) || tokCount > (1u << 24) || pos + static_cast<std::size_t>(tokCount) * 8 > raw->size())
            return std::nullopt;
        fn.tokens.reserve(tokCount);
        for (std::uint32_t t = 0; t < tokCount; ++t) {
            std::uint32_t id = 0, lineBits = 0;
            if (!readU32(*raw, pos, id) || !readU32(*raw, pos, lineBits) || id >= strings.size())
                return std::nullopt;
            fn.tokens.push_back(IrToken{ strings[id], static_cast<int>(static_cast<std::int32_t>(lineBits)) });
        }
        functions.push_back(std::move(fn));
    }
    if (pos != raw->size())
        return std::nullopt;
    return functions;
}

} // namespace

std::expected<void, std::string> runClang(std::string_view clang, const std::vector<std::string>& arguments, const CompileCommand& unit)
{
    auto compiled = runProcess(clang, arguments, "", unit.directory);
    if (!compiled)
        return std::unexpected(compiled.error());
    if (compiled->exitCode != 0) {
        std::string line = firstErrorLine(compiled->err);
        return std::unexpected(unit.file + ": " + (line.empty() ? "clang exited with code " + std::to_string(compiled->exitCode) : line));
    }
    return {};
}

namespace {

// One -### listing: its jobs, the program of the first that is not clang's own -cc1 or -cc1as
// (empty when there is none), and whether one compiles CUDA or HIP device code.
struct JobListing {
    std::size_t jobs = 0;
    std::string foreign;
    bool cudaDevice = false;
};

// clang's -### listing of arguments run in directory, or the named error of a run that failed.
std::expected<JobListing, std::string> listClangJobs(std::string_view clang, std::span<const std::string> arguments, std::string_view directory)
{
    std::vector<std::string> asked{ "-###" };
    asked.insert(asked.end(), arguments.begin(), arguments.end());
    auto listed = runProcess(clang, asked, "", directory);
    if (!listed)
        return std::unexpected(listed.error());
    if (listed->exitCode != 0) {
        const std::string line = firstErrorLine(listed->err);
        return std::unexpected(line.empty() ? "clang -### failed and named no error" : line);
    }
    // -### prints each job on a line of its own, each argument in double quotes, with a backslash
    // before each `"`, `\` and `$` in it (llvm's `printArg`).
    auto quoted = [](std::string_view line, std::size_t& at) {
        std::string argument;
        at = line.find('"', at);
        if (at == std::string_view::npos)
            return argument;
        for (++at; at < line.size() && line[at] != '"'; ++at) {
            if (line[at] == '\\' && at + 1 < line.size())
                ++at;
            argument.push_back(line[at]);
        }
        ++at;
        return argument;
    };
    JobListing listing;
    std::error_code error;
    for (std::string_view rest = listed->err; !rest.empty();) {
        const std::size_t newline = rest.find('\n');
        const std::string_view line = rest.substr(0, newline);
        rest.remove_prefix(newline == std::string_view::npos ? rest.size() : newline + 1);
        if (!line.starts_with(" \""))
            continue;
        std::size_t at = 0;
        const std::string program = quoted(line, at);
        const std::string tool = quoted(line, at);
        ++listing.jobs;
        if (listing.foreign.empty() && (!std::filesystem::equivalent(pathFromUtf8(program), pathFromUtf8(clang), error) || (tool != "-cc1" && tool != "-cc1as")))
            listing.foreign = program;
        // clang's -cc1 of CUDA or HIP device code has -fcuda-is-device, and so has OpenMP's of an
        // nvptx target, with -fopenmp-is-target-device (`-###`, clang 23.1.1).
        bool cudaDevice = false, openMpDevice = false;
        for (std::string argument = quoted(line, at); at != std::string_view::npos; argument = quoted(line, at)) {
            cudaDevice = cudaDevice || argument == "-fcuda-is-device";
            openMpDevice = openMpDevice || argument == "-fopenmp-is-target-device";
        }
        listing.cudaDevice = listing.cudaDevice || (cudaDevice && !openMpDevice);
    }
    return listing;
}

// The refusal of a compile whose listing runs program, of CUDA or HIP device code when cudaDevice.
std::string jobRefusal(std::string_view program, bool cudaDevice)
{
    const std::string name = pathToUtf8(pathFromUtf8(program).stem());
    if (cudaDevice && (name == "ptxas" || name == "fatbinary"))
        return "clang would run " + std::string(program) +
               " for it: CUDA's ptxas and fatbinary are outside the pinned LLVM, and forge compiles a CUDA unit only to IR of its host code";
    return "clang would run " + std::string(program) + " for it, a program other than its own compiler, which forge does not run";
}

// Whether the last of the command's own arguments, before forgeStart, takes a value and so would
// take forge's next one: clang, given them alone, says its value is missing (its own parser; no
// table of clang's options).
bool takesForgesArgument(std::string_view clang, std::span<const std::string> arguments, std::size_t forgeStart, std::string_view directory)
{
    if (forgeStart == 0 || forgeStart > arguments.size())
        return false;
    std::vector<std::string> asked{ "-###" };
    asked.insert(asked.end(), arguments.begin(), arguments.begin() + static_cast<std::ptrdiff_t>(forgeStart));
    auto listed = runProcess(clang, asked, "", directory);
    return listed && listed->err.find("argument to '" + arguments[forgeStart - 1] + "' is missing") != std::string::npos;
}

// A key's verdict: the flag accepted arguments get (empty for none), or the refusal.
struct JobVerdict {
    std::string flag;
    std::string error;
};

// The verdict on arguments, which compile to kind in directory with clang (clang-cl's spellings
// when cl), forge's own arguments from forgeStart; or the named error of a listing of them as built
// that failed, which is the unit's and not a verdict.
std::expected<JobVerdict, std::string> decideJobs(std::string_view clang, std::span<const std::string> arguments, std::size_t forgeStart, bool cl,
                                                  std::string_view directory, UnitOutput kind)
{
    auto given = listClangJobs(clang, arguments, directory);
    // A command whose last argument takes a value pairs it with forge's first: `-I -c` leaves no
    // -c, and clang links, so the listing names a linker or fails.
    if ((!given || !given->foreign.empty()) && takesForgesArgument(clang, arguments, forgeStart, directory))
        return JobVerdict{ {}, arguments[forgeStart - 1] + ", the command's last argument, takes a value: clang would take forge's " + arguments[forgeStart] + " as it, so forge cannot pass the command" };
    if (!given)
        return std::unexpected(given.error());
    // A compile has at least one job; none listed means the listing was not read, not that it is
    // clean.
    if (given->jobs == 0)
        return JobVerdict{ {}, "clang -### listed no job for it" };
    if (given->foreign.empty())
        return JobVerdict{};
    // An IR compile lists no assembler, whatever the target and -fno-integrated-as (xcore's, a
    // Linux target's: `everyCompileRunsOnlyClangsOwnCompiler`), and an object of CUDA or HIP code
    // needs ptxas or the bundlers whatever forge adds.
    std::string_view flag;
    if (kind == UnitOutput::object)
        flag = cl ? "/clang:-fintegrated-as" : "-fintegrated-as";
    else if (given->cudaDevice)
        flag = cl ? "/clang:--cuda-host-only" : "--cuda-host-only";
    if (!flag.empty()) {
        std::vector<std::string> tried(arguments.begin(), arguments.end());
        tried.insert(tried.begin() + static_cast<std::ptrdiff_t>(forgeStart), std::string(flag));
        // A listing the flag makes fail (unused, so an error under the unit's -Werror) leaves the
        // plan as built.
        if (auto listing = listClangJobs(clang, tried, directory); listing && listing->jobs != 0 && listing->foreign.empty())
            return JobVerdict{ std::string(flag), {} };
    }
    return JobVerdict{ {}, jobRefusal(given->foreign, given->cudaDevice) };
}

// Where forge's own arguments start in the arguments it built (cl: in clang-cl's spellings): its
// first -c, -S, -E or -fsyntax-only, of which `stripCompileOutputArgs` leaves the unit's arguments
// none; the end when there is none.
std::size_t forgeArgumentsStart(std::span<const std::string> arguments, bool cl)
{
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string_view argument = arguments[i];
        if (cl ? argument == "/c" || argument == "/clang:-S" || argument == "/E" || argument == "/Zs"
               : argument == "-c" || argument == "-S" || argument == "-E" || argument == "-fsyntax-only")
            return i;
    }
    return arguments.size();
}

// Whether clang reads arguments, run as unit's driver, in clang-cl's mode: by the last
// --driver-mode= among them, as clang's `ParseDriverMode` reads the expanded command, else by the
// command's name.
bool readsAsClangCl(std::span<const std::string> arguments, const CompileCommand& unit)
{
    std::string_view mode;
    for (const std::string& argument : arguments)
        if (argument.starts_with("--driver-mode="))
            mode = std::string_view(argument).substr(14);
    return mode.empty() ? isClStyle(unit) : mode == "cl";
}

// The values of one unit that stand for any other in its key: its file, named as `namesFile` names
// it under directory, and its paths, which forge writes as they are.
struct UnitValues {
    std::string_view file, directory;
    std::span<const std::string_view> paths;
};

// What argument i of a key stands for: its unit's file (0) or path (k, for paths[k - 1]) and the
// length of what precedes that, or npos when it stands for itself. Only forge's own arguments, from
// forgeStart, stand for another: where forge puts the file, after its own arguments or the
// command's "--", clang reads nothing but an input, and its paths are the values of its own
// options. A value clang could read as an option or a response file stands for itself.
struct KeyPart {
    std::size_t value = std::string_view::npos;
    std::size_t prefix = 0;
};

KeyPart keyPart(std::string_view argument, std::size_t i, std::size_t forgeStart, const UnitValues& values, bool cl)
{
    if (i < forgeStart)
        return {};
    for (std::size_t k = 0; k <= values.paths.size(); ++k) {
        std::size_t prefix = 0;
        if (k == 0) {
            if (!namesFile(argument, values.file, values.directory))
                continue;
        } else {
            const std::string_view path = values.paths[k - 1];
            if (path.empty() || !argument.ends_with(path))
                continue;
            prefix = argument.size() - path.size();
        }
        const std::string_view value = argument.substr(prefix);
        if (value.starts_with('-') || value.starts_with('@') || (cl && value.starts_with('/')))
            continue;
        return { k, prefix };
    }
    return {};
}

// The extension of path's file name, with its dot; empty when it has none.
std::string_view extensionOf(std::string_view path)
{
    const std::size_t slash = path.find_last_of("/\\");
    const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const std::size_t dot = name.rfind('.');
    return dot == std::string_view::npos ? std::string_view() : name.substr(dot);
}

// FNV-1a, 64-bit (Fowler, Noll and Vo's offset basis and prime), over each part and a separator
// after it: the bucket of a key, never its identity.
struct KeyHash {
    std::uint64_t value = 14695981039346656037ull;
    void add(std::string_view bytes)
    {
        for (const char c : bytes) {
            value ^= static_cast<unsigned char>(c);
            value *= 1099511628211ull;
        }
        value ^= 0x100;
        value *= 1099511628211ull;
    }
};

} // namespace

// One key and its verdict once a listing has given one.
struct ClangJobPlans::Plan {
    std::string clang, directory;
    UnitOutput kind = UnitOutput::object;
    bool cl = false;
    std::vector<std::string> arguments; // the first unit's, as built
    std::string file;
    std::vector<std::string> paths;
    std::vector<std::string_view> pathViews; // into paths
    std::size_t forgeStart = 0;
    std::mutex deciding; // held while the key's listings run, so that one key is listed once
    bool decided = false;
    JobVerdict verdict;
};

ClangJobPlans::ClangJobPlans(bool oneBucket) : oneBucket(oneBucket) {}

ClangJobPlans::~ClangJobPlans() = default;

std::expected<void, std::string> ClangJobPlans::check(std::string_view clang, std::vector<std::string>& arguments, const CompileCommand& unit, UnitOutput kind,
                                                      std::span<const std::string_view> unitPaths)
{
    // forge spells its own arguments by the command's name; clang reads them by its mode.
    const bool cl = readsAsClangCl(arguments, unit);
    const std::size_t forgeStart = forgeArgumentsStart(arguments, isClStyle(unit));
    const UnitValues values{ unit.file, unit.directory, unitPaths };
    const std::size_t count = arguments.size();
    KeyHash hash;
    if (!oneBucket) {
        hash.add(clang);
        hash.add(unit.directory);
        hash.add(kind == UnitOutput::object ? "o" : kind == UnitOutput::textIr ? "s"
                                                : kind == UnitOutput::bitcode  ? "b"
                                                                               : "n");
        for (std::size_t i = 0; i < count; ++i) {
            const std::string_view argument = arguments[i];
            const KeyPart part = keyPart(argument, i, forgeStart, values, cl);
            if (part.value == std::string_view::npos) {
                hash.add(argument);
            } else {
                hash.add(argument.substr(0, part.prefix));
                hash.add(extensionOf(argument.substr(part.prefix)));
            }
        }
    }
    // Compared part by part, each unit's values standing where its own arguments hold them.
    auto matches = [&](const Plan& plan) {
        if (plan.clang != clang || plan.directory != unit.directory || plan.kind != kind || plan.cl != cl || plan.arguments.size() != count ||
            plan.forgeStart != forgeStart)
            return false;
        const UnitValues stored{ plan.file, plan.directory, plan.pathViews };
        for (std::size_t i = 0; i < count; ++i) {
            const std::string_view argument = arguments[i], kept = plan.arguments[i];
            const KeyPart part = keyPart(argument, i, forgeStart, values, cl), keptPart = keyPart(kept, i, forgeStart, stored, cl);
            if (part.value != keptPart.value)
                return false;
            if (part.value == std::string_view::npos ? argument != kept
                                                     : argument.substr(0, part.prefix) != kept.substr(0, keptPart.prefix) ||
                                                           extensionOf(argument.substr(part.prefix)) != extensionOf(kept.substr(keptPart.prefix)))
                return false;
        }
        return true;
    };
    std::unique_lock memo(lock);
    Plan* plan = nullptr;
    for (auto [at, end] = plans.equal_range(hash.value); at != end && plan == nullptr; ++at)
        if (matches(*at->second))
            plan = at->second.get();
    std::unique_lock<std::mutex> deciding;
    if (plan == nullptr) {
        auto made = std::make_unique<Plan>();
        made->clang = clang;
        made->directory = unit.directory;
        made->kind = kind;
        made->cl = cl;
        made->arguments = arguments;
        made->file = unit.file;
        made->paths.assign(unitPaths.begin(), unitPaths.end());
        made->pathViews.assign(made->paths.begin(), made->paths.end());
        made->forgeStart = forgeStart;
        plan = made.get();
        deciding = std::unique_lock(plan->deciding);
        plans.emplace(hash.value, std::move(made));
    }
    memo.unlock();
    if (!deciding.owns_lock())
        deciding = std::unique_lock(plan->deciding);
    if (!plan->decided) {
        auto verdict = decideJobs(clang, arguments, forgeStart, cl, unit.directory, kind);
        if (!verdict)
            return std::unexpected(verdict.error());
        plan->verdict = std::move(*verdict);
        plan->decided = true;
    }
    if (!plan->verdict.error.empty())
        return std::unexpected(plan->verdict.error);
    if (!plan->verdict.flag.empty())
        arguments.insert(arguments.begin() + static_cast<std::ptrdiff_t>(forgeStart), plan->verdict.flag);
    return {};
}

std::expected<void, std::string> checkClangJobs(std::string_view clang, std::vector<std::string>& arguments, const CompileCommand& unit, UnitOutput kind,
                                                std::span<const std::string_view> unitPaths)
{
    static ClangJobPlans plans;
    return plans.check(clang, arguments, unit, kind, unitPaths);
}

namespace {

// One unit's bitcode as the front end leaves it: made by whichever of the unit's two passes misses
// its cache first, read by the optimiser run of each pass that misses, and deleted when both passes
// are done.
struct UnitFrontEnd {
    std::mutex lock;
    bool attempted = false; // the front end has run
    std::string error;      // why it failed; empty when it did not
    std::string deps;       // the dependency file it wrote
    int done = 0;           // passes finished, from the cache or not
};

} // namespace

std::expected<UnitIr, std::string> compileUnitIr(std::string_view clang, const CompileCommand& unit, bool inlined, std::string_view cacheRoot)
{
    std::string slot = cacheSlotPrefix(unit, inlined, cacheRoot);
    std::string irPath = slot + ".ll";
    std::string depPath = slot + ".d";
    std::string keyPath = slot + ".key";

    auto cachedKey = readFile(keyPath);
    auto cachedIr = readFile(irPath);
    auto cachedDeps = readFile(depPath);
    auto cachedPaths = cachedDeps ? parseDependencyFile(*cachedDeps) : std::unexpected(cachedDeps.error());
    if (cachedKey && cachedIr && cachedPaths) {
        auto key = cacheKey(unit, inlined, *cachedPaths, nullptr, nullptr, true);
        if (key && *key == *cachedKey)
            return UnitIr{ std::move(*cachedIr), true };
    }

    if (auto made = makeSimilarCacheDirectory(cacheRoot); !made)
        return std::unexpected(made.error());
    std::error_code ec;
    // A compile that fails part-way must not leave a key that matches the files it left.
    std::filesystem::remove(pathFromUtf8(keyPath), ec);

    auto arguments = irArguments(unit, inlined, irPath, depPath);
    if (!arguments)
        return std::unexpected(unit.file + ": " + arguments.error());
    const std::array<std::string_view, 2> unitPaths{ irPath, depPath };
    if (auto jobs = checkClangJobs(clang, *arguments, unit, UnitOutput::textIr, unitPaths); !jobs)
        return std::unexpected(unit.file + ": " + jobs.error());
    if (auto ran = runClang(clang, *arguments, unit); !ran)
        return std::unexpected(ran.error());
    auto ir = readFile(irPath);
    if (!ir)
        return std::unexpected(unit.file + ": clang wrote no IR: " + ir.error());
    auto deps = readFile(depPath);
    if (!deps)
        return std::unexpected(unit.file + ": clang wrote no dependency file: " + deps.error());
    auto paths = parseDependencyFile(*deps);
    if (!paths)
        return std::unexpected(unit.file + ": " + depPath + ": " + paths.error());
    auto key = cacheKey(unit, inlined, *paths, nullptr, nullptr, true);
    if (!key)
        return std::unexpected(unit.file + ": " + key.error());
    std::ofstream keyFile(pathFromUtf8(keyPath), std::ios::binary);
    keyFile << *key;
    keyFile.close();
    if (!keyFile)
        return std::unexpected("cannot write " + keyPath);
    return UnitIr{ std::move(*ir), false };
}

std::expected<UnitTokens, std::string> compileUnitTokensCached(std::string_view clang, const CompileCommand& unit, bool inlined,
                                                               std::string_view cacheRoot, std::string_view unitPath,
                                                               ValidationCache* cache, std::vector<std::string>* outResolvedDeps,
                                                               UnitFrontEnd* shared)
{
    std::string slot = cacheSlotPrefix(unit, inlined, cacheRoot);
    std::string tokPath = slot + ".tok";
    std::string irPath = slot + ".ll";
    std::string depPath = slot + ".d";
    std::string keyPath = slot + ".key";
    // shared: the state both passes of the unit are called with, once each, so that its front end
    // runs once and the bitcode goes when the second returns. Null when this pass is compiled on
    // its own (`--explain`): it then runs the front end itself, to bitcode named by its own slot.
    UnitFrontEnd alone;
    alone.done = 1;
    const std::string bitcodePath = cacheSlotPrefix(unit, shared != nullptr || inlined, cacheRoot) + ".bc";
    if (shared == nullptr)
        shared = &alone;
    struct PassDone {
        UnitFrontEnd* shared;
        const std::string& bitcodePath;
        ~PassDone()
        {
            std::lock_guard<std::mutex> guard(shared->lock);
            std::error_code ignored;
            if (++shared->done == 2 && shared->attempted)
                std::filesystem::remove(pathFromUtf8(bitcodePath), ignored);
        }
    } passDone{ shared, bitcodePath };

    auto cachedKey = readFile(keyPath);
    auto cachedDeps = readFile(depPath);
    auto cachedPaths = cachedDeps ? parseDependencyFile(*cachedDeps) : std::unexpected(cachedDeps.error());
    if (cachedKey && cachedPaths) {
        std::vector<std::string> resolvedDeps;
        auto key = cacheKey(unit, inlined, *cachedPaths, cache, outResolvedDeps ? &resolvedDeps : nullptr);
        if (key && *key == *cachedKey) {
            if (auto cachedTokens = readTokenCache(tokPath)) {
                if (outResolvedDeps != nullptr)
                    *outResolvedDeps = std::move(resolvedDeps);
                return UnitTokens{ std::move(*cachedTokens), true };
            }
        }
    }

    if (auto made = makeSimilarCacheDirectory(cacheRoot); !made)
        return std::unexpected(made.error());
    std::error_code ec;
    std::filesystem::remove(pathFromUtf8(keyPath), ec);
    std::filesystem::remove(pathFromUtf8(tokPath), ec);

    {
        // The unit's other pass waits here while the front end runs, then reads its result.
        std::lock_guard<std::mutex> guard(shared->lock);
        if (!shared->attempted) {
            shared->attempted = true;
            const std::string bitcodeDeps = bitcodePath + ".d";
            auto arguments = irArguments(unit, true, bitcodePath, bitcodeDeps, IrStage::FrontEnd);
            if (!arguments)
                shared->error = unit.file + ": " + arguments.error();
            else if (auto jobs = checkClangJobs(clang, *arguments, unit, UnitOutput::bitcode, std::array<std::string_view, 2>{ bitcodePath, bitcodeDeps }); !jobs)
                shared->error = unit.file + ": " + jobs.error();
            else if (auto ran = runClang(clang, *arguments, unit); !ran)
                shared->error = ran.error();
            else if (auto made = readFile(bitcodeDeps); !made)
                shared->error = unit.file + ": clang wrote no dependency file: " + made.error();
            else
                shared->deps = std::move(*made);
            std::filesystem::remove(pathFromUtf8(bitcodeDeps), ec);
        }
        if (!shared->error.empty())
            return std::unexpected(shared->error);
    }
    // The pass's own dependency file, which the next run's validation reads.
    if (auto wrote = writeFileAtomically(depPath, shared->deps); !wrote)
        return std::unexpected(wrote.error());
    auto optimise = irArguments(unit, inlined, irPath, "", IrStage::Optimise, bitcodePath);
    if (!optimise)
        return std::unexpected(unit.file + ": " + optimise.error());
    if (auto ran = runClang(clang, *optimise, unit); !ran) {
        std::filesystem::remove(pathFromUtf8(irPath), ec);
        return std::unexpected(ran.error());
    }
    auto ir = readFile(irPath);
    std::filesystem::remove(pathFromUtf8(irPath), ec);
    if (!ir)
        return std::unexpected(unit.file + ": clang wrote no IR: " + ir.error());
    auto deps = readFile(depPath);
    if (!deps)
        return std::unexpected(unit.file + ": clang wrote no dependency file: " + deps.error());
    auto paths = parseDependencyFile(*deps);
    if (!paths)
        return std::unexpected(unit.file + ": " + depPath + ": " + paths.error());
    auto functions = readIrFunctions(*ir, unitPath);
    if (!functions)
        return std::unexpected(functions.error());
    auto key = cacheKey(unit, inlined, *paths, cache, outResolvedDeps);
    if (!key)
        return std::unexpected(unit.file + ": " + key.error());
    if (!writeTokenCache(tokPath, *functions))
        return std::unexpected("cannot write " + tokPath);
    std::ofstream keyFile(pathFromUtf8(keyPath), std::ios::binary);
    keyFile << *key;
    keyFile.close();
    if (!keyFile)
        return std::unexpected("cannot write " + keyPath);
    return UnitTokens{ std::move(*functions), false };
}

std::expected<UnitTokens, std::string> compileUnitTokens(std::string_view clang, const CompileCommand& unit, bool inlined,
                                                         std::string_view cacheRoot, std::string_view unitPath)
{
    return compileUnitTokensCached(clang, unit, inlined, cacheRoot, unitPath, nullptr, nullptr, nullptr);
}

std::expected<std::vector<IrFunction>, std::string> readIrFunctions(std::string_view ir, std::string_view unitPath)
{
    auto metadata = UnitMetadata::read(ir, unitPath);
    if (!metadata)
        return std::unexpected(metadata.error());
    if (!metadata->foundUnit)
        return std::unexpected("the IR has no DIFile for " + std::string(unitPath));

    std::vector<IrFunction> functions;
    for (std::size_t start = 0; start < ir.size();) {
        std::size_t end = ir.find('\n', start);
        if (end == std::string_view::npos)
            end = ir.size();
        std::string_view line = ir.substr(start, end - start);
        start = end + 1;
        if (!line.starts_with("define "))
            continue;

        std::size_t sigil = line.find('@');
        if (sigil == std::string_view::npos)
            return std::unexpected("a define line names no function: " + std::string(line));
        std::size_t after;
        std::string name(sigilName(line, sigil, after));

        // The body runs to the closing brace in the first column.
        std::vector<std::string_view> body;
        bool closed = false;
        while (start < ir.size()) {
            end = ir.find('\n', start);
            if (end == std::string_view::npos)
                end = ir.size();
            std::string_view bodyLine = ir.substr(start, end - start);
            start = end + 1;
            if (!bodyLine.empty() && bodyLine.back() == '\r')
                bodyLine.remove_suffix(1);
            if (bodyLine == "}") {
                closed = true;
                break;
            }
            body.push_back(bodyLine);
        }
        if (!closed)
            return std::unexpected("unterminated function @" + name);

        // Rule 1: only functions whose DISubprogram is in the unit itself.
        const long subprogram = definitionSubprogram(line);
        if (subprogram < 0)
            continue;
        auto own = metadata->isOwnFunction(subprogram);
        if (!own)
            return std::unexpected("function @" + name + ": " + own.error());
        if (!*own)
            continue;

        auto tokens = canonicalTokens(*metadata, bodyBlocks(body));
        if (!tokens)
            return std::unexpected("function @" + name + ": " + tokens.error());
        functions.push_back(IrFunction{ std::move(name), std::move(*tokens) });
    }
    return functions;
}

// --- Structural reader (forge opt's loop analysis) ---

bool irCastOpcode(std::string_view opcode)
{
    for (std::string_view cast : { "trunc", "zext", "sext", "fptrunc", "fpext", "fptoui", "fptosi", "uitofp", "sitofp", "ptrtoint", "ptrtoaddr", "inttoptr", "bitcast", "addrspacecast" })
        if (opcode == cast)
            return true;
    return false;
}

namespace {

using IrTokens = std::vector<std::string_view>;

bool irPunctuation(char c)
{
    return std::string_view("()[]{}<>,=*").find(c) != std::string_view::npos;
}

// The tokens of one instruction or definition line: each of ( ) [ ] { } < > , = * alone; a quoted
// string with its `c` prefix if it has one; a sigil (% @ ! # $) with the name or quoted string
// after it; any other run of characters up to whitespace, punctuation or a quote.
IrTokens irTokens(std::string_view text)
{
    IrTokens tokens;
    std::size_t i = 0;
    while (i < text.size()) {
        char c = text[i];
        if (c == ' ' || c == '\t' || c == '\r') {
            ++i;
            continue;
        }
        std::size_t start = i;
        if (irPunctuation(c))
            ++i;
        else if (c == '"' || (c == 'c' && i + 1 < text.size() && text[i + 1] == '"'))
            i = skipQuoted(text, c == '"' ? i : i + 1);
        else if (std::string_view("%@!#$").find(c) != std::string_view::npos) {
            ++i;
            if (i < text.size() && text[i] == '"')
                i = skipQuoted(text, i);
            else
                while (i < text.size() && isNameChar(text[i]))
                    ++i;
        } else
            while (i < text.size() && text[i] != ' ' && text[i] != '\t' && text[i] != '"' && !irPunctuation(text[i]))
                ++i;
        tokens.push_back(text.substr(start, i - start));
    }
    return tokens;
}

bool irOpener(std::string_view s)
{
    return s == "(" || s == "[" || s == "{" || s == "<";
}

bool irCloser(std::string_view s)
{
    return s == ")" || s == "]" || s == "}" || s == ">";
}

// The index of the bracket that closes the one at t[open], or end when none before end does.
std::size_t irClosing(const IrTokens& t, std::size_t open, std::size_t end)
{
    int depth = 0;
    for (std::size_t i = open; i < end; ++i) {
        if (irOpener(t[i]))
            ++depth;
        else if (irCloser(t[i]) && --depth == 0)
            return i;
    }
    return end;
}

// The index of the bracket that opens the one at t[close], or begin when none after begin does.
std::size_t irOpening(const IrTokens& t, std::size_t begin, std::size_t close)
{
    int depth = 0;
    for (std::size_t i = close + 1; i-- > begin;) {
        if (irCloser(t[i]))
            ++depth;
        else if (irOpener(t[i]) && --depth == 0)
            return i;
    }
    return begin;
}

// The text tokens [b, e) span, as written (tokens view one string).
std::string_view irSpan(const IrTokens& t, std::size_t b, std::size_t e)
{
    if (b >= e)
        return {};
    return std::string_view(t[b].data(), static_cast<std::size_t>(t[e - 1].data() + t[e - 1].size() - t[b].data()));
}

// The comma-separated pieces of t[b, e) at bracket depth 0, as [begin, end) index pairs.
std::vector<std::pair<std::size_t, std::size_t>> irPieces(const IrTokens& t, std::size_t b, std::size_t e)
{
    std::vector<std::pair<std::size_t, std::size_t>> pieces;
    int depth = 0;
    std::size_t start = b;
    for (std::size_t i = b; i < e; ++i) {
        if (irOpener(t[i]))
            ++depth;
        else if (irCloser(t[i]))
            --depth;
        else if (depth == 0 && t[i] == ",") {
            pieces.emplace_back(start, i);
            start = i + 1;
        }
    }
    if (start < e)
        pieces.emplace_back(start, e);
    return pieces;
}

bool irPrimitiveType(std::string_view s)
{
    for (std::string_view name : { "void", "half", "bfloat", "float", "double", "x86_fp80", "fp128", "ppc_fp128", "label", "metadata", "token", "x86_amx", "ptr" })
        if (s == name)
            return true;
    return s.size() > 1 && s[0] == 'i' && std::all_of(s.begin() + 1, s.end(), isDigit);
}

// The index after the type that starts at t[i] (before end), or i when none does. A `%name` counts
// as a named type. A function type's parameter list is left to the caller.
std::size_t irTypeEnd(const IrTokens& t, std::size_t i, std::size_t end)
{
    if (i >= end)
        return i;
    std::size_t j;
    if (t[i] == "<" || t[i] == "[" || t[i] == "{") {
        j = irClosing(t, i, end);
        if (j == end)
            return i;
        ++j;
    } else if (irPrimitiveType(t[i])) {
        j = i + 1;
        if (t[i] == "ptr" && j + 1 < end && t[j] == "addrspace" && t[j + 1] == "(")
            j = std::min(irClosing(t, j + 1, end) + 1, end);
    } else if (t[i].size() > 1 && t[i][0] == '%')
        j = i + 1;
    else
        return i;
    while (j < end && t[j] == "*")
        ++j;
    return j;
}

// One operand from the piece t[b, e): `type [attributes] value`, a type alone (value empty), or a
// value alone, which takes shared as its type. The value is the piece's last token, or the
// bracketed group it ends with.
IrOperand irOperand(const IrTokens& t, std::size_t b, std::size_t e, std::string_view shared)
{
    IrOperand operand;
    if (b >= e)
        return operand;
    std::size_t typeEnd = e - b == 1 ? b : irTypeEnd(t, b, e);
    if (typeEnd == b) {
        operand.type = shared;
        operand.value = irSpan(t, b, e);
        return operand;
    }
    operand.type = irSpan(t, b, typeEnd);
    if (typeEnd == e)
        return operand;
    std::size_t valueStart = irCloser(t[e - 1]) ? irOpening(t, typeEnd, e - 1) : e - 1;
    operand.attributes = irSpan(t, typeEnd, valueStart);
    operand.value = irSpan(t, valueStart, e);
    return operand;
}

bool irFlagWord(std::string_view s)
{
    for (std::string_view flag : { "nuw", "nsw", "exact", "disjoint", "nneg", "samesign", "inbounds", "nusw", "volatile", "atomic", "fast", "nnan", "ninf", "nsz", "arcp", "contract", "afn", "reassoc" })
        if (s == flag)
            return true;
    return false;
}

bool irTerminator(std::string_view s)
{
    for (std::string_view op : { "br", "switch", "indirectbr", "invoke", "callbr", "ret", "resume", "unreachable", "catchswitch", "catchret", "cleanupret" })
        if (s == op)
            return true;
    return false;
}

// A terminator's successors: branchTargets' blocks, then its `unwind label` block if it has one. A
// loop analysis needs the unwind edge: a handler that resumes the loop makes its blocks part of it.
std::vector<std::string> irSuccessors(std::string_view terminator)
{
    std::vector<std::string> blocks = branchTargets(terminator);
    if (std::size_t at = terminator.find("unwind label %"); at != std::string_view::npos)
        blocks.push_back(branchTargets(terminator.substr(at + 7)).front());
    return blocks;
}

// text with each attribute group reference `#N` outside quotes replaced by the contents of
// groups["#N"].
std::string irAttributes(std::string_view text, const std::unordered_map<std::string, std::string>& groups)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '"') {
            std::size_t end = skipQuoted(text, i);
            out.append(text.substr(i, end - i));
            i = end - 1;
            continue;
        }
        if (text[i] == '#' && i + 1 < text.size() && isDigit(text[i + 1])) {
            std::size_t end = i + 1;
            while (end < text.size() && isDigit(text[end]))
                ++end;
            if (auto group = groups.find(std::string(text.substr(i, end - i))); group != groups.end()) {
                out += group->second;
                i = end - 1;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

// The parts of one instruction (IrInstruction). dbg: set to N of its `!dbg !N`, -1 without one.
std::expected<IrInstruction, std::string> irInstruction(std::string_view text, const std::unordered_map<std::string, std::string>& groups, long& dbg)
{
    IrInstruction instruction;
    IrTokens t = irTokens(text);
    std::size_t i = 0;
    std::size_t end = t.size();
    if (end >= 2 && t[0].starts_with('%') && t[1] == "=") {
        instruction.result = t[0];
        i = 2;
    }
    if (i < end && (t[i] == "tail" || t[i] == "musttail" || t[i] == "notail"))
        ++i;
    if (i >= end)
        return std::unexpected("no opcode");
    instruction.opcode = t[i++];
    // Metadata attachments (`!dbg !12`) are the pieces from the first that starts with '!'.
    dbg = -1;
    auto pieces = irPieces(t, i, end);
    for (std::size_t k = 0; k < pieces.size(); ++k) {
        auto [b, e] = pieces[k];
        if (e - b != 2 || !t[b].starts_with('!'))
            continue;
        for (std::size_t m = k; m < pieces.size(); ++m) {
            std::string_view name = t[pieces[m].first];
            long id = pieces[m].second - pieces[m].first == 2 ? parseReference(t[pieces[m].first + 1]) : -1;
            if (name == "!dbg")
                dbg = id;
            else if (name == "!llvm.loop")
                instruction.loop = id;
        }
        end = b - 1;
        break;
    }
    while (i < end && irFlagWord(t[i]))
        instruction.flags.emplace_back(t[i++]);
    if ((instruction.opcode == "icmp" || instruction.opcode == "fcmp") && i < end)
        instruction.flags.emplace_back(t[i++]);
    const std::string& opcode = instruction.opcode;
    if (opcode == "call" || opcode == "invoke" || opcode == "callbr") {
        // A calling convention and return attributes come before the return type.
        while (i < end && irTypeEnd(t, i, end) == i)
            i = i + 1 < end && t[i + 1] == "(" ? irClosing(t, i + 1, end) + 1 : i + 1;
        std::size_t typeEnd = irTypeEnd(t, i, end);
        if (typeEnd == i)
            return std::unexpected("a call without a return type");
        instruction.type = irSpan(t, i, typeEnd);
        i = typeEnd;
        if (i < end && t[i] == "(")
            i = irClosing(t, i, end) + 1;
        if (i < end && (t[i].starts_with('@') || t[i].starts_with('%')))
            instruction.callee = t[i++];
        else if (i < end && t[i] == "asm") {
            instruction.callee = "asm";
            while (i < end && t[i] != "(")
                ++i;
        }
        if (instruction.callee.empty() || i >= end || t[i] != "(")
            return std::unexpected("a call without a callee and arguments");
        std::size_t close = irClosing(t, i, end);
        if (close == end)
            return std::unexpected("a call whose arguments are not closed");
        for (auto [b, e] : irPieces(t, i + 1, close))
            instruction.operands.push_back(irOperand(t, b, e, ""));
        i = close + 1;
        std::size_t attributesEnd = i;
        while (attributesEnd < end && t[attributesEnd] != "[" && t[attributesEnd] != "to")
            ++attributesEnd;
        instruction.attributes = irAttributes(irSpan(t, i, attributesEnd), groups);
        if (opcode != "call")
            instruction.blocks = irSuccessors(text);
        return instruction;
    }
    if (opcode == "phi") {
        std::size_t typeEnd = irTypeEnd(t, i, end);
        instruction.type = irSpan(t, i, typeEnd);
        for (auto [b, e] : irPieces(t, typeEnd, end)) {
            auto incoming = t[b] == "[" && t[e - 1] == "]" ? irPieces(t, b + 1, e - 1) : decltype(pieces){};
            if (incoming.size() != 2 || incoming[1].second - incoming[1].first != 1)
                return std::unexpected("a phi whose incoming pair is not `[ value, %block ]`");
            instruction.operands.push_back(IrOperand{ instruction.type, "", std::string(irSpan(t, incoming[0].first, incoming[0].second)) });
            std::size_t after;
            instruction.blocks.emplace_back(sigilName(t[incoming[1].first], 0, after));
        }
        return instruction;
    }
    pieces = irPieces(t, i, end);
    const bool terminator = irTerminator(opcode);
    std::string shared;
    for (std::size_t k = 0; k < pieces.size(); ++k) {
        auto [b, e] = pieces[k];
        if (t[b] == "align" || (opcode == "ret" && t[b] == "void"))
            continue;
        if (irCastOpcode(opcode)) {
            std::size_t to = b;
            while (to < e && t[to] != "to")
                ++to;
            if (to + 1 >= e)
                return std::unexpected("a cast without `to <type>`");
            instruction.operands.push_back(irOperand(t, b, to, ""));
            instruction.type = irSpan(t, to + 1, e);
            continue;
        }
        if (k == 0 && (opcode == "load" || opcode == "getelementptr" || opcode == "alloca")) {
            // A type alone: a load's result, the element type of a getelementptr or an alloca. One
            // token (`float`) would read as a value alone to irOperand.
            instruction.type = irSpan(t, b, e);
            continue;
        }
        IrOperand operand = irOperand(t, b, e, shared);
        if (operand.value.empty()) {
            if (k == 0)
                instruction.type = operand.type;
            continue;
        }
        if (terminator && operand.type == "label")
            continue;
        shared = operand.type;
        instruction.operands.push_back(std::move(operand));
    }
    if (terminator)
        instruction.blocks = irSuccessors(text);
    else if (instruction.type.empty() && !instruction.operands.empty() && !irCastOpcode(opcode))
        instruction.type = instruction.operands[opcode == "select" && instruction.operands.size() > 1 ? 1 : 0].type;
    return instruction;
}

// Resolves debug locations of one module's metadata, remembering each answer.
struct IrMetadata {
    const std::vector<std::string_view>& records;
    std::unordered_map<long, IrLocation> locations;

    // Where DILocation !id points: its own line and column (the innermost frame, so inlined code
    // keeps the file and line it was written at) in the file of its scope.
    std::expected<IrLocation, std::string> location(long id)
    {
        if (auto found = locations.find(id); found != locations.end())
            return found->second;
        auto record = metadataRecord(records, id);
        if (!record)
            return std::unexpected(record.error());
        if (!record->starts_with("!DILocation("))
            return std::unexpected("!" + std::to_string(id) + " is not a DILocation");
        auto file = scopeFile(records, parseReference(metadataField(*record, "scope")));
        auto line = metadataInteger(*record, "line");
        auto column = metadataInteger(*record, "column");
        if (!file || !line || !column)
            return std::unexpected("!" + std::to_string(id) + ": " + (!file ? file.error() : !line ? line.error()
                                                                                                   : column.error()));
        IrLocation result{ std::move(*file), *line, *column };
        locations.emplace(id, result);
        return result;
    }
};

// N of the `!dbg !N` among the tokens t of a define line, -1 without one.
long attachedSubprogram(const IrTokens& t)
{
    for (std::size_t k = 0; k + 1 < t.size(); ++k)
        if (t[k] == "!dbg")
            return parseReference(t[k + 1]);
    return -1;
}

// The `@name(...)` of a define or declare line: the function's name without '@', its parameters,
// what follows the parameters up to the first metadata attachment or the body's brace, and N of its
// `!dbg !N` (-1 without one).
struct IrSignature {
    std::string name;
    std::vector<IrOperand> parameters;
    std::string attributes;
    long subprogram = -1;
};

std::expected<IrSignature, std::string> irSignature(std::string_view line, const std::unordered_map<std::string, std::string>& groups)
{
    IrTokens t = irTokens(line);
    std::size_t at = 0;
    while (at + 1 < t.size() && !(t[at].starts_with('@') && t[at + 1] == "("))
        ++at;
    if (at + 1 >= t.size())
        return std::unexpected("a definition without `@name(`");
    IrSignature signature;
    std::size_t after;
    signature.name = sigilName(t[at], 0, after);
    std::size_t close = irClosing(t, at + 1, t.size());
    if (close == t.size())
        return std::unexpected("@" + signature.name + ": parameters not closed");
    for (auto [b, e] : irPieces(t, at + 2, close))
        if (t[b] != "...")
            signature.parameters.push_back(irOperand(t, b, e, ""));
    std::size_t rest = close + 1;
    std::size_t attributesEnd = rest;
    while (attributesEnd < t.size() && !t[attributesEnd].starts_with('!') && t[attributesEnd] != "{")
        ++attributesEnd;
    signature.attributes = irAttributes(irSpan(t, rest, attributesEnd), groups);
    signature.subprogram = attachedSubprogram(t);
    return signature;
}

} // namespace

long definitionSubprogram(std::string_view line)
{
    return attachedSubprogram(irTokens(line));
}

std::pair<std::string_view, bool> irGlobalName(std::string_view text, std::size_t at)
{
    std::size_t start = at + 1, end = start, after = start;
    if (start < text.size() && text[start] == '"') {
        end = text.find('"', start + 1);
        if (end == std::string_view::npos)
            return {};
        ++start;
        after = end + 1;
    } else {
        while (end < text.size() && isNameChar(text[end]))
            ++end;
        after = end;
    }
    return { text.substr(start, end - start), after < text.size() && text[after] == '(' };
}

std::expected<IrModule, std::string> readIrModule(std::string_view ir)
{
    auto records = readMetadataRecords(ir);
    if (!records)
        return std::unexpected(records.error());
    IrMetadata metadata{ *records, {} };
    std::vector<std::string_view> lines = splitLines(ir);
    for (std::string_view& line : lines)
        if (line.ends_with('\r'))
            line.remove_suffix(1);
    // Attribute groups (`attributes #0 = { ... }`) follow the functions that name them.
    std::unordered_map<std::string, std::string> groups;
    for (std::string_view line : lines) {
        if (!line.starts_with("attributes #"))
            continue;
        std::size_t equals = line.find(" = {");
        std::size_t close = line.rfind('}');
        if (equals == std::string_view::npos || close == std::string_view::npos || close < equals + 4)
            return std::unexpected("malformed attribute group: " + std::string(line));
        groups.emplace(std::string(line.substr(11, equals - 11)), std::string(trim(line.substr(equals + 4, close - equals - 4))));
    }

    IrModule module;
    for (std::size_t n = 0; n < lines.size(); ++n) {
        std::string_view line = lines[n];
        if (line.starts_with("declare ")) {
            auto signature = irSignature(line, groups);
            if (!signature)
                return std::unexpected("IR line " + std::to_string(n + 1) + ": " + signature.error());
            module.declarations[signature->name] = std::move(signature->attributes);
            continue;
        }
        if (!line.starts_with("define "))
            continue;
        auto signature = irSignature(line, groups);
        if (!signature)
            return std::unexpected("IR line " + std::to_string(n + 1) + ": " + signature.error());
        IrDefinition definition{ std::move(signature->name), std::move(signature->parameters), std::move(signature->attributes), {}, {}, {}, n };
        std::string where = "function @" + definition.name;
        if (signature->subprogram >= 0) {
            auto record = metadataRecord(*records, signature->subprogram);
            if (!record || !record->starts_with("!DISubprogram("))
                return std::unexpected(where + ": !dbg !" + std::to_string(signature->subprogram) + " is not a DISubprogram");
            definition.subprogram = unquote(metadataField(*record, "name"));
            auto file = scopeFile(*records, signature->subprogram);
            auto line = metadataInteger(*record, "line");
            if (!file || !line)
                return std::unexpected(where + ": " + (!file ? file.error() : line.error()));
            definition.location = IrLocation{ std::move(*file), *line, 0 };
        }
        std::size_t first = n + 1;
        std::size_t last = first;
        while (last < lines.size() && lines[last] != "}")
            ++last;
        if (last == lines.size())
            return std::unexpected("unterminated " + where);
        // An unlabelled entry block takes the next number after the unnamed parameters.
        std::size_t unnamed = 0;
        for (const IrOperand& parameter : definition.parameters)
            unnamed += parameter.value.size() > 1 && parameter.value[0] == '%' && std::all_of(parameter.value.begin() + 1, parameter.value.end(), isDigit);
        for (Block& block : bodyBlocks(std::span(lines).subspan(first, last - first))) {
            // Clang prints an invoke's or callbr's destinations and a landingpad's clauses on lines
            // of their own; each belongs to the instruction before it.
            for (std::size_t k = block.instructions.size(); k-- > 1;) {
                const std::string& text = block.instructions[k];
                if (text.starts_with("to label ") || text == "cleanup" || text.starts_with("catch ") || text.starts_with("filter ")) {
                    block.instructions[k - 1] += " " + text;
                    block.instructions.erase(block.instructions.begin() + static_cast<std::ptrdiff_t>(k));
                    block.lines.erase(block.lines.begin() + static_cast<std::ptrdiff_t>(k));
                }
            }
            IrBlock irBlock{ block.label.empty() && definition.blocks.empty() ? std::to_string(unnamed) : std::move(block.label), {} };
            for (std::size_t k = 0; k < block.instructions.size(); ++k) {
                if (block.instructions[k].starts_with("#dbg_"))
                    continue;
                std::size_t irLine = first + block.lines[k];
                long dbg = -1;
                auto instruction = irInstruction(block.instructions[k], groups, dbg);
                if (!instruction)
                    return std::unexpected(where + ", IR line " + std::to_string(irLine + 1) + ": " + instruction.error());
                instruction->irLine = irLine;
                if (dbg >= 0) {
                    auto location = metadata.location(dbg);
                    if (!location)
                        return std::unexpected(where + ", IR line " + std::to_string(irLine + 1) + ": " + location.error());
                    instruction->location = std::move(*location);
                }
                if (instruction->loop >= 0 && !module.loops.contains(instruction->loop)) {
                    auto node = metadataRecord(*records, instruction->loop);
                    if (!node || !node->starts_with("!{"))
                        return std::unexpected(where + ": !llvm.loop !" + std::to_string(instruction->loop) + " is not a metadata tuple");
                    IrLoopMetadata loop;
                    for (std::size_t at = node->find('!', 1); at != std::string_view::npos; at = node->find('!', at + 1)) {
                        long element = parseReference(node->substr(at));
                        if (element < 0 || element == instruction->loop)
                            continue;
                        auto record = metadataRecord(*records, element);
                        if (!record)
                            return std::unexpected(where + ": " + record.error());
                        if (record->starts_with("!DILocation(") && loop.start.line == 0) {
                            auto start = metadata.location(element);
                            if (!start)
                                return std::unexpected(where + ": " + start.error());
                            loop.start = std::move(*start);
                        } else if (record->starts_with("!{!\""))
                            loop.properties.push_back(unquote(record->substr(3, skipQuoted(*record, 3) - 3)));
                    }
                    module.loops.emplace(instruction->loop, std::move(loop));
                }
                irBlock.instructions.push_back(std::move(*instruction));
            }
            definition.blocks.push_back(std::move(irBlock));
        }
        module.functions.push_back(std::move(definition));
        n = last;
    }
    return module;
}

// --- Matching (similar design, "Matching") ---

namespace {

// The suffix array of s: the starting positions of its suffixes in sorted order. Prefix doubling,
// O(n log^2 n): each round sorts by the ranks of the first k and the next k tokens, so the ranks
// after a round order the suffixes by their first 2k tokens. It is deterministic and short; the
// design asks for any O(n log n) or O(n log^2 n) construction.
std::vector<int> suffixArray(std::span<const int> s)
{
    const std::size_t n = s.size();
    std::vector<int> order(n);
    std::vector<int> rank(n);
    std::vector<int> next(n);
    std::vector<int> values(s.begin(), s.end());
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    for (std::size_t i = 0; i < n; ++i) {
        order[i] = static_cast<int>(i);
        rank[i] = static_cast<int>(std::lower_bound(values.begin(), values.end(), s[i]) - values.begin());
    }
    for (std::size_t k = 1; n > 1; k *= 2) {
        auto key = [&](int at) {
            std::size_t later = static_cast<std::size_t>(at) + k;
            return std::pair<int, int>(rank[static_cast<std::size_t>(at)], later < n ? rank[later] : -1);
        };
        std::sort(order.begin(), order.end(), [&](int a, int b) { return key(a) < key(b); });
        next[static_cast<std::size_t>(order[0])] = 0;
        for (std::size_t i = 1; i < n; ++i)
            next[static_cast<std::size_t>(order[i])] = next[static_cast<std::size_t>(order[i - 1])] + (key(order[i - 1]) < key(order[i]) ? 1 : 0);
        rank.swap(next);
        if (static_cast<std::size_t>(rank[static_cast<std::size_t>(order[n - 1])]) == n - 1)
            break;
    }
    return order;
}

// lcp[i]: how many leading tokens the suffixes sa[i - 1] and sa[i] share (0 for i = 0). The
// linear-time algorithm of Kasai et al. (2001): moving to the next-longer suffix lowers the
// previous answer by at most one, so h rises at most 2n times in total.
std::vector<int> lcpArray(std::span<const int> s, const std::vector<int>& sa)
{
    const std::size_t n = s.size();
    std::vector<int> rank(n);
    for (std::size_t i = 0; i < n; ++i)
        rank[static_cast<std::size_t>(sa[i])] = static_cast<int>(i);
    std::vector<int> lcp(n, 0);
    std::size_t h = 0;
    for (std::size_t i = 0; i < n; ++i) {
        std::size_t r = static_cast<std::size_t>(rank[i]);
        if (r == 0) {
            h = 0;
            continue;
        }
        std::size_t j = static_cast<std::size_t>(sa[r - 1]);
        while (i + h < n && j + h < n && s[i + h] == s[j + h])
            ++h;
        lcp[r] = static_cast<int>(h);
        if (h > 0)
            --h;
    }
    return lcp;
}

// The order groups are listed in: more bits first, then more tokens, then by occurrences, so equal
// input gives equal output.
bool groupBefore(const SimilarGroup& a, const SimilarGroup& b)
{
    if (a.bits != b.bits)
        return a.bits > b.bits;
    if (a.tokens != b.tokens)
        return a.tokens > b.tokens;
    return std::lexicographical_compare(a.occurrences.begin(), a.occurrences.end(), b.occurrences.begin(), b.occurrences.end(),
                                        [](const SimilarOccurrence& x, const SimilarOccurrence& y) {
                                            return std::tie(x.file, x.first, x.last) < std::tie(y.file, y.first, y.last);
                                        });
}

std::uint64_t packPair(int a, int b)
{
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32) | static_cast<std::uint32_t>(b);
}

// Each of model's merges keyed by its packed pair, valued by its rank (earlier merges apply first).
std::unordered_map<std::uint64_t, int> irBpePairRanks(const IrBpeModel& model)
{
    std::unordered_map<std::uint64_t, int> pairRanks;
    pairRanks.reserve(model.merges.size() * 2 + 1);
    for (std::size_t r = 0; r < model.merges.size(); ++r)
        pairRanks.emplace(packPair(model.merges[r].first, model.merges[r].second), static_cast<int>(r));
    return pairRanks;
}

// tokens after the merges ranked by pairRanks, the lowest rank first, as (symbol, index of the
// first token the symbol covers): a symbol covers the tokens up to the next symbol's first. The
// symbols depend on the tokens alone, so every occurrence of a repeat has the same ones.
std::vector<std::pair<int, std::uint32_t>> irBpeSymbols(const std::unordered_map<std::uint64_t, int>& pairRanks, int baseVocab,
                                                        std::span<const int> tokens)
{
    std::vector<std::pair<int, std::uint32_t>> cur;
    cur.reserve(tokens.size());
    for (std::size_t i = 0; i < tokens.size(); ++i)
        cur.emplace_back(tokens[i], static_cast<std::uint32_t>(i));
    if (pairRanks.empty() || cur.size() < 2)
        return cur;
    std::vector<std::pair<int, std::uint32_t>> next;
    next.reserve(cur.size());
    while (cur.size() >= 2) {
        int bestRank = std::numeric_limits<int>::max();
        std::uint64_t bestKey = 0;
        for (std::size_t i = 0; i + 1 < cur.size(); ++i) {
            std::uint64_t key = packPair(cur[i].first, cur[i + 1].first);
            auto it = pairRanks.find(key);
            if (it != pairRanks.end() && it->second < bestRank) {
                bestRank = it->second;
                bestKey = key;
            }
        }
        if (bestRank == std::numeric_limits<int>::max())
            break;
        int mergedSym = baseVocab + bestRank;
        next.clear();
        for (std::size_t i = 0; i < cur.size();) {
            if (i + 1 < cur.size() && packPair(cur[i].first, cur[i + 1].first) == bestKey) {
                next.emplace_back(mergedSym, cur[i].second);
                i += 2;
            } else {
                next.push_back(cur[i]);
                ++i;
            }
        }
        cur.swap(next);
    }
    return cur;
}

// Whether a token in [first, last) of an occurrence's lines carries a source line.
bool anyLocated(std::span<const int> lines, std::size_t first, std::size_t last)
{
    for (std::size_t i = first; i < last && i < lines.size(); ++i)
        if (lines[i] != 0)
            return true;
    return false;
}

std::vector<std::pair<int, bool>> applyIrBpeWithRanks(const std::unordered_map<std::uint64_t, int>& pairRanks,
                                                      int baseVocab, std::span<const int> tokens, std::span<const int> lines)
{
    std::vector<std::pair<int, std::uint32_t>> symbols = irBpeSymbols(pairRanks, baseVocab, tokens);
    std::vector<std::pair<int, bool>> located;
    located.reserve(symbols.size());
    for (std::size_t k = 0; k < symbols.size(); ++k) {
        std::size_t last = k + 1 < symbols.size() ? symbols[k + 1].second : tokens.size();
        located.emplace_back(symbols[k].first, anyLocated(lines, symbols[k].second, last));
    }
    return located;
}

// Maximum line gap inside a single contiguous occurrence before treating distant lines as an
// own-file inlined callee/caller boundary (fixes 600-1200 line bounding boxes like
// hardware.cpp:2255-2944 while preserving intra-class inlining like Handle::operator=/reset).
constexpr int similarMaxLineClusterGap = 50;

// Splits weighted (line, weight) pairs into clusters separated by gaps > similarMaxLineClusterGap
// and keeps the cluster carrying the highest weight (ties: more lines, then lower first line).
std::vector<int> dominantLineCluster(std::vector<std::pair<int, double>>& weightedLines)
{
    std::sort(weightedLines.begin(), weightedLines.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::pair<int, double>> uniqueLines;
    uniqueLines.reserve(weightedLines.size());
    for (const auto& [line, w] : weightedLines) {
        if (!uniqueLines.empty() && uniqueLines.back().first == line)
            uniqueLines.back().second += w;
        else
            uniqueLines.emplace_back(line, w);
    }
    std::size_t bestStart = 0, bestEnd = uniqueLines.size();
    double bestWeight = -1.0;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= uniqueLines.size(); ++i) {
        bool split = (i == uniqueLines.size()) || (i > start && uniqueLines[i].first - uniqueLines[i - 1].first > similarMaxLineClusterGap);
        if (!split)
            continue;
        double sum = 0.0;
        for (std::size_t k = start; k < i; ++k)
            sum += uniqueLines[k].second;
        std::size_t count = i - start;
        std::size_t bestCount = bestEnd - bestStart;
        if (sum > bestWeight + 1e-12 || (std::fabs(sum - bestWeight) <= 1e-12 && count > bestCount)) {
            bestWeight = sum;
            bestStart = start;
            bestEnd = i;
        }
        start = i;
    }
    std::vector<int> result;
    result.reserve(bestEnd - bestStart);
    for (std::size_t k = bestStart; k < bestEnd; ++k)
        result.push_back(uniqueLines[k].first);
    return result;
}

// The groups of one pass's units. workers: the threads that score the repeats; each repeat's group
// is written to its own slot, so the groups do not depend on it.
std::vector<SimilarGroup> passGroups(std::span<const SimilarUnit> units, unsigned workers)
{
    // One id per distinct token text; the tokens of every function in order, each function preceded
    // by a separator no other position has (so no repeat crosses a gap), and one at the end.
    std::unordered_map<std::string_view, int> ids;
    std::vector<std::size_t> counts;
    std::vector<int> sequence;
    std::vector<int> lines;
    std::vector<std::size_t> unitOf;
    int gaps = 0;
    for (std::size_t u = 0; u < units.size(); ++u) {
        for (const IrFunction& function : units[u].functions) {
            sequence.push_back(-(++gaps));
            lines.push_back(0);
            unitOf.push_back(u);
            for (const IrToken& token : function.tokens) {
                auto [found, fresh] = ids.try_emplace(token.text, static_cast<int>(ids.size()));
                if (fresh)
                    counts.push_back(0);
                ++counts[static_cast<std::size_t>(found->second)];
                sequence.push_back(found->second);
                lines.push_back(token.line);
                unitOf.push_back(u);
            }
        }
    }
    sequence.push_back(-(++gaps));
    lines.push_back(0);
    unitOf.push_back(0);

    // Base token weights: -log2 of its share of this pass's tokens.
    std::size_t total = 0;
    for (std::size_t count : counts)
        total += count;
    std::vector<double> baseWeight(counts.size());
    for (std::size_t id = 0; id < counts.size(); ++id)
        baseWeight[id] = -std::log2(static_cast<double>(counts[id]) / static_cast<double>(total));

    // Deterministic corpus-wide IR-BPE idiom model (minFreq = 8, maxMerges = 1024): collapses
    // ubiquitous boilerplate (e.g. JsonWriter chains, error-return idioms) into low-weight single
    // idiom tokens while leaving 2-7 copy clones and small tests completely untouched.
    // The repeats need only the sequence, so they are found on a second thread meanwhile (0.25 s of
    // training beside 0.63 s of repeats on this repository's as-built pass, 2026-12-08).
    std::vector<TokenRepeat> repeats;
    std::jthread finding([&] { repeats = leftMaximalRepeats(sequence, similarMinTokens); });
    IrBpeModel bpe = trainIrBpe(sequence, static_cast<int>(counts.size()), 8, 1024);
    finding.join();
    std::unordered_map<std::uint64_t, int> pairRanks = irBpePairRanks(bpe);

    // No corpus idioms learned: every token is its own symbol at its base weight.
    const std::vector<double>& symbolWeight = bpe.merges.empty() ? baseWeight : bpe.weight;

    // The group of one repeat; fewer than two occurrences when its occurrences are one place.
    auto groupOf = [&](const TokenRepeat& repeat) {
        // Bits count only located tokens after IR-BPE idiom compression, with a gentle diminishing
        // weight for repeated bigrams inside the same slice (prevents periodic fluent chains from
        // inflating linearly even when seen in only two files). A group carries the least any
        // occurrence has, the evidence they all share.
        SimilarGroup group{ std::numeric_limits<double>::infinity(), static_cast<int>(repeat.length), {} };
        // Every occurrence has the same tokens, so the same symbols; only which of them carry a
        // line differs. Compressing per occurrence was the largest cost of matching: this
        // repository's as-built pass scores 2,791,432 occurrences of 82,516 repeats (2026-12-08).
        const std::span<const int> slice(sequence.data() + repeat.positions.front(), repeat.length);
        const std::vector<std::pair<int, std::uint32_t>> symbols = irBpeSymbols(pairRanks, bpe.baseVocab, slice);
        // bigramOf[k]: one number per distinct (previous symbol, symbol k) pair of the slice.
        std::vector<std::uint32_t> bigramOf(symbols.size(), 0);
        std::unordered_map<std::uint64_t, std::uint32_t> bigramIds;
        for (std::size_t k = 1; k < symbols.size(); ++k)
            bigramOf[k] = bigramIds.try_emplace(packPair(symbols[k - 1].first, symbols[k].first), static_cast<std::uint32_t>(bigramIds.size()))
                              .first->second;
        std::vector<int> bigramSeen;
        std::vector<std::pair<int, double>> weightedLines;
        for (std::size_t at : repeat.positions) {
            const std::span<const int> occurrenceLines(lines.data() + at, repeat.length);
            weightedLines.clear();
            for (std::size_t k = 0; k < repeat.length; ++k) {
                if (lines[at + k] != 0)
                    weightedLines.emplace_back(lines[at + k], baseWeight[static_cast<std::size_t>(sequence[at + k])]);
            }
            if (weightedLines.empty())
                continue;
            double located = 0.0;
            bigramSeen.assign(bigramIds.size(), 0);
            for (std::size_t k = 0; k < symbols.size(); ++k) {
                const std::size_t last = k + 1 < symbols.size() ? symbols[k + 1].second : repeat.length;
                if (!anyLocated(occurrenceLines, symbols[k].second, last))
                    continue;
                double w = symbolWeight[static_cast<std::size_t>(symbols[k].first)];
                if (k > 0) {
                    int seen = ++bigramSeen[bigramOf[k]];
                    if (seen > 1)
                        w /= std::sqrt(static_cast<double>(seen));
                }
                located += w;
            }
            SimilarOccurrence occurrence{ units[unitOf[at]].file, 0, 0, dominantLineCluster(weightedLines) };
            // Many instructions can come from one inlined expression. Keep that evidence, but don't
            // let the number of lowered instructions stand in for repeated source.
            if (occurrence.lines.size() == 1)
                located /= std::sqrt(static_cast<double>(weightedLines.size()));
            group.bits = std::min(group.bits, located);
            occurrence.first = occurrence.lines.front();
            occurrence.last = occurrence.lines.back();
            group.occurrences.push_back(std::move(occurrence));
        }
        // Occurrences in one file that share a source line are one place compiled more than once (a
        // template instantiated twice, an own-file function inlined at two call sites), so they
        // merge into one; a group needs two places. Merging only equal line sets left a generic
        // lambda's three instantiations (retro.cpp 1947-1967 and 1947-1968) as this repository's
        // top group (2026-10-21).
        std::sort(group.occurrences.begin(), group.occurrences.end(), [](const SimilarOccurrence& a, const SimilarOccurrence& b) {
            return std::tie(a.file, a.first, a.last) < std::tie(b.file, b.first, b.last);
        });
        auto shareALine = [](const SimilarOccurrence& a, const SimilarOccurrence& b) {
            if (a.file != b.file)
                return false;
            std::vector<int> common;
            std::set_intersection(a.lines.begin(), a.lines.end(), b.lines.begin(), b.lines.end(), std::back_inserter(common));
            return !common.empty();
        };
        std::vector<SimilarOccurrence> places;
        for (SimilarOccurrence& occurrence : group.occurrences) {
            // Absorb every place this one shares a line with, so a later occurrence that bridges
            // two places makes them one.
            for (std::size_t p = 0; p < places.size();) {
                if (!shareALine(places[p], occurrence)) {
                    ++p;
                    continue;
                }
                std::vector<int> mergedLines;
                std::set_union(places[p].lines.begin(), places[p].lines.end(), occurrence.lines.begin(), occurrence.lines.end(),
                               std::back_inserter(mergedLines));
                occurrence.lines = std::move(mergedLines);
                places.erase(places.begin() + static_cast<std::ptrdiff_t>(p));
            }
            occurrence.first = occurrence.lines.front();
            occurrence.last = occurrence.lines.back();
            places.push_back(std::move(occurrence));
        }
        std::sort(places.begin(), places.end(), [](const SimilarOccurrence& a, const SimilarOccurrence& b) {
            return std::tie(a.file, a.first) < std::tie(b.file, b.first);
        });
        group.occurrences = std::move(places);
        return group;
    };

    std::vector<SimilarGroup> scored(repeats.size());
    forEachIndex(repeats.size(), std::max(1u, workers), [&](std::size_t r) { scored[r] = groupOf(repeats[r]); });
    std::vector<SimilarGroup> groups;
    for (SimilarGroup& group : scored)
        if (group.occurrences.size() >= 2)
            groups.push_back(std::move(group));
    return groups;
}

} // namespace

IrBpeModel trainIrBpe(std::span<const int> sequence, int baseVocab, std::size_t minFreq, std::size_t maxMerges)
{
    IrBpeModel model;
    model.baseVocab = baseVocab;
    const std::size_t n = sequence.size();
    if (n == 0 || baseVocab <= 0)
        return model;

    std::vector<int> sym(sequence.begin(), sequence.end());
    std::vector<int> prev(n, -1);
    std::vector<int> next(n, -1);
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0)
            prev[i] = static_cast<int>(i - 1);
        if (i + 1 < n)
            next[i] = static_cast<int>(i + 1);
    }

    std::unordered_map<std::uint64_t, std::int64_t> counts;
    std::unordered_map<std::uint64_t, std::vector<int>> where;
    counts.reserve(std::min<std::size_t>(n, 65536));
    where.reserve(std::min<std::size_t>(n, 65536));

    for (std::size_t i = 0; i + 1 < n; ++i) {
        if (sym[i] >= 0 && sym[i + 1] >= 0) {
            std::uint64_t k = packPair(sym[i], sym[i + 1]);
            ++counts[k];
            where[k].push_back(static_cast<int>(i));
        }
    }

    struct HeapEntry {
        std::int64_t count;
        std::uint64_t key;
    };
    struct HeapLess {
        bool operator()(const HeapEntry& a, const HeapEntry& b) const
        {
            if (a.count != b.count)
                return a.count < b.count;
            return a.key > b.key; // deterministic tie-break: lower (a,b) key first
        }
    };
    std::priority_queue<HeapEntry, std::vector<HeapEntry>, HeapLess> heap;
    for (const auto& [k, c] : counts) {
        if (c >= static_cast<std::int64_t>(minFreq))
            heap.push(HeapEntry{ c, k });
    }

    auto adjust = [&](int leftIdx, int rightIdx, std::int64_t delta) {
        if (leftIdx < 0 || rightIdx < 0)
            return;
        int a = sym[static_cast<std::size_t>(leftIdx)];
        int b = sym[static_cast<std::size_t>(rightIdx)];
        if (a < 0 || b < 0)
            return;
        std::uint64_t k = packPair(a, b);
        std::int64_t& c = counts[k];
        c += delta;
        if (delta > 0) {
            auto& vec = where[k];
            if (vec.empty() || vec.back() != leftIdx)
                vec.push_back(leftIdx);
            if (c >= static_cast<std::int64_t>(minFreq))
                heap.push(HeapEntry{ c, k });
        }
    };

    while (model.merges.size() < maxMerges && !heap.empty()) {
        HeapEntry top = heap.top();
        heap.pop();
        auto cit = counts.find(top.key);
        if (cit == counts.end() || cit->second != top.count || top.count < static_cast<std::int64_t>(minFreq))
            continue;

        int a = static_cast<int>(static_cast<std::uint32_t>(top.key >> 32));
        int b = static_cast<int>(static_cast<std::uint32_t>(top.key & 0xffffffffu));
        int newId = baseVocab + static_cast<int>(model.merges.size());
        model.merges.emplace_back(a, b);

        auto wit = where.find(top.key);
        if (wit == where.end())
            continue;
        std::vector<int> positions = std::move(wit->second);
        where.erase(wit);

        for (int idx : positions) {
            std::size_t i = static_cast<std::size_t>(idx);
            if (sym[i] != a)
                continue;
            int jIdx = next[i];
            if (jIdx < 0)
                continue;
            std::size_t j = static_cast<std::size_t>(jIdx);
            if (sym[j] != b)
                continue;

            int pIdx = prev[i];
            int qIdx = next[j];
            adjust(pIdx, idx, -1);
            adjust(idx, jIdx, -1);
            adjust(jIdx, qIdx, -1);

            sym[i] = newId;
            sym[j] = -1;
            next[i] = qIdx;
            if (qIdx >= 0)
                prev[static_cast<std::size_t>(qIdx)] = idx;

            adjust(pIdx, idx, 1);
            adjust(idx, qIdx, 1);
        }
    }

    const std::size_t vocab = static_cast<std::size_t>(baseVocab) + model.merges.size();
    std::vector<std::size_t> finalCounts(vocab, 0);
    std::size_t totalLive = 0;
    for (int s : sym) {
        if (s >= 0 && static_cast<std::size_t>(s) < vocab) {
            ++finalCounts[static_cast<std::size_t>(s)];
            ++totalLive;
        }
    }
    model.weight.resize(vocab, 0.0);
    if (totalLive > 0) {
        for (std::size_t id = 0; id < vocab; ++id) {
            std::size_t c = std::max<std::size_t>(1, finalCounts[id]);
            model.weight[id] = -std::log2(static_cast<double>(c) / static_cast<double>(totalLive));
        }
    }
    return model;
}

std::vector<std::pair<int, bool>> applyIrBpe(const IrBpeModel& model, std::span<const int> tokens, std::span<const int> lines)
{
    return applyIrBpeWithRanks(irBpePairRanks(model), model.baseVocab, tokens, lines);
}

std::vector<TokenRepeat> leftMaximalRepeats(std::span<const int> sequence, std::size_t minLength)
{
    const std::size_t n = sequence.size();
    if (n < 2)
        return {};
    std::vector<int> sa = suffixArray(sequence);
    std::vector<int> lcp = lcpArray(sequence, sa);

    // The token "before" the first position, equal to no element.
    constexpr int startOfSequence = std::numeric_limits<int>::min();
    std::vector<TokenRepeat> repeats;
    auto report = [&](int length, std::size_t left, std::size_t right) {
        if (static_cast<std::size_t>(length) < minLength)
            return;
        TokenRepeat repeat{ static_cast<std::size_t>(length), {} };
        bool precededAlike = true;
        int firstBefore = 0;
        for (std::size_t i = left; i <= right; ++i) {
            std::size_t at = static_cast<std::size_t>(sa[i]);
            repeat.positions.push_back(at);
            int before = at == 0 ? startOfSequence : sequence[at - 1];
            if (i == left)
                firstBefore = before;
            else if (before != firstBefore)
                precededAlike = false;
        }
        // An interval is right-maximal by construction; one whose occurrences are all preceded by
        // one token is the tail of a longer repeat that is reported on its own.
        if (precededAlike)
            return;
        std::sort(repeat.positions.begin(), repeat.positions.end());
        repeats.push_back(std::move(repeat));
    };

    // The LCP intervals, by a stack of (value, left bound): an interval closes when the next LCP
    // value drops below its own (Abouelhoda, Kurtz and Ohlebusch, "Replacing suffix trees with
    // enhanced suffix arrays", 2004).
    struct Open {
        int value;
        std::size_t left;
    };
    std::vector<Open> stack = { Open{ 0, 0 } };
    for (std::size_t i = 1; i <= n; ++i) {
        int current = i < n ? lcp[i] : 0;
        std::size_t left = i - 1;
        while (current < stack.back().value) {
            Open closed = stack.back();
            stack.pop_back();
            report(closed.value, closed.left, i - 1);
            left = closed.left;
        }
        if (current > stack.back().value)
            stack.push_back(Open{ current, left });
    }
    std::sort(repeats.begin(), repeats.end(), [](const TokenRepeat& a, const TokenRepeat& b) {
        return std::tie(a.length, a.positions[0]) < std::tie(b.length, b.positions[0]);
    });
    return repeats;
}

std::vector<SimilarGroup> findSimilarGroups(std::span<const SimilarUnit> inlined, std::span<const SimilarUnit> separate, unsigned workers)
{
    if (workers == 0)
        workers = std::max(1u, std::thread::hardware_concurrency());
    // The passes share nothing, so they run at once; each is matched alone and they are joined in a
    // fixed order. On this repository's 1.07 million tokens the two took 4.3 s one after the other
    // with one scoring thread (i5-1035G4, 2026-12-08).
    std::vector<SimilarGroup> others;
    std::jthread second([&] { others = passGroups(separate, workers); });
    std::vector<SimilarGroup> groups = passGroups(inlined, workers);
    second.join();
    groups.insert(groups.end(), std::make_move_iterator(others.begin()), std::make_move_iterator(others.end()));

    // Groups with the same (file, first, last) occurrences are one finding, found by both passes or
    // by two repeats of one pass; the higher bits stay.
    // The key is each occurrence's file number, first and last line: writing the names and the
    // numbers as text was 0.5 s of this repository's 4 s of matching (2026-12-08).
    std::unordered_map<std::string, std::uint32_t> fileIds;
    std::unordered_map<std::string, std::size_t> byPlaces;
    std::vector<SimilarGroup> merged;
    std::string key;
    for (SimilarGroup& group : groups) {
        key.clear();
        for (const SimilarOccurrence& occurrence : group.occurrences) {
            const std::uint32_t place[3] = { fileIds.try_emplace(occurrence.file, static_cast<std::uint32_t>(fileIds.size())).first->second,
                                             static_cast<std::uint32_t>(occurrence.first), static_cast<std::uint32_t>(occurrence.last) };
            key.append(reinterpret_cast<const char*>(place), sizeof place);
        }
        auto [found, fresh] = byPlaces.try_emplace(key, merged.size());
        if (fresh)
            merged.push_back(std::move(group));
        else if (group.bits > merged[found->second].bits)
            merged[found->second] = std::move(group);
    }
    std::sort(merged.begin(), merged.end(), groupBefore);
    return merged;
}

std::vector<SimilarGroup> dropNestedGroups(std::vector<SimilarGroup> groups)
{
    std::sort(groups.begin(), groups.end(), groupBefore);
    // A group nested in a dropped group is nested in whatever dropped that one (more bits again,
    // and the occurrences nest), so only the groups kept so far can hold a later one.
    // Exact midpoint-bucket index: for any interval small = [a, b] of length L = b - a + 1, any
    // interval big with 2 * overlap(big, small) >= L MUST cover mid = (a + b) / 2 (odd L) or at
    // least one of {mid, mid + 1} (even L), because any subinterval avoiding those points has
    // length < L / 2. Checking only the bucket(s) holding mid / mid+1 (plus wide spans > 16
    // buckets) yields the exact same result without an O(G * K) full scan per file.
    constexpr int bucketShift = 6; // 64 lines per bucket
    constexpr int maxBucketsPerSpan = 16;
    struct Span {
        int first;
        int last;
        std::uint32_t group;
    };
    struct FileIndex {
        std::vector<std::vector<Span>> buckets;
        std::vector<Span> wide;
    };
    // An occurrence with its file as a number. Comparing the names for every pair of occurrences
    // was half of this function's 1.2 s on this repository's 54,938 groups (2026-12-08).
    struct Place {
        std::uint32_t file;
        int first;
        int last;
    };

    std::unordered_map<std::string, std::uint32_t> fileIds;
    std::vector<FileIndex> byFile;
    auto fileIdOf = [&](const std::string& file) -> std::uint32_t {
        auto [it, inserted] = fileIds.try_emplace(file, static_cast<std::uint32_t>(byFile.size()));
        if (inserted)
            byFile.emplace_back();
        return it->second;
    };

    std::vector<SimilarGroup> kept;
    kept.reserve(groups.size());
    // The places of kept group g are keptPlaces[keptStart[g]] up to keptPlaces[keptStart[g + 1]].
    std::vector<Place> keptPlaces;
    std::vector<std::size_t> keptStart = { 0 };
    std::vector<Place> places;
    std::vector<std::uint32_t> seenStamp;
    std::uint32_t stamp = 0;
    // The kept groups from tieStart on have the bits of the group in hand (the groups come in
    // falling bits), and a group is nested only in one with more.
    double tieBits = std::numeric_limits<double>::quiet_NaN();
    std::uint32_t tieStart = 0;

    auto holds = [](const Place& big, const Place& small) {
        if (big.file != small.file)
            return false;
        if (big.first <= small.first && small.last <= big.last)
            return true;
        int overlapStart = std::max(big.first, small.first);
        int overlapEnd = std::min(big.last, small.last);
        if (overlapEnd < overlapStart)
            return false;
        int overlap = overlapEnd - overlapStart + 1;
        int smallSpan = small.last - small.first + 1;
        return overlap * 2 >= smallSpan;
    };

    for (SimilarGroup& group : groups) {
        if (group.bits != tieBits) {
            tieBits = group.bits;
            tieStart = static_cast<std::uint32_t>(kept.size());
        }
        places.clear();
        for (const SimilarOccurrence& occurrence : group.occurrences)
            places.push_back(Place{ fileIdOf(occurrence.file), occurrence.first, occurrence.last });
        const Place probe = places[0];
        bool nested = false;
        const FileIndex& fi = byFile[probe.file];
        if (++stamp == 0) {
            std::fill(seenStamp.begin(), seenStamp.end(), 0u);
            stamp = 1;
        }
        const int probeSpan = probe.last - probe.first + 1;
        const int mid = probe.first + (probe.last - probe.first) / 2;
        const int b0 = mid >= 0 ? (mid >> bucketShift) : 0;
        const int b1 = ((probeSpan & 1) == 0 && mid + 1 >= 0) ? ((mid + 1) >> bucketShift) : b0;

        auto checkList = [&](const std::vector<Span>& list) -> bool {
            for (const Span& span : list) {
                if (seenStamp[span.group] == stamp || span.group >= tieStart)
                    continue;
                int overlapStart = std::max(span.first, probe.first);
                int overlapEnd = std::min(span.last, probe.last);
                if (!((span.first <= probe.first && probe.last <= span.last) ||
                      (overlapEnd >= overlapStart && (overlapEnd - overlapStart + 1) * 2 >= probeSpan)))
                    continue;
                seenStamp[span.group] = stamp;
                const auto bigFirst = keptPlaces.begin() + static_cast<std::ptrdiff_t>(keptStart[span.group]);
                const auto bigLast = keptPlaces.begin() + static_cast<std::ptrdiff_t>(keptStart[span.group + 1]);
                bool allHeld = std::all_of(places.begin(), places.end(), [&](const Place& small) {
                    return std::any_of(bigFirst, bigLast, [&](const Place& big) { return holds(big, small); });
                });
                if (allHeld)
                    return true;
            }
            return false;
        };

        if (static_cast<std::size_t>(b0) < fi.buckets.size() && checkList(fi.buckets[static_cast<std::size_t>(b0)]))
            nested = true;
        else if (b1 != b0 && static_cast<std::size_t>(b1) < fi.buckets.size() &&
                 checkList(fi.buckets[static_cast<std::size_t>(b1)]))
            nested = true;
        else if (!fi.wide.empty() && checkList(fi.wide))
            nested = true;
        if (nested)
            continue;
        std::uint32_t gid = static_cast<std::uint32_t>(kept.size());
        kept.push_back(std::move(group));
        seenStamp.push_back(0u);
        keptPlaces.insert(keptPlaces.end(), places.begin(), places.end());
        keptStart.push_back(keptPlaces.size());
        for (const Place& occurrence : places) {
            FileIndex& fi = byFile[occurrence.file];
            int firstBucket = occurrence.first >= 0 ? (occurrence.first >> bucketShift) : 0;
            int lastBucket = occurrence.last >= 0 ? (occurrence.last >> bucketShift) : 0;
            if (lastBucket < firstBucket)
                lastBucket = firstBucket;
            Span span{ occurrence.first, occurrence.last, gid };
            if (lastBucket - firstBucket + 1 > maxBucketsPerSpan) {
                fi.wide.push_back(span);
            } else {
                if (static_cast<std::size_t>(lastBucket) >= fi.buckets.size())
                    fi.buckets.resize(static_cast<std::size_t>(lastBucket) + 1);
                for (int b = firstBucket; b <= lastBucket; ++b)
                    fi.buckets[static_cast<std::size_t>(b)].push_back(span);
            }
        }
    }
    return kept;
}

namespace {

bool occurrenceCovers(const SimilarOccurrence& occurrence, std::string_view file, int first, int last)
{
    // A line of the occurrence lies in the range: the span first..last does not say that.
    if (occurrence.file != file)
        return false;
    auto line = std::lower_bound(occurrence.lines.begin(), occurrence.lines.end(), first);
    return line != occurrence.lines.end() && *line <= last;
}

} // namespace

std::vector<SimilarMatch> coveringGroups(std::span<const SimilarGroup> groups, std::string_view file, int first, int last)
{
    auto covers = [&](const SimilarOccurrence& occurrence) { return occurrenceCovers(occurrence, file, first, last); };
    std::vector<const SimilarGroup*> found;
    for (const SimilarGroup& group : groups)
        if (std::any_of(group.occurrences.begin(), group.occurrences.end(), covers))
            found.push_back(&group);
    std::sort(found.begin(), found.end(), [](const SimilarGroup* a, const SimilarGroup* b) { return groupBefore(*a, *b); });

    std::vector<SimilarMatch> matches;
    for (const SimilarGroup* group : found) {
        SimilarMatch match{ group->bits, group->tokens, {}, {} };
        for (const SimilarOccurrence& occurrence : group->occurrences)
            (covers(occurrence) ? match.here : match.others).push_back(occurrence);
        // A group whose occurrences all lie in the range (a function inlined at two call sites of
        // one function) names nothing else to look at.
        if (!match.others.empty())
            matches.push_back(std::move(match));
    }
    return matches;
}

// --- The command (similar design, "Commands") ---

namespace {

// How much memory one clang-cl compile to IR is assumed to need. Its peak working set compiling
// retro.cpp (the largest unit) to IR was 329 MB in two runs on 2026-10-21 on the development
// machine; 400 MB is that plus about 20%. A knob to re-measure on another machine or after a
// toolchain change, not a limit clang obeys.
constexpr std::uint64_t similarCompileBytes = 400ull * 1024 * 1024;

// The physical memory free now, in bytes, or 0 when the system will not say (which allows one
// worker).
std::uint64_t availablePhysicalBytes()
{
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    return GlobalMemoryStatusEx(&status) ? status.ullAvailPhys : 0;
#else
    std::ifstream meminfo("/proc/meminfo");
    std::string line;
    while (std::getline(meminfo, line))
        if (line.starts_with("MemAvailable:")) {
            std::uint64_t kilobytes = std::strtoull(line.c_str() + 13, nullptr, 10);
            return kilobytes * 1024;
        }
    return 0;
#endif
}

// Workers for jobs compiles: the hardware threads, the jobs, and as many as the free memory holds
// at similarCompileBytes each, but at least one.
int similarWorkers(std::size_t jobs, std::uint64_t availableBytes)
{
    std::uint64_t byMemory = std::max<std::uint64_t>(1, availableBytes / similarCompileBytes);
    std::uint64_t byHardware = std::max(1u, std::thread::hardware_concurrency());
    return static_cast<int>(std::min<std::uint64_t>({ byMemory, byHardware, std::max<std::size_t>(1, jobs) }));
}

std::string similarHelp()
{
    std::string version(clangFormatVersion);
    return "usage: forge similar <file>:<first>-<last> ... [triage options]\n"
           "       forge similar --changed [triage options]\n"
           "       forge similar --base <rev> [triage options]\n"
           "       forge similar --all [triage options]\n"
           "       forge similar --source <one of the four forms above>\n"
           "                     [--top N] [--jobs N] [--no-tests] [--text] [--candidates]\n"
           "       forge similar --like <file>:<first>-<last> ... [--top N]\n"
           "       forge similar --explain <file>:<first>-<last> <file>:<first>-<last>\n"
           "       forge similar --find <query> [--top N] [--lang cpp|js|py]\n"
           "                     [--exclude PAT ...] [--text]\n"
           "       forge similar --help | -h\n"
           "\n"
           "forge similar finds code that does what other code does, under other names,\n"
           "and lets you search existing helpers before writing new ones. For IR modes,\n"
           "each translation unit of compile_commands.json (arguments or command form) is\n"
           "compiled to LLVM IR with the pinned clang " +
           version +
           ", twice (as built, and with\n"
           "-fno-inline), and read as canonical tokens, in which names, constants (integer\n"
           "and floating-point) and block order are gone, and a library call inlined into\n"
           "the code is one token. Canonical tokens are cached in compact binary form under\n"
           "build/similar/*.tok. Corpus-wide IR-BPE idiom compression discounts ubiquitous\n"
           "boilerplate (e.g. fluent serializer chains and error returns) while keeping\n"
           "rare clones at full weight. Every entry of a source listed more than once in\n"
           "the database is compiled; a place several entries compile is one occurrence.\n" +
           std::string(codeLoadsHelp) +
           "\n"
           "  <file>:<first>-<last>  query: for each range, the groups with an occurrence\n"
           "                         on one of its lines, best first, each with the\n"
           "                         occurrences on those lines (here) and the others.\n"
           "  --changed              query on the lines changed since HEAD, and on\n"
           "                         untracked C/C++ files whole, as forge format\n"
           "                         selects them. A changed file that is not a unit in\n"
           "                         the database (a header) is noted on stderr and\n"
           "                         skipped.\n"
           "  --base <rev>           match added or modified lines in <rev>...HEAD against\n"
           "                         existing code. Requires a clean tracked checkout and\n"
           "                         one local merge base; no fetch.\n"
           "  --all                  audit: every group, best first, except groups\n"
           "                         subsumed by a stronger group.\n"
           "  --source               with a range, --changed, --base or --all: copies\n"
           "                         on the parser's trees, with no compile and no\n"
           "                         database (see \"--source\" below).\n"
           "  --like <range> ...     function-level IDF-weighted IR shingle similarity\n"
           "                         (catches edited, reordered, and loop-skeleton\n"
           "                         clones even when exact runs break).\n"
           "  --explain <a> <b>      align two source and canonical IR ranges and\n"
           "                         report extraction evidence, advisory parameters,\n"
           "                         and estimates before helper or call overhead.\n"
           "  --find <query>         search existing functions of C/C++ sources and\n"
           "                         headers, JS/TS and Python; no compile needed.\n"
           "                         First the functions whose name the query, spaces\n"
           "                         removed, matches: exact, prefix, substring, then\n"
           "                         in-order subsequence (one word, 3+ characters), by\n"
           "                         fewest gaps, earliest start, shortest name; then\n"
           "                         misspellings (1 edit from 4 characters, 2 from 8;\n"
           "                         a swap of neighbours is one edit), fewest first.\n"
           "                         Then the rest by BM25 over names, comments,\n"
           "                         signatures (parameter and return types) and\n"
           "                         calls: functions outside test code first (by\n"
           "                         path: test/ or tests/ directories, test_*,\n"
           "                         *_test.*, *.test.* files and the like), then\n"
           "                         those matching a query word before those\n"
           "                         matching only its synonyms. A request's filler\n"
           "                         words (need, routine, into) are left out while\n"
           "                         another word remains; a word and its synonyms\n"
           "                         in forge's thesaurus (read, load, slurp) count\n"
           "                         once, by the best one a function has; a word no\n"
           "                         function has nor the thesaurus lists is scored\n"
           "                         as its nearest misspelling. stderr and the JSON\n"
           "                         (\"dropped\", \"expanded\", \"corrected\") say each.\n"
           "                         Each result lists the query's concepts (a word\n"
           "                         and its synonyms) BM25 found in it, \"matched\",\n"
           "                         and those it did not, \"missing\"; \"coverage\" is\n"
           "                         the matched concepts' share of the query's BM25\n"
           "                         inverse document frequencies, 0 to 1, so a rare\n"
           "                         word counts most. \"unmatched\" (and stderr) lists\n"
           "                         the concepts no function has. A best result that\n"
           "                         misses a word the request turns on is weak: no\n"
           "                         rule or cutoff decides it (README, --find).\n"
           "                         A C/C++ definition gets \"declared\" (file, line,\n"
           "                         comment): the one declaration that fits its name,\n"
           "                         class and parameter types; its comment is searched\n"
           "                         too, but not counted in the function's length.\n"
           "                         Each file's functions are kept in\n"
           "                         build/similar/functions.index and re-read when\n"
           "                         its size or time changes, or when it was\n"
           "                         modified within 2 s of the index being written.\n"
           "  --top N                cap results for --find or --like (1..10000,\n"
           "                         default 10).\n"
           "  --lang cpp|js|py       restrict --find to one language family.\n"
           "  --exclude PAT          skip files/directories matching a gitignore glob\n"
           "                         in --find; repeatable.\n"
           "  --text                 with --find: one line per function, <file>:<line>:\n"
           "                         <signature>  [<match> <coverage> missing <words>].\n"
           "  --compile-commands P   explicit compile_commands.json path or directory\n"
           "                         (otherwise checks repo root, cwd, and build/).\n"
           "\n"
           "triage options (exact clone modes only):\n"
           "  --top N         show at most N rows across the whole run (0 for counts only).\n"
           "  --min-bits N    keep scores at least N (nonnegative, decimals allowed).\n"
           "  --cross-file    keep only groups spanning more than one file.\n"
           "  --no-tests      drop groups that lie entirely in test code, told by path as\n"
           "                  --find tells it. A group with a place outside it stays, and\n"
           "                  --text shows that place.\n"
           "  --text          show ranked rows with two locations each and a count summary.\n"
           "Triage reports total (after filters, before --top), returned, and truncated.\n"
           "\n"
           "--source finds duplicated code in the C and C++ files of the working directory's\n"
           "repository on the parser's trees, with no compile, and writes it as groups of\n"
           "copies (entries), best first.\n"
           "\n"
           "Files: every C and C++ file of the repository, headers too (.c .cc .cpp .cxx .h\n"
           ".hh .hpp .hxx .inl; those git tracks, or outside git those below the top that no\n"
           ".gitignore names, which a line on stderr then says), each a unit read with the\n"
           "files it includes, as forge tokens reads it: with its entry's include\n"
           "directories, macros and language when a compile_commands.json at the top lists\n"
           "it (a gcc command's gcc outside the repository is run with -E -v on empty input\n"
           "to ask its include directories, one inside it never; nothing is compiled), else\n"
           "with the platform's installed headers, a line on stderr naming any not found.\n"
           "A function two units read is taken once; one in a file outside the repository\n"
           "(a system header, a project beside it) is left out. A unit is read again for\n"
           "the arms of its own file's #if conditionals that the configuration does not\n"
           "take, so a copy in such an arm is found; FORGE_CONFIGURED_ARMS set reads the\n"
           "configuration's arms only.\n"
           "\n"
           "Units: functions, lambdas, compound statements of 20 tokens or more and at most\n"
           "85% of the block they lie in; and, read from each file's text as written\n"
           "(nothing expanded, both sides of every #if), macro definitions, #if and #elif\n"
           "conditions, and declarations with an initialiser at file scope (a namespace or\n"
           "extern \"C\" block too) of at most 512 tokens (a longer one is an initialiser\n"
           "table), each of 12 tokens or more and a statement at each ;.\n"
           "Alphabets: shape (keywords, punctuators with the parser's roles, literal\n"
           "classes, names numbered by first appearance) and exact (spellings); a macro call\n"
           "that expands to nothing is one token of its name and arguments. Search: 12-token\n"
           "windows winnowed over 5, in an inverted index, bodies equal in shape collapsed\n"
           "first. Refine: anchors under one renaming, containment each way; a pair passes\n"
           "at 30 anchored tokens or half of the smaller unit. Groups: around a medoid, each\n"
           "copy compared with it: identical, renamed (names mapped one to one, nothing else\n"
           "differs) or edited; a copy of another part of the medoid than the group shows is\n"
           "edited. Two expansions of one macro, or one call site read twice, are not\n"
           "copies.\n"
           "\n"
           "Copies: whole statements, balanced in brackets, on both sides. Code left out:\n"
           "vendored (a directory named third_party, vendor, external, deps and the like, a\n"
           "submodule .gitmodules declares, or a file whose head says it is a version or\n"
           "copy of another file) and generated (a generator's mark naming the file in its\n"
           "head); each such file is named in the JSON summary.\n"
           "\n"
           "Another project's code by its head comment is matched in a lane of its own (JSON\n"
           "summary \"credited\", each file with its mark): origin, a \"taken from\", \"copied\n"
           "from\", \"adapted from\", \"ported from\" or like phrase followed on its line by a\n"
           "URL or a C or C++ file the repository does not hold; part of, \"this file is part\n"
           "of X\" or \"license agreement for X\"; version, a first comment line \"X vN.N\" or \"X\n"
           "version N.N\"; for X not the repository's folder name. holder, a license header\n"
           "whose copyright holder heads two or more files in one directory below the top,\n"
           "the only holder there, not named in the top's license file; named, every file\n"
           "under a directory named as the project two or more marked files under it name\n"
           "(opencv2 for OpenCV). These marks also mark some code a repository's own project\n"
           "wrote, so such code is ranked lower, never left out.\n"
           "\n"
           "Ranking: lanes first (production; then copies only in tests, example programs,\n"
           "other projects' code, or different programs, files that each define main; then\n"
           "groups that save under 30 tokens, copies of fewer than 4 statements (counted by\n"
           "where they end: a for or an if and the one statement it holds are one, a ;\n"
           "inside parentheses ends none), or intended C++ pairs: a const and a non-const\n"
           "accessor, the copy or move constructor and the copy or move assignment of one\n"
           "class, or explicit specialisations of one template, never functions named as\n"
           "twins such as _cpu and _gpu, 1D and 2D), then kind (identical, renamed, edited),\n"
           "then the share of anchored tokens equal in spelling (of the bodies: a copy of a\n"
           "whole function is shown from its declaration, and declarations spelled apart are\n"
           "named after the share), then size (tokens written inside the function: a macro's\n"
           "definition is not counted). An example program is a file under a directory named\n"
           "example, sample, demo or tutorial (or a plural), or whose file name's stem holds\n"
           "one of those words, split at other characters, between letters and digits and at\n"
           "a capital that starts a word (imgui_demo.cpp, sample_1.cpp,\n"
           "TinyAudioExample.cpp; not resample.c, but also sample.c that samples). A test,\n"
           "example or other project's file is never the copy to keep when production code\n"
           "holds one. Two copies in one function that together span one list, simple\n"
           "sibling statements each the next written again with other names (a list of calls\n"
           "on different fields, rows of a builder chain), are the list cut in two: the\n"
           "later is left out and counted (JSON summary \"splitLists\"). A group whose copies\n"
           "lie each inside a different copy of a larger group, or overlap different copies\n"
           "of it, is left out. A group between the same files as a higher one (in one file,\n"
           "the same functions), or with a copy that overlaps one of the higher one's by\n"
           "half of each, is listed under it, marked +. A group whose copy a comment admits\n"
           "to (\"copied from\", \"is a copy of\", \"duplicate of\", \"same code as\", \"keep in\n"
           "sync\" and the like, in the comment block just above a copy or inside it) keeps\n"
           "its place, marked \"acknowledged in a comment\" (JSON \"acknowledged\").\n"
           "\n"
           "--all lists every entry; a range, --changed (the lines changed since HEAD, and\n"
           "untracked files whole) and --base <rev> (the lines <rev>...HEAD added or\n"
           "modified; a clean checkout and one merge base) list the entries with a copy on\n"
           "those lines, each with all its copies; with no such lines nothing is parsed.\n"
           "Options:\n"
           "  --top N       the entries written (default 20, 0 for all); \"total\" in the\n"
           "                summary counts them before the cap, \"returned\" after\n"
           "  --jobs N      threads, 1..256 (default: one per hardware thread); the output\n"
           "                does not depend on it\n"
           "  --no-tests    leave out entries whose copies are all in test files\n"
           "  --text        lines for a reader instead of JSON: each entry numbered, its\n"
           "                kind, copies, tokens and share spelled alike, then each copy's\n"
           "                file and lines\n"
           "  --candidates  with JSON, also every pair of whole bodies the search proposed\n"
           "The JSON: \"groups\" (each \"lane\", \"kind\", \"share\", \"tokens\", \"saving\",\n"
           "\"acknowledged\", \"members\" and \"related\") and \"summary\" (the counts and seconds\n"
           "of each stage).\n"
           "\n"
           "IR modes need git, compile_commands.json at the repository root, and\n"
           "clang-cl / clang / clang++ " +
           version +
           ".\n"
           "stdout: one line of compact JSON unless --text is used. Each --find result\n"
           "has \"match\": exact, prefix, substring, subsequence, typo (with \"distance\")\n"
           "or bm25, \"coverage\", \"matched\", \"missing\", and \"test\": whether its file\n"
           "is test code. Name and typo results carry the same concept facts, but their\n"
           "evidence is the name.\n"
           "stderr: progress and errors.\n"
           "Exit 0 when the query ran; 2 for an argument, a missing or unreadable\n"
           "database, or a unit that did not compile (it is named with clang's first\n"
           "error; the other units are still matched and printed). There is no exit 1.\n";
}

} // namespace

// Windows paths such as C:\a.cpp:1-2 split at the last ':'.
std::expected<SimilarQuery, std::string> parseQuery(std::string_view argument)
{
    std::string where = std::string(argument) + ": ";
    std::size_t colon = argument.rfind(':');
    if (colon == std::string_view::npos || colon == 0)
        return std::unexpected(where + "expected <file>:<first>-<last>");
    std::string_view range = argument.substr(colon + 1);
    std::size_t dash = range.find('-');
    auto number = [](std::string_view text) -> std::optional<int> {
        int value = 0;
        auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (text.empty() || error != std::errc() || end != text.data() + text.size())
            return std::nullopt;
        return value;
    };
    std::optional<int> first = dash == std::string_view::npos ? std::nullopt : number(range.substr(0, dash));
    std::optional<int> last = dash == std::string_view::npos ? std::nullopt : number(range.substr(dash + 1));
    if (!first || !last)
        return std::unexpected(where + "expected <file>:<first>-<last>, with whole numbers");
    if (*first < 1)
        return std::unexpected(where + "lines start at 1");
    if (*first > *last)
        return std::unexpected(where + "the first line is after the last");
    return SimilarQuery{ std::string(argument.substr(0, colon)), *first, *last };
}

namespace {

// What compiling one unit in one pass gave.
struct PassResult {
    std::vector<IrFunction> functions;
    std::vector<std::string> resolvedDeps;
    std::string error;
    bool fromCache = false;
    std::uint64_t tokenFingerprint = 0;
    std::uint32_t tokenCount = 0;
};

std::uint64_t hashFunctions(std::span<const IrFunction> functions)
{
    Hasher hash;
    for (const IrFunction& function : functions) {
        hash.add(function.tokens.size());
        for (const IrToken& token : function.tokens) {
            hash.add(token.text);
            hash.add(static_cast<std::uint64_t>(token.line));
        }
    }
    return hash.value;
}

std::uint32_t countFunctionTokens(std::span<const IrFunction> functions)
{
    std::size_t total = 0;
    for (const IrFunction& function : functions)
        total += function.tokens.size();
    return static_cast<std::uint32_t>(std::min<std::size_t>(total, UINT32_MAX));
}

void appendU64(std::string& out, std::uint64_t v)
{
    appendU32(out, static_cast<std::uint32_t>(v & 0xffffffffu));
    appendU32(out, static_cast<std::uint32_t>(v >> 32));
}

bool readU64(std::string_view data, std::size_t& pos, std::uint64_t& out)
{
    std::uint32_t lo = 0, hi = 0;
    if (!readU32(data, pos, lo) || !readU32(data, pos, hi))
        return false;
    out = (static_cast<std::uint64_t>(hi) << 32) | lo;
    return true;
}

void appendStr(std::string& out, std::string_view s)
{
    appendU32(out, static_cast<std::uint32_t>(s.size()));
    out.append(s);
}

bool readStr(std::string_view data, std::size_t& pos, std::string& out)
{
    std::uint32_t len = 0;
    if (!readU32(data, pos, len) || pos + len > data.size())
        return false;
    out.assign(data.data() + pos, len);
    pos += len;
    return true;
}

// Bump the format tag when the exact matcher, scorer, or occurrence selection changes.
constexpr std::string_view cloneIndexTag = "FSG3";
constexpr std::string_view shingleIndexTag = "FSS1";
constexpr std::string_view manifestTag = "FSM1";
constexpr std::size_t cloneIndexMaxBytes = 64 * 1024 * 1024;

std::string checksum(std::string_view bytes)
{
    Hasher hash;
    hash.add(bytes);
    return hash.hex();
}

void writeAtomicIndexFile(std::string_view path, std::string_view bytes)
{
    (void)writeFileAtomically(path, bytes);
}

std::string corpusFingerprintHex(std::span<const DatabaseUnit> units, std::span<const PassResult> passes)
{
    Hasher hash;
    for (std::size_t u = 0; u < units.size(); ++u) {
        hash.add(units[u].file);
        hash.add(passes[2 * u].tokenFingerprint);
        hash.add(passes[2 * u + 1].tokenFingerprint);
    }
    return hash.hex();
}

std::string cloneIndexKey(std::span<const DatabaseUnit> units, std::span<const PassResult> passes)
{
    return std::string(cloneIndexTag) + corpusFingerprintHex(units, passes);
}

std::string shingleIndexKey(std::span<const DatabaseUnit> units, std::span<const PassResult> passes)
{
    return std::string(shingleIndexTag) + corpusFingerprintHex(units, passes);
}

// Reads only the compact pre-deduped --all section at the front of groups.index.
std::optional<std::vector<SimilarGroup>> readCloneIndexAll(std::string_view path, std::string_view key,
                                                           std::span<const DatabaseUnit> units)
{
    std::error_code ec;
    auto fileSize = std::filesystem::file_size(pathFromUtf8(path), ec);
    if (ec || fileSize < key.size() + 8 + 16 || fileSize > cloneIndexMaxBytes)
        return std::nullopt;
    std::ifstream in(pathFromUtf8(path), std::ios::binary);
    if (!in)
        return std::nullopt;
    std::string header(key.size() + 8, '\0');
    if (!in.read(header.data(), static_cast<std::streamsize>(header.size())))
        return std::nullopt;
    if (std::string_view(header).substr(0, key.size()) != key)
        return std::nullopt;
    std::size_t hpos = key.size();
    std::uint32_t allBytes = 0, rawBytes = 0;
    if (!readU32(header, hpos, allBytes) || !readU32(header, hpos, rawBytes) || allBytes < 20 || rawBytes < 20 ||
        static_cast<std::uint64_t>(header.size()) + allBytes + rawBytes != fileSize)
        return std::nullopt;

    std::string section(allBytes, '\0');
    if (!in.read(section.data(), static_cast<std::streamsize>(section.size())))
        return std::nullopt;
    std::string_view payload(section.data(), section.size() - 16);
    std::string_view digest(section.data() + section.size() - 16, 16);
    Hasher h;
    h.add(header);
    h.add(payload);
    if (h.hex() != digest)
        return std::nullopt;

    std::size_t pos = 0;
    std::uint32_t count = 0;
    if (!readU32(payload, pos, count) || count > (payload.size() - pos) / 16)
        return std::nullopt;
    std::vector<SimilarGroup> groups;
    groups.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t lo = 0, hi = 0, tokens = 0, places = 0;
        if (!readU32(payload, pos, lo) || !readU32(payload, pos, hi) || !readU32(payload, pos, tokens) ||
            !readU32(payload, pos, places) || tokens < similarMinTokens || tokens > INT_MAX ||
            places < 2 || places > (payload.size() - pos) / 12)
            return std::nullopt;
        double bits = std::bit_cast<double>((static_cast<std::uint64_t>(hi) << 32) | lo);
        if (!std::isfinite(bits) || bits < 0)
            return std::nullopt;
        SimilarGroup group{ bits, static_cast<int>(tokens), {} };
        group.occurrences.reserve(places);
        for (std::uint32_t p = 0; p < places; ++p) {
            std::uint32_t unit = 0, first = 0, last = 0;
            if (!readU32(payload, pos, unit) || unit >= units.size() || !readU32(payload, pos, first) ||
                !readU32(payload, pos, last) || first == 0 || last < first || last > INT_MAX)
                return std::nullopt;
            group.occurrences.push_back({ units[unit].file, static_cast<int>(first), static_cast<int>(last), {} });
        }
        groups.push_back(std::move(group));
    }
    if (pos != payload.size())
        return std::nullopt;
    return groups;
}

// Reads the raw section of groups.index; when wantedUnits is non-empty, skips materializing groups
// that have no occurrence in any wanted unit.
std::optional<std::vector<SimilarGroup>> readCloneIndexRaw(std::string_view path, std::string_view key,
                                                           std::span<const DatabaseUnit> units,
                                                           const std::vector<std::uint8_t>* wantedUnits = nullptr)
{
    std::error_code ec;
    auto fileSize = std::filesystem::file_size(pathFromUtf8(path), ec);
    if (ec || fileSize < key.size() + 8 + 40 || fileSize > cloneIndexMaxBytes)
        return std::nullopt;
    std::ifstream in(pathFromUtf8(path), std::ios::binary);
    if (!in)
        return std::nullopt;
    std::string header(key.size() + 8, '\0');
    if (!in.read(header.data(), static_cast<std::streamsize>(header.size())))
        return std::nullopt;
    if (std::string_view(header).substr(0, key.size()) != key)
        return std::nullopt;
    std::size_t hpos = key.size();
    std::uint32_t allBytes = 0, rawBytes = 0;
    if (!readU32(header, hpos, allBytes) || !readU32(header, hpos, rawBytes) || allBytes < 20 || rawBytes < 20 ||
        static_cast<std::uint64_t>(header.size()) + allBytes + rawBytes != fileSize)
        return std::nullopt;

    in.seekg(static_cast<std::streamoff>(header.size() + allBytes), std::ios::beg);
    std::string section(rawBytes, '\0');
    if (!in.read(section.data(), static_cast<std::streamsize>(section.size())))
        return std::nullopt;
    std::string_view payload(section.data(), section.size() - 16);
    std::string_view digest(section.data() + section.size() - 16, 16);
    Hasher h;
    h.add(key);
    h.add(payload);
    if (h.hex() != digest)
        return std::nullopt;

    std::size_t pos = 0;
    std::uint32_t count = 0;
    if (!readU32(payload, pos, count) || count > (payload.size() - pos) / 20)
        return std::nullopt;
    std::vector<SimilarGroup> groups;
    groups.reserve(wantedUnits ? std::min<std::size_t>(count, 4096) : count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t groupBytes = 0;
        if (!readU32(payload, pos, groupBytes) || groupBytes < 16 || pos + groupBytes > payload.size())
            return std::nullopt;
        std::size_t groupEnd = pos + groupBytes;
        std::uint32_t lo = 0, hi = 0, tokens = 0, places = 0;
        if (!readU32(payload, pos, lo) || !readU32(payload, pos, hi) || !readU32(payload, pos, tokens) ||
            !readU32(payload, pos, places) || tokens < similarMinTokens || tokens > INT_MAX ||
            places < 2 || pos + static_cast<std::size_t>(places) * 4 > groupEnd)
            return std::nullopt;
        double bits = std::bit_cast<double>((static_cast<std::uint64_t>(hi) << 32) | lo);
        if (!std::isfinite(bits) || bits < 0)
            return std::nullopt;
        std::size_t unitListPos = pos;
        bool relevant = (wantedUnits == nullptr);
        for (std::uint32_t p = 0; p < places; ++p) {
            std::uint32_t unit = 0;
            if (!readU32(payload, pos, unit) || unit >= units.size())
                return std::nullopt;
            if (wantedUnits != nullptr && (*wantedUnits)[unit])
                relevant = true;
        }
        if (!relevant) {
            pos = groupEnd;
            continue;
        }
        SimilarGroup group{ bits, static_cast<int>(tokens), {} };
        group.occurrences.reserve(places);
        for (std::uint32_t p = 0; p < places; ++p) {
            std::uint32_t unit = 0, lineCount = 0;
            std::size_t uPos = unitListPos + static_cast<std::size_t>(p) * 4;
            if (!readU32(payload, uPos, unit) || !readU32(payload, pos, lineCount) ||
                lineCount == 0 || pos + static_cast<std::size_t>(lineCount) * 4 > groupEnd)
                return std::nullopt;
            std::vector<int> lines;
            lines.reserve(lineCount);
            std::uint32_t previous = 0;
            for (std::uint32_t l = 0; l < lineCount; ++l) {
                std::uint32_t line = 0;
                if (!readU32(payload, pos, line) || line <= previous || line > INT_MAX)
                    return std::nullopt;
                lines.push_back(static_cast<int>(line));
                previous = line;
            }
            group.occurrences.push_back({ units[unit].file, lines.front(), lines.back(), std::move(lines) });
        }
        if (pos != groupEnd)
            return std::nullopt;
        groups.push_back(std::move(group));
    }
    if (pos != payload.size())
        return std::nullopt;
    return groups;
}

void saveCloneIndex(std::string_view path, const std::string& key, std::span<const DatabaseUnit> units,
                    std::span<const SimilarGroup> rawGroups, std::span<const SimilarGroup> allGroups)
{
    std::unordered_map<std::string_view, std::uint32_t> unitIds;
    for (std::size_t u = 0; u < units.size(); ++u)
        unitIds.try_emplace(units[u].file, static_cast<std::uint32_t>(u));
    if (rawGroups.size() > cloneIndexMaxBytes / 24 || allGroups.size() > cloneIndexMaxBytes / 16)
        return;

    std::string allPayload;
    allPayload.reserve(allGroups.size() * 48 + 32);
    appendU32(allPayload, static_cast<std::uint32_t>(allGroups.size()));
    for (const SimilarGroup& group : allGroups) {
        if (group.occurrences.size() > cloneIndexMaxBytes / 12 || allPayload.size() + 32 > cloneIndexMaxBytes)
            return;
        std::uint64_t bits = std::bit_cast<std::uint64_t>(group.bits);
        appendU32(allPayload, static_cast<std::uint32_t>(bits));
        appendU32(allPayload, static_cast<std::uint32_t>(bits >> 32));
        appendU32(allPayload, static_cast<std::uint32_t>(group.tokens));
        appendU32(allPayload, static_cast<std::uint32_t>(group.occurrences.size()));
        for (const SimilarOccurrence& occurrence : group.occurrences) {
            appendU32(allPayload, unitIds.at(occurrence.file));
            appendU32(allPayload, static_cast<std::uint32_t>(occurrence.first));
            appendU32(allPayload, static_cast<std::uint32_t>(occurrence.last));
        }
    }

    std::string rawPayload;
    rawPayload.reserve(rawGroups.size() * 96 + 32);
    appendU32(rawPayload, static_cast<std::uint32_t>(rawGroups.size()));
    for (const SimilarGroup& group : rawGroups) {
        if (group.occurrences.size() > cloneIndexMaxBytes / 12)
            return;
        std::size_t groupBytes = 16 + group.occurrences.size() * 8;
        for (const SimilarOccurrence& occurrence : group.occurrences) {
            if (occurrence.lines.size() > cloneIndexMaxBytes / 4)
                return;
            groupBytes += occurrence.lines.size() * 4;
        }
        if (groupBytes > UINT32_MAX || allPayload.size() + rawPayload.size() + groupBytes + 128 > cloneIndexMaxBytes)
            return;
        appendU32(rawPayload, static_cast<std::uint32_t>(groupBytes));
        std::uint64_t bits = std::bit_cast<std::uint64_t>(group.bits);
        appendU32(rawPayload, static_cast<std::uint32_t>(bits));
        appendU32(rawPayload, static_cast<std::uint32_t>(bits >> 32));
        appendU32(rawPayload, static_cast<std::uint32_t>(group.tokens));
        appendU32(rawPayload, static_cast<std::uint32_t>(group.occurrences.size()));
        for (const SimilarOccurrence& occurrence : group.occurrences)
            appendU32(rawPayload, unitIds.at(occurrence.file));
        for (const SimilarOccurrence& occurrence : group.occurrences) {
            appendU32(rawPayload, static_cast<std::uint32_t>(occurrence.lines.size()));
            for (int line : occurrence.lines)
                appendU32(rawPayload, static_cast<std::uint32_t>(line));
        }
    }

    std::string header = key;
    appendU32(header, static_cast<std::uint32_t>(allPayload.size() + 16));
    appendU32(header, static_cast<std::uint32_t>(rawPayload.size() + 16));

    Hasher allHash;
    allHash.add(header);
    allHash.add(allPayload);
    std::string allDigest = allHash.hex();

    Hasher rawHash;
    rawHash.add(key);
    rawHash.add(rawPayload);
    std::string rawDigest = rawHash.hex();

    std::string bytes;
    bytes.reserve(header.size() + allPayload.size() + 16 + rawPayload.size() + 16);
    bytes.append(header);
    bytes.append(allPayload);
    bytes.append(allDigest);
    bytes.append(rawPayload);
    bytes.append(rawDigest);
    if (bytes.size() <= cloneIndexMaxBytes)
        writeAtomicIndexFile(path, bytes);
}

// Persistent validation manifest: avoids re-opening 48 .d/.key/.tok files and re-hashing untouched
// external system headers when the compilation database and workspace are unchanged.
struct CorpusManifestResult {
    std::vector<PassResult> passes; // tokenFingerprint + tokenCount filled; functions empty
};

std::optional<CorpusManifestResult> validateCorpusManifest(std::string_view path, std::string_view root,
                                                           std::span<const DatabaseUnit> units)
{
    std::error_code ec;
    auto fileSize = std::filesystem::file_size(pathFromUtf8(path), ec);
    if (ec || fileSize < 32 || fileSize > cloneIndexMaxBytes)
        return std::nullopt;
    auto raw = readFile(path);
    if (!raw || raw->size() < 32 || std::string_view(*raw).substr(0, 4) != manifestTag)
        return std::nullopt;
    std::string_view bytes(raw->data(), raw->size() - 16);
    std::string_view digest(raw->data() + raw->size() - 16, 16);
    if (checksum(bytes) != digest)
        return std::nullopt;

    std::size_t pos = 4;
    std::uint32_t tokVersion = 0;
    std::uint64_t savedTimeU = 0, racyWindowU = 0;
    if (!readU32(bytes, pos, tokVersion) || tokVersion != similarTokenFormatVersion ||
        !readU64(bytes, pos, savedTimeU) || !readU64(bytes, pos, racyWindowU))
        return std::nullopt;
    const std::int64_t savedTimeTicks = static_cast<std::int64_t>(savedTimeU);
    const std::int64_t racyWindowTicks = static_cast<std::int64_t>(racyWindowU);
    const std::int64_t racyCutoff = savedTimeTicks - racyWindowTicks;

    // 1. Verify pinned clang driver binaries are unchanged.
    std::uint32_t driverCount = 0;
    if (!readU32(bytes, pos, driverCount) || driverCount == 0 || driverCount > 16)
        return std::nullopt;
    for (std::uint32_t i = 0; i < driverCount; ++i) {
        std::string driverPath;
        std::uint64_t expectedSize = 0, expectedMtimeU = 0;
        if (!readStr(bytes, pos, driverPath) || !readU64(bytes, pos, expectedSize) || !readU64(bytes, pos, expectedMtimeU))
            return std::nullopt;
        FileStatMeta meta = statFileMeta(driverPath);
        if (!meta.exists || meta.size != expectedSize || meta.mtimeTicks != static_cast<std::int64_t>(expectedMtimeU))
            return std::nullopt;
    }

    // 2. Verify compile_commands.json units and arguments match exactly.
    std::uint32_t unitCount = 0;
    if (!readU32(bytes, pos, unitCount) || unitCount != units.size())
        return std::nullopt;
    CorpusManifestResult out;
    out.passes.resize(units.size() * 2);
    for (std::size_t u = 0; u < units.size(); ++u) {
        std::string file, dir;
        std::uint32_t argCount = 0;
        if (!readStr(bytes, pos, file) || !readStr(bytes, pos, dir) || !readU32(bytes, pos, argCount))
            return std::nullopt;
        if (file != units[u].file || dir != units[u].command.directory || argCount != units[u].command.arguments.size())
            return std::nullopt;
        for (std::uint32_t a = 0; a < argCount; ++a) {
            std::string arg;
            if (!readStr(bytes, pos, arg) || arg != units[u].command.arguments[a])
                return std::nullopt;
        }
        for (std::size_t pass = 0; pass < 2; ++pass) {
            std::uint64_t fp = 0;
            std::uint32_t tc = 0;
            if (!readU64(bytes, pos, fp) || !readU32(bytes, pos, tc))
                return std::nullopt;
            out.passes[2 * u + pass].fromCache = true;
            out.passes[2 * u + pass].tokenFingerprint = fp;
            out.passes[2 * u + pass].tokenCount = tc;
        }
    }

    // 3. Parse unique dependency files and validate them (repo files and racy-window files always
    // content-hashed; untouched external headers verified by size + mtime).
    struct ManifestFile {
        std::string path;
        std::uint64_t size = 0;
        std::int64_t mtimeTicks = 0;
        std::uint64_t contentHash = 0;
        bool isUnderRepo = true;
    };
    std::uint32_t fileCount = 0;
    if (!readU32(bytes, pos, fileCount) || fileCount > 500000)
        return std::nullopt;
    std::vector<ManifestFile> files(fileCount);
    for (std::uint32_t i = 0; i < fileCount; ++i) {
        std::uint64_t mtU = 0;
        std::uint32_t flags = 0;
        if (!readStr(bytes, pos, files[i].path) || !readU64(bytes, pos, files[i].size) || !readU64(bytes, pos, mtU) ||
            !readU64(bytes, pos, files[i].contentHash) || !readU32(bytes, pos, flags))
            return std::nullopt;
        files[i].mtimeTicks = static_cast<std::int64_t>(mtU);
        files[i].isUnderRepo = (flags != 0) || isPathUnderRoot(files[i].path, root);
    }

    // 4. Parse lowered component set and directory listings.
    std::uint32_t compCount = 0;
    if (!readU32(bytes, pos, compCount) || compCount > 500000)
        return std::nullopt;
    std::set<std::string> allComponents;
    for (std::uint32_t i = 0; i < compCount; ++i) {
        std::string comp;
        if (!readStr(bytes, pos, comp))
            return std::nullopt;
        allComponents.insert(std::move(comp));
    }

    struct ManifestDir {
        std::string path;
        bool filtered = false;
        std::uint64_t listingHash = 0;
    };
    std::uint32_t dirCount = 0;
    if (!readU32(bytes, pos, dirCount) || dirCount > 100000)
        return std::nullopt;
    std::vector<ManifestDir> dirs(dirCount);
    for (std::uint32_t i = 0; i < dirCount; ++i) {
        std::uint32_t filt = 0;
        if (!readStr(bytes, pos, dirs[i].path) || !readU32(bytes, pos, filt) || !readU64(bytes, pos, dirs[i].listingHash))
            return std::nullopt;
        dirs[i].filtered = (filt != 0);
    }
    if (pos != bytes.size())
        return std::nullopt;

    // Validate all files in parallel, aborting early on first mismatch.
    std::atomic<bool> ok{ true };
    std::atomic<std::size_t> nextFile{ 0 };
    unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    std::size_t workers = files.size() >= 32 ? std::min<std::size_t>(hw, 8) : 1;
    auto checkFiles = [&] {
        for (std::size_t i = nextFile++; i < files.size() && ok.load(std::memory_order_relaxed); i = nextFile++) {
            const ManifestFile& mf = files[i];
            FileStatMeta meta = statFileMeta(mf.path);
            if (!meta.exists) {
                ok.store(false, std::memory_order_relaxed);
                return;
            }
            bool mustHash = mf.isUnderRepo || meta.size != mf.size || meta.mtimeTicks != mf.mtimeTicks ||
                            meta.mtimeTicks >= racyCutoff || mf.mtimeTicks >= racyCutoff;
            if (mustHash) {
                auto contents = readFile(mf.path);
                if (!contents) {
                    ok.store(false, std::memory_order_relaxed);
                    return;
                }
                Hasher h;
                h.add(*contents);
                if (h.value != mf.contentHash) {
                    ok.store(false, std::memory_order_relaxed);
                    return;
                }
            }
        }
    };
    std::vector<std::thread> threads;
    for (std::size_t w = 1; w < workers; ++w)
        threads.emplace_back(checkFiles);
    checkFiles();
    for (std::thread& t : threads)
        t.join();
    if (!ok.load(std::memory_order_relaxed))
        return std::nullopt;

    // Always re-list every unique directory to catch newly dropped shadowing headers.
    for (const ManifestDir& md : dirs) {
        CachedDirListing listing = readDirectoryListing(md.path);
        Hasher h;
        hashCachedDirectoryListing(h, md.path, listing, md.filtered ? &allComponents : nullptr);
        if (h.value != md.listingHash)
            return std::nullopt;
    }
    return out;
}

void saveCorpusManifest(std::string_view path, std::string_view root, std::int64_t savedTimeTicks,
                        std::span<const std::string> clangs, std::span<const DatabaseUnit> units,
                        std::span<const PassResult> passes, ValidationCache& cache)
{
    std::vector<std::string> uniqueDrivers;
    for (const std::string& c : clangs)
        if (!c.empty() && std::find(uniqueDrivers.begin(), uniqueDrivers.end(), c) == uniqueDrivers.end())
            uniqueDrivers.push_back(c);
    if (uniqueDrivers.empty())
        return;

    // One scope over every unit's dependencies: a superset of each unit's own components, so the
    // manifest invalidates whenever any unit's cache key would.
    std::set<std::string> uniqueDepFiles;
    std::set<std::string> includeDirs;
    ShadowScope scope;
    for (std::size_t u = 0; u < units.size(); ++u) {
        for (const std::string& d : extractIncludeDirectories(units[u].command, units[u].command.directory))
            includeDirs.insert(d);
        for (std::size_t pass = 0; pass < 2; ++pass) {
            for (const std::string& dep : passes[2 * u + pass].resolvedDeps) {
                uniqueDepFiles.insert(dep);
                scope.add(dep);
            }
        }
    }
    const std::set<std::string>& depDirs = scope.directories;
    const std::set<std::string>& allComponents = scope.components;

    std::string bytes;
    bytes.reserve(65536);
    bytes.append(manifestTag);
    appendU32(bytes, similarTokenFormatVersion);
    appendU64(bytes, static_cast<std::uint64_t>(savedTimeTicks));
    appendU64(bytes, static_cast<std::uint64_t>(racyGuardWindowTicks()));

    appendU32(bytes, static_cast<std::uint32_t>(uniqueDrivers.size()));
    for (const std::string& driver : uniqueDrivers) {
        FileStatMeta meta = statFileMeta(driver);
        if (!meta.exists)
            return;
        appendStr(bytes, driver);
        appendU64(bytes, meta.size);
        appendU64(bytes, static_cast<std::uint64_t>(meta.mtimeTicks));
    }

    appendU32(bytes, static_cast<std::uint32_t>(units.size()));
    for (std::size_t u = 0; u < units.size(); ++u) {
        appendStr(bytes, units[u].file);
        appendStr(bytes, units[u].command.directory);
        appendU32(bytes, static_cast<std::uint32_t>(units[u].command.arguments.size()));
        for (const std::string& arg : units[u].command.arguments)
            appendStr(bytes, arg);
        for (std::size_t pass = 0; pass < 2; ++pass) {
            appendU64(bytes, passes[2 * u + pass].tokenFingerprint);
            appendU32(bytes, passes[2 * u + pass].tokenCount);
        }
    }

    appendU32(bytes, static_cast<std::uint32_t>(uniqueDepFiles.size()));
    for (const std::string& dep : uniqueDepFiles) {
        auto entry = cache.getFile(dep);
        if (!entry->ok || !entry->meta.exists)
            return;
        appendStr(bytes, dep);
        appendU64(bytes, entry->meta.size);
        appendU64(bytes, static_cast<std::uint64_t>(entry->meta.mtimeTicks));
        appendU64(bytes, entry->contentHash);
        appendU32(bytes, isPathUnderRoot(dep, root) ? 1u : 0u);
    }

    appendU32(bytes, static_cast<std::uint32_t>(allComponents.size()));
    for (const std::string& comp : allComponents)
        appendStr(bytes, comp);

    struct DirRecord {
        std::string path;
        bool filtered;
        std::uint64_t listingHash;
    };
    std::vector<DirRecord> dirRecords;
    dirRecords.reserve(includeDirs.size() + depDirs.size());
    for (const std::string& dir : includeDirs) {
        auto listing = cache.getDir(dir);
        Hasher h;
        hashCachedDirectoryListing(h, dir, *listing, nullptr);
        dirRecords.push_back({ dir, false, h.value });
    }
    for (const std::string& dir : depDirs) {
        if (includeDirs.contains(dir))
            continue; // already checked unfiltered
        auto listing = cache.getDir(dir);
        Hasher h;
        hashCachedDirectoryListing(h, dir, *listing, &allComponents);
        dirRecords.push_back({ dir, true, h.value });
    }
    appendU32(bytes, static_cast<std::uint32_t>(dirRecords.size()));
    for (const DirRecord& dr : dirRecords) {
        appendStr(bytes, dr.path);
        appendU32(bytes, dr.filtered ? 1u : 0u);
        appendU64(bytes, dr.listingHash);
    }
    bytes += checksum(bytes);
    if (bytes.size() <= cloneIndexMaxBytes)
        writeAtomicIndexFile(path, bytes);
}

// Persistent function-level IR shingle index (--like).
struct ShingleFnEntry {
    std::uint32_t unitIdx = 0;
    int firstLine = 0;
    int lastLine = 0;
    std::string name;
    std::vector<int> sortedLines;        // sorted distinct token lines in this function
    std::vector<std::uint64_t> shingles; // sorted unique IR-BPE k-shingles
};

struct ShinglePassIndex {
    std::uint32_t totalFnCount = 0; // N in IDF = log2((N+1)/(df+1)) + 1
    std::vector<ShingleFnEntry> functions;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> inverted;
};

struct ShingleCorpusIndex {
    ShinglePassIndex inlined;
    ShinglePassIndex separate;
};

void buildShingleInverted(ShinglePassIndex& pass)
{
    pass.inverted.clear();
    pass.inverted.reserve(pass.functions.size() * 16 + 1);
    for (std::uint32_t i = 0; i < pass.functions.size(); ++i)
        for (std::uint64_t s : pass.functions[i].shingles)
            pass.inverted[s].push_back(i);
}

ShinglePassIndex buildShinglePassIndex(std::span<const SimilarUnit> units)
{
    ShinglePassIndex out;
    if (units.empty())
        return out;

    std::unordered_map<std::string_view, int> ids;
    std::vector<int> corpus;
    int gaps = 0;
    struct RawFn {
        std::uint32_t unitIdx;
        std::size_t fnIdx;
        int firstLine = 0;
        int lastLine = 0;
        std::vector<int> tokenIds;
        std::vector<int> tokenLines;
    };
    std::vector<RawFn> rawFns;
    for (std::size_t u = 0; u < units.size(); ++u) {
        for (std::size_t f = 0; f < units[u].functions.size(); ++f) {
            const IrFunction& fn = units[u].functions[f];
            if (fn.tokens.size() < 4)
                continue;
            RawFn ref;
            ref.unitIdx = static_cast<std::uint32_t>(u);
            ref.fnIdx = f;
            corpus.push_back(-(++gaps));
            int lo = std::numeric_limits<int>::max();
            int hi = 0;
            for (const IrToken& t : fn.tokens) {
                auto [it, fresh] = ids.try_emplace(t.text, static_cast<int>(ids.size()));
                corpus.push_back(it->second);
                ref.tokenIds.push_back(it->second);
                ref.tokenLines.push_back(t.line);
                if (t.line > 0) {
                    lo = std::min(lo, t.line);
                    hi = std::max(hi, t.line);
                }
            }
            if (hi == 0)
                continue;
            ref.firstLine = lo;
            ref.lastLine = hi;
            rawFns.push_back(std::move(ref));
        }
    }
    if (rawFns.size() < 2)
        return out;
    corpus.push_back(-(++gaps));
    out.totalFnCount = static_cast<std::uint32_t>(rawFns.size());

    IrBpeModel bpe = trainIrBpe(corpus, static_cast<int>(ids.size()), 8, 1024);
    std::unordered_map<std::uint64_t, int> pairRanks = irBpePairRanks(bpe);

    out.functions.reserve(rawFns.size());
    for (RawFn& ref : rawFns) {
        auto compressed = applyIrBpeWithRanks(pairRanks, bpe.baseVocab, ref.tokenIds, ref.tokenLines);
        std::size_t k = compressed.size() >= 4 ? 4 : compressed.size() >= 3 ? 3
                                                                            : 2;
        if (compressed.size() < k)
            continue;
        ShingleFnEntry entry;
        entry.unitIdx = ref.unitIdx;
        entry.firstLine = ref.firstLine;
        entry.lastLine = ref.lastLine;
        entry.name = units[ref.unitIdx].functions[ref.fnIdx].name;
        entry.sortedLines.reserve(ref.tokenLines.size());
        for (int ln : ref.tokenLines)
            if (ln > 0)
                entry.sortedLines.push_back(ln);
        std::sort(entry.sortedLines.begin(), entry.sortedLines.end());
        entry.sortedLines.erase(std::unique(entry.sortedLines.begin(), entry.sortedLines.end()), entry.sortedLines.end());

        entry.shingles.reserve(compressed.size() - k + 1);
        for (std::size_t i = 0; i + k <= compressed.size(); ++i) {
            Hasher h;
            for (std::size_t j = 0; j < k; ++j)
                h.add(static_cast<std::uint64_t>(static_cast<std::uint32_t>(compressed[i + j].first)));
            entry.shingles.push_back(h.value);
        }
        std::sort(entry.shingles.begin(), entry.shingles.end());
        entry.shingles.erase(std::unique(entry.shingles.begin(), entry.shingles.end()), entry.shingles.end());
        out.functions.push_back(std::move(entry));
    }
    buildShingleInverted(out);
    return out;
}

// The --like ranking: higher similarity, then more shared shingles, then file, first line and name.
// Similarities within 1e-9 count as equal so that the deterministic keys decide them.
bool likeHitBefore(const SimilarFunctionHit& a, const SimilarFunctionHit& b)
{
    if (std::fabs(a.similarity - b.similarity) > 1e-9)
        return a.similarity > b.similarity;
    if (a.sharedShingles != b.sharedShingles)
        return a.sharedShingles > b.sharedShingles;
    return std::tie(a.file, a.first, a.function) < std::tie(b.file, b.first, b.function);
}

template <typename FileOf>
std::vector<SimilarFunctionHit> queryShinglePassIndex(const ShinglePassIndex& pass, const FileOf& fileOf,
                                                      std::string_view file, int first, int last, std::size_t limit)
{
    if (pass.functions.size() < 2 || limit == 0)
        return {};
    const double N = static_cast<double>(pass.totalFnCount);
    auto idfOf = [&](std::uint64_t s) {
        auto it = pass.inverted.find(s);
        double df = (it != pass.inverted.end()) ? static_cast<double>(it->second.size()) : 1.0;
        return std::log2((N + 1.0) / (df + 1.0)) + 1.0;
    };

    std::vector<std::uint32_t> queried;
    for (std::uint32_t i = 0; i < pass.functions.size(); ++i) {
        const ShingleFnEntry& fn = pass.functions[i];
        if (fileOf(fn.unitIdx) != file || fn.shingles.empty())
            continue;
        auto it = std::lower_bound(fn.sortedLines.begin(), fn.sortedLines.end(), first);
        if (it != fn.sortedLines.end() && *it <= last)
            queried.push_back(i);
    }

    std::vector<SimilarFunctionHit> hits;
    std::vector<std::uint32_t> candidateSeen(pass.functions.size(), 0u);
    std::uint32_t stamp = 0;
    std::vector<std::uint32_t> candidates;
    for (std::uint32_t qi : queried) {
        const ShingleFnEntry& q = pass.functions[qi];
        if (++stamp == 0) {
            std::fill(candidateSeen.begin(), candidateSeen.end(), 0u);
            stamp = 1;
        }
        candidates.clear();
        for (std::uint64_t s : q.shingles) {
            auto it = pass.inverted.find(s);
            if (it == pass.inverted.end())
                continue;
            for (std::uint32_t ci : it->second) {
                if (ci == qi || candidateSeen[ci] == stamp)
                    continue;
                candidateSeen[ci] = stamp;
                candidates.push_back(ci);
            }
        }
        const std::string& qFile = fileOf(q.unitIdx);
        for (std::uint32_t ci : candidates) {
            const ShingleFnEntry& c = pass.functions[ci];
            const std::string& cFile = fileOf(c.unitIdx);
            if (cFile == qFile && c.firstLine <= q.lastLine && q.firstLine <= c.lastLine)
                continue;
            double interW = 0.0;
            double unionW = 0.0;
            int shared = 0;
            std::size_t a = 0, b = 0;
            while (a < q.shingles.size() && b < c.shingles.size()) {
                if (q.shingles[a] == c.shingles[b]) {
                    double w = idfOf(q.shingles[a]);
                    interW += w;
                    unionW += w;
                    ++shared;
                    ++a;
                    ++b;
                } else if (q.shingles[a] < c.shingles[b]) {
                    unionW += idfOf(q.shingles[a++]);
                } else {
                    unionW += idfOf(c.shingles[b++]);
                }
            }
            while (a < q.shingles.size())
                unionW += idfOf(q.shingles[a++]);
            while (b < c.shingles.size())
                unionW += idfOf(c.shingles[b++]);
            if (shared == 0 || unionW <= 0.0)
                continue;
            double sim = interW / unionW;
            hits.push_back(SimilarFunctionHit{ sim, shared, q.name, q.firstLine, q.lastLine,
                                               cFile, c.name, c.firstLine, c.lastLine });
        }
    }

    std::sort(hits.begin(), hits.end(), likeHitBefore);
    if (hits.size() > limit)
        hits.resize(limit);
    return hits;
}

std::optional<ShingleCorpusIndex> readShingleIndex(std::string_view path, std::string_view key,
                                                   std::span<const DatabaseUnit> units)
{
    std::error_code ec;
    auto fileSize = std::filesystem::file_size(pathFromUtf8(path), ec);
    if (ec || fileSize < key.size() + 24 || fileSize > cloneIndexMaxBytes)
        return std::nullopt;
    auto raw = readFile(path);
    if (!raw || raw->size() < key.size() + 24 || !raw->starts_with(key))
        return std::nullopt;
    std::string_view bytes(raw->data(), raw->size() - 16);
    std::string_view digest(raw->data() + raw->size() - 16, 16);
    if (checksum(bytes) != digest)
        return std::nullopt;

    std::size_t pos = key.size();
    auto readPass = [&](ShinglePassIndex& pass) -> bool {
        std::uint32_t fnCount = 0;
        if (!readU32(bytes, pos, pass.totalFnCount) || !readU32(bytes, pos, fnCount) || fnCount > 500000)
            return false;
        pass.functions.reserve(fnCount);
        for (std::uint32_t i = 0; i < fnCount; ++i) {
            ShingleFnEntry e;
            std::uint32_t firstU = 0, lastU = 0, lineCount = 0, shCount = 0;
            if (!readU32(bytes, pos, e.unitIdx) || e.unitIdx >= units.size() ||
                !readU32(bytes, pos, firstU) || !readU32(bytes, pos, lastU) ||
                firstU == 0 || lastU < firstU || lastU > INT_MAX || !readStr(bytes, pos, e.name) ||
                !readU32(bytes, pos, lineCount) || lineCount == 0 || pos + static_cast<std::size_t>(lineCount) * 4 > bytes.size())
                return false;
            e.firstLine = static_cast<int>(firstU);
            e.lastLine = static_cast<int>(lastU);
            e.sortedLines.reserve(lineCount);
            std::uint32_t prevLine = 0;
            for (std::uint32_t l = 0; l < lineCount; ++l) {
                std::uint32_t ln = 0;
                if (!readU32(bytes, pos, ln) || ln <= prevLine || ln > INT_MAX)
                    return false;
                e.sortedLines.push_back(static_cast<int>(ln));
                prevLine = ln;
            }
            if (!readU32(bytes, pos, shCount) || pos + static_cast<std::size_t>(shCount) * 8 > bytes.size())
                return false;
            e.shingles.reserve(shCount);
            for (std::uint32_t s = 0; s < shCount; ++s) {
                std::uint64_t sh = 0;
                if (!readU64(bytes, pos, sh))
                    return false;
                e.shingles.push_back(sh);
            }
            pass.functions.push_back(std::move(e));
        }
        buildShingleInverted(pass);
        return true;
    };

    ShingleCorpusIndex out;
    if (!readPass(out.inlined) || !readPass(out.separate) || pos != bytes.size())
        return std::nullopt;
    return out;
}

void saveShingleIndex(std::string_view path, const std::string& key, const ShingleCorpusIndex& corpus)
{
    std::string bytes = key;
    auto writePass = [&](const ShinglePassIndex& pass) -> bool {
        appendU32(bytes, pass.totalFnCount);
        appendU32(bytes, static_cast<std::uint32_t>(pass.functions.size()));
        for (const ShingleFnEntry& e : pass.functions) {
            if (bytes.size() + 64 + e.name.size() + e.sortedLines.size() * 4 + e.shingles.size() * 8 > cloneIndexMaxBytes)
                return false;
            appendU32(bytes, e.unitIdx);
            appendU32(bytes, static_cast<std::uint32_t>(e.firstLine));
            appendU32(bytes, static_cast<std::uint32_t>(e.lastLine));
            appendStr(bytes, e.name);
            appendU32(bytes, static_cast<std::uint32_t>(e.sortedLines.size()));
            for (int ln : e.sortedLines)
                appendU32(bytes, static_cast<std::uint32_t>(ln));
            appendU32(bytes, static_cast<std::uint32_t>(e.shingles.size()));
            for (std::uint64_t sh : e.shingles)
                appendU64(bytes, sh);
        }
        return true;
    };
    if (!writePass(corpus.inlined) || !writePass(corpus.separate))
        return;
    bytes += checksum(bytes);
    if (bytes.size() <= cloneIndexMaxBytes)
        writeAtomicIndexFile(path, bytes);
}

// One occurrence as {"file":...,"first":...,"last":...}. json: the writer, with a value due.
void writeOccurrence(JsonWriter& json, const SimilarOccurrence& occurrence)
{
    json.beginObject()
        .key("file")
        .string(occurrence.file)
        .key("first")
        .integer(occurrence.first)
        .key("last")
        .integer(occurrence.last)
        .endObject();
}

// occurrences as an array. json: the writer, with a value due.
void writeOccurrences(JsonWriter& json, std::span<const SimilarOccurrence> occurrences)
{
    json.beginArray();
    for (const SimilarOccurrence& occurrence : occurrences)
        writeOccurrence(json, occurrence);
    json.endArray();
}

} // namespace

namespace {
std::atomic<std::size_t> positionRuns = 0; // `repositoryPositionRuns`

// What git answered for a working directory (`normalizedPath` of its `longPath`, spelled as git
// spells the top, so that `positionHolds` meets it), kept for the process.
struct KnownPosition {
    std::string directory;
    std::expected<RepositoryPosition, std::string> answer;
};
std::mutex knownPositionsLock;
std::vector<KnownPosition> knownPositions;

// Whether git finds the repository of directory (`normalizedPath` of a working directory) as it did
// when it answered answer: the top it named still has a `.git` and no directory from directory up
// to below the top has one; or, when it named none, no directory from directory up to the root of
// the file system has one. A `.git` is how git finds a repository when no `GIT_` variable says
// otherwise, so what it would find has not changed.
bool positionHolds(std::string directory, const std::expected<RepositoryPosition, std::string>& answer)
{
    std::error_code error;
    const std::string top = answer ? normalizedPath(answer->root) : std::string();
    if (answer && !std::filesystem::exists(pathFromUtf8(answer->root + "/.git"), error))
        return false;
    for (;;) {
        if (answer && directory == top)
            return true;
        if (std::filesystem::exists(pathFromUtf8(directory + "/.git"), error) || error)
            return false;
        const std::size_t slash = directory.rfind('/');
        if (slash == std::string::npos)
            return !answer;
        directory.resize(slash);
    }
}
} // namespace

std::size_t repositoryPositionRuns()
{
    return positionRuns;
}

std::expected<RepositoryPosition, std::string> repositoryPosition()
{
    // A variable that tells git where the repository is, or how far up to look for it, makes the
    // answer rest on more than the directories: git is asked each time.
    bool keep = true;
    for (const std::string_view variable : { "GIT_DIR", "GIT_WORK_TREE", "GIT_CEILING_DIRECTORIES", "GIT_DISCOVERY_ACROSS_FILESYSTEM", "GIT_COMMON_DIR" })
        keep = keep && environmentValue(variable).empty();
    std::error_code error;
    const std::string directory = normalizedPath(longPath(slashes(pathToUtf8(std::filesystem::current_path(error)))));
    keep = keep && !error;
    if (keep) {
        std::lock_guard<std::mutex> hold(knownPositionsLock);
        for (const KnownPosition& known : knownPositions)
            if (known.directory == directory && positionHolds(directory, known.answer))
                return known.answer;
    }
    ++positionRuns;
    auto top = runProcess("git", std::vector<std::string>{ "rev-parse", "--show-toplevel", "--show-prefix" }, "");
    if (!top)
        return std::unexpected(top.error());
    std::expected<RepositoryPosition, std::string> answer;
    if (top->exitCode != 0) {
        answer = std::unexpected("not in a git repository: " + std::string(trim(top->err)));
    } else {
        std::string_view text = top->out;
        std::size_t newline = text.find('\n');
        answer->root = std::string(trim(text.substr(0, newline)));
        if (newline != std::string_view::npos)
            answer->prefix = std::string(trim(text.substr(newline + 1)));
    }
    if (keep) {
        std::lock_guard<std::mutex> hold(knownPositionsLock);
        auto known = std::ranges::find(knownPositions, directory, &KnownPosition::directory);
        if (known == knownPositions.end())
            knownPositions.push_back(KnownPosition{ directory, answer });
        else
            known->answer = answer;
    }
    return answer;
}

std::optional<std::string> underRoot(const std::string& path, std::string_view root)
{
    std::string full = slashes(path);
    std::string base = slashes(std::string(root));
    while (base.size() > 1 && base.back() == '/')
        base.pop_back();
    if (full.size() > base.size() + 1 && full[base.size()] == '/' && normalizedPath(full.substr(0, base.size())) == normalizedPath(base))
        return full.substr(base.size() + 1);
    return std::nullopt;
}

std::optional<std::string> compilePathUnderRoot(const std::string& path, std::string_view root)
{
    if (auto relative = underRoot(path, root))
        return relative;
    std::error_code ec;
    auto physicalPath = std::filesystem::canonical(pathFromUtf8(path), ec);
    if (ec)
        return std::nullopt;
    auto physicalRoot = std::filesystem::canonical(pathFromUtf8(root), ec);
    if (ec)
        return std::nullopt;
    return underRoot(pathToUtf8(physicalPath), pathToUtf8(physicalRoot));
}

std::expected<bool, std::string> parseCompileCommandsFlag(
    std::span<const std::string_view> args, std::size_t& index, std::string& compileCommands)
{
    std::string_view arg = args[index];
    if (arg == "--compile-commands") {
        if (!compileCommands.empty())
            return std::unexpected("--compile-commands may be given only once");
        if (index + 1 >= args.size() || args[index + 1].empty() || args[index + 1].starts_with('-'))
            return std::unexpected("--compile-commands requires a path");
        compileCommands = std::string(args[++index]);
        return true;
    }
    if (arg.starts_with("--compile-commands=")) {
        if (!compileCommands.empty())
            return std::unexpected("--compile-commands may be given only once");
        std::string_view val = arg.substr(19);
        if (val.empty())
            return std::unexpected("--compile-commands= requires a path");
        compileCommands = std::string(val);
        return true;
    }
    return false;
}

std::expected<std::vector<DatabaseUnit>, std::string> readDatabaseUnits(std::string_view root, std::string_view explicitDb)
{
    std::error_code ec;
    auto cwdPath = std::filesystem::current_path(ec);
    std::string cwd = ec ? std::string(root) : pathToUtf8(cwdPath);

    std::string databasePath;
    if (!explicitDb.empty()) {
        std::string cand = isAbsolutePath(explicitDb) ? std::string(explicitDb) : joinPath(cwd, explicitDb);
        cand = lexicallyNormal(cand);
        if (std::filesystem::is_directory(pathFromUtf8(cand), ec))
            cand = joinPath(cand, "compile_commands.json");
        databasePath = std::move(cand);
    } else {
        std::string rootDb = joinPath(root, "compile_commands.json");
        if (std::filesystem::is_regular_file(pathFromUtf8(rootDb), ec)) {
            databasePath = std::move(rootDb);
        } else {
            std::string cwdDb = joinPath(cwd, "compile_commands.json");
            std::string buildDb = joinPath(root, "build/compile_commands.json");
            if (normalizedPath(cwd) != normalizedPath(std::string(root)) &&
                std::filesystem::is_regular_file(pathFromUtf8(cwdDb), ec)) {
                databasePath = std::move(cwdDb);
            } else if (std::filesystem::is_regular_file(pathFromUtf8(buildDb), ec)) {
                databasePath = std::move(buildDb);
            } else {
                std::vector<std::string> found;
                for (std::string_view sub : { "build", "out/build" }) {
                    std::filesystem::path dir = pathFromUtf8(joinPath(root, sub));
                    if (!std::filesystem::is_directory(dir, ec))
                        continue;
                    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                        if (!entry.is_directory(ec))
                            continue;
                        std::filesystem::path cand = entry.path() / "compile_commands.json";
                        if (std::filesystem::is_regular_file(cand, ec))
                            found.push_back(lexicallyNormal(pathToUtf8(cand)));
                    }
                }
                std::sort(found.begin(), found.end());
                if (found.size() == 1) {
                    databasePath = found.front();
                } else if (found.size() > 1) {
                    std::string list;
                    for (std::size_t i = 0; i < found.size() && i < 4; ++i) {
                        if (i > 0)
                            list += ", ";
                        list += found[i];
                    }
                    if (found.size() > 4)
                        list += ", ...";
                    return std::unexpected("multiple compile_commands.json databases found (" + list +
                                           "); pass --compile-commands <path>");
                } else {
                    databasePath = std::move(rootDb);
                }
            }
        }
    }

    auto database = readFile(databasePath);
    if (!database) {
        if (!explicitDb.empty())
            return std::unexpected("cannot read " + databasePath + ": " + database.error());
        return std::unexpected("cannot read " + databasePath +
                               " (checked repository root, cwd, and build/; pass --compile-commands <path>): " +
                               database.error());
    }
    auto commands = parseCompileCommands(*database, pathToUtf8(pathFromUtf8(databasePath).parent_path()));
    if (!commands)
        return std::unexpected(commands.error());
    std::vector<DatabaseUnit> units;
    const std::string top = canonicalTop(root);
    for (CompileCommand& command : *commands) {
        command.top = top;
        std::string absolute = isAbsolutePath(command.file) ? command.file : joinPath(command.directory, command.file);
        std::string normal = lexicallyNormal(absolute);
        auto relative = compilePathUnderRoot(normal, root);
        std::string file = relative.value_or(normal);
        if (relative)
            absolute = joinPath(root, *relative);
        units.push_back(DatabaseUnit{ std::move(command), std::move(absolute), std::move(file) });
    }
    return units;
}

const DatabaseUnit* findUnit(std::span<const DatabaseUnit> units, const std::string& file)
{
    for (const DatabaseUnit& unit : units)
        if (normalizedPath(unit.file) == normalizedPath(file))
            return &unit;
    return nullptr;
}

namespace {

struct BranchScope {
    std::string base;
    std::string head;
    std::string mergeBase;
    std::unordered_set<std::string> tracked;
    std::unordered_map<std::string, std::vector<LineRange>> changed;
};

std::expected<std::string, std::string> branchGit(const std::string& root, std::vector<std::string> args,
                                                  bool strictStderr = true)
{
    std::vector<std::string> command = { "--no-optional-locks", "--no-replace-objects", "-c", "protocol.allow=never",
                                         "-c", "core.fsmonitor=false", "-C", root };
    std::move(args.begin(), args.end(), std::back_inserter(command));
    auto result = runProcess("git", command, "");
    if (!result)
        return std::unexpected(result.error());
    if (result->exitCode != 0 || (strictStderr && !trim(result->err).empty()))
        return std::unexpected(std::string(trim(result->err)));
    return std::move(result->out);
}

std::expected<std::string, std::string> branchCommit(const std::string& root, const std::string& rev)
{
    auto result = branchGit(root, { "rev-parse", "--verify", "--end-of-options", rev + "^{commit}" });
    if (!result)
        return std::unexpected("cannot resolve local commit " + rev + (result.error().empty() ? "" : ": " + result.error()));
    return std::string(trim(*result));
}

std::expected<void, std::string> checkBranchCheckout(const std::string& root, const std::string& head)
{
    auto status = branchGit(root, { "status", "--porcelain=v1", "-uno", "--ignore-submodules=none" });
    if (!status)
        return std::unexpected("cannot check tracked checkout: " + status.error());
    if (!status->empty())
        return std::unexpected("--base requires a clean tracked checkout; use --changed for local edits");
    auto flags = branchGit(root, { "ls-files", "-v", "-z" });
    if (!flags)
        return std::unexpected("cannot check tracked index flags: " + flags.error());
    for (std::size_t p = 0; p < flags->size();) {
        char flag = (*flags)[p];
        if (flag == 'S' || (flag >= 'a' && flag <= 'z'))
            return std::unexpected("--base requires a full tracked checkout without skip-worktree or assume-unchanged files");
        std::size_t end = flags->find('\0', p);
        if (end == flags->npos)
            return std::unexpected("invalid Git index record");
        p = end + 1;
    }
    auto current = branchCommit(root, "HEAD");
    if (!current || *current != head)
        return std::unexpected("HEAD changed during the scan; retry --base");
    return {};
}

std::optional<std::string_view> takeNul(std::string_view& text)
{
    std::size_t end = text.find('\0');
    if (end == text.npos)
        return std::nullopt;
    auto field = text.substr(0, end);
    text.remove_prefix(end + 1);
    return field;
}

std::expected<std::vector<LineRange>, std::string> addedHunkLines(std::string_view patch)
{
    std::vector<LineRange> ranges;
    for (std::string_view line : splitLines(patch)) {
        if (!line.starts_with("@@ "))
            continue;
        std::size_t plus = line.find(" +");
        if (plus == line.npos)
            return std::unexpected("invalid Git hunk header");
        const char* end = line.data() + line.size();
        int first = 0, count = 1;
        auto [p, ec] = std::from_chars(line.data() + plus + 2, end, first);
        if (ec != std::errc() || p == end)
            return std::unexpected("invalid Git hunk line number");
        if (*p == ',') {
            auto n = std::from_chars(p + 1, end, count);
            if (n.ec != std::errc())
                return std::unexpected("invalid Git hunk length");
            p = n.ptr;
        }
        if (!std::string_view(p, end).starts_with(" @@") || first < 0 || count < 0 ||
            (count > 0 && (first == 0 || count - 1 > INT_MAX - first)))
            return std::unexpected("invalid Git hunk range");
        if (count > 0)
            ranges.push_back({ first, first + (count - 1) });
    }
    return ranges;
}

// What the branch from the one local merge base of rev and HEAD added or modified, for `--base`.
// root: the repository's top level. inScope: whether a changed file, by its path below root, is one
// the caller compares; it may say why not. Returns a named error for a checkout `--base` cannot
// read (partial clone, no single merge base, tracked edits).
std::expected<BranchScope, std::string> readBranchScope(const std::string& root, const std::string& rev,
                                                        const std::function<bool(const std::string&)>& inScope)
{
    // Older supported Git versions can fetch a missing promisor object even during a read-only
    // diff.
    auto config = branchGit(root, { "config", "--list", "--name-only", "-z" });
    if (!config)
        return std::unexpected("cannot check local Git configuration: " + config.error());
    for (std::string_view records = *config; !records.empty();) {
        auto key = takeNul(records);
        if (!key)
            return std::unexpected("invalid Git configuration record");
        if (*key == "extensions.partialclone" || (key->starts_with("remote.") && key->ends_with(".promisor")))
            return std::unexpected("--base requires a full local clone; no partial-clone objects were fetched");
    }
    auto base = branchCommit(root, rev);
    if (!base)
        return std::unexpected(base.error());
    auto head = branchCommit(root, "HEAD");
    if (!head)
        return std::unexpected(head.error());
    auto bases = branchGit(root, { "merge-base", "--all", *base, *head });
    if (!bases || trim(*bases).empty()) {
        std::string message = "no common ancestor is available locally for " + rev;
        if (!bases && !bases.error().empty())
            message += ": " + bases.error();
        return std::unexpected(std::move(message));
    }
    std::string_view mergeBase = trim(*bases);
    if (mergeBase.find('\n') != mergeBase.npos)
        return std::unexpected("multiple merge bases; choose a different --base revision");
    BranchScope scope{ std::move(*base), std::move(*head), std::string(mergeBase), {}, {} };
    if (auto clean = checkBranchCheckout(root, scope.head); !clean)
        return std::unexpected(clean.error());
    if (scope.head == scope.mergeBase)
        return scope;

    auto tree = branchGit(root, { "ls-tree", "-rz", "--full-tree", scope.head });
    if (!tree)
        return std::unexpected("cannot list HEAD files: " + tree.error());
    for (std::string_view records = *tree; !records.empty();) {
        auto entry = takeNul(records);
        if (!entry || entry->find('\t') == entry->npos)
            return std::unexpected("invalid Git tree record");
        if (entry->starts_with("100644 blob ") || entry->starts_with("100755 blob "))
            scope.tracked.insert(normalizedPath(std::string(entry->substr(entry->find('\t') + 1))));
    }

    auto changes = branchGit(root, { "diff", "--name-status", "-z", "--no-ext-diff", "--no-textconv", "--no-relative",
                                     "--find-renames=50%", "-l1000", "--diff-filter=AMRT", "--ignore-submodules=none",
                                     scope.mergeBase, scope.head, "--" });
    if (!changes)
        return std::unexpected("cannot list branch changes: " + changes.error());
    for (std::string_view records = *changes; !records.empty();) {
        auto status = takeNul(records);
        auto oldPath = takeNul(records);
        auto newPath = status && status->starts_with('R') ? takeNul(records) : oldPath;
        if (!status || status->empty() || !oldPath || !newPath || newPath->empty())
            return std::unexpected("invalid Git branch change record");
        std::string file = normalizedPath(std::string(*newPath));
        if (!scope.tracked.contains(file) || !inScope(std::string(*newPath)))
            continue;
        if (*status == "A" || *status == "T") {
            scope.changed.emplace(std::move(file), std::vector<LineRange>{ { 1, INT_MAX } });
        } else {
            // Diff the exact old and new blobs, so rename detection is not repeated on a pathspec
            // subset.
            auto patch = branchGit(root, { "diff", "--no-ext-diff", "--no-textconv", "--no-color", "--no-indent-heuristic",
                                           "--diff-algorithm=myers", "--inter-hunk-context=0", "--unified=0",
                                           "--output-indicator-new=+", "--output-indicator-old=-", "--output-indicator-context= ",
                                           scope.mergeBase + ":" + std::string(*oldPath), scope.head + ":" + std::string(*newPath), "--" });
            if (!patch)
                return std::unexpected("cannot diff " + std::string(*newPath) + ": " + patch.error());
            auto lines = addedHunkLines(*patch);
            if (!lines)
                return std::unexpected(std::string(*newPath) + ": " + lines.error());
            if (!lines->empty())
                scope.changed.emplace(std::move(file), std::move(*lines));
        }
    }
    return scope;
}

bool branchOccurrenceChanged(const BranchScope& scope, const SimilarOccurrence& occurrence, bool actualLines)
{
    auto found = scope.changed.find(normalizedPath(occurrence.file));
    if (found == scope.changed.end())
        return false;
    for (const LineRange& range : found->second) {
        if (range.first > occurrence.last)
            break;
        if (range.last < occurrence.first)
            continue;
        if (!actualLines)
            return true;
        auto line = std::lower_bound(occurrence.lines.begin(), occurrence.lines.end(), range.first);
        if (line != occurrence.lines.end() && *line <= range.last)
            return true;
    }
    return false;
}

std::vector<SimilarGroup> selectBranchGroups(const BranchScope& scope, std::vector<SimilarGroup> groups)
{
    auto isHere = [&](const SimilarOccurrence& occurrence) { return branchOccurrenceChanged(scope, occurrence, true); };
    std::erase_if(groups, [&](SimilarGroup& group) {
        std::erase_if(group.occurrences, [&](const SimilarOccurrence& occurrence) {
            return !scope.tracked.contains(normalizedPath(occurrence.file)) ||
                   (!isHere(occurrence) && branchOccurrenceChanged(scope, occurrence, false));
        });
        std::size_t here = static_cast<std::size_t>(std::count_if(group.occurrences.begin(), group.occurrences.end(), isHere));
        return here == 0 || here == group.occurrences.size();
    });
    return dropNestedGroups(std::move(groups));
}

void writeBranchMetadata(JsonWriter& json, const BranchScope& scope)
{
    json.key("base").string(scope.base).key("head").string(scope.head).key("mergeBase").string(scope.mergeBase);
}

void writeSplitClone(JsonWriter& json, const SimilarGroup& group, const auto& isHere)
{
    json.beginObject().key("bits").number(group.bits, 1).key("tokens").integer(group.tokens).key("here").beginArray();
    for (const SimilarOccurrence& occurrence : group.occurrences)
        if (isHere(occurrence))
            writeOccurrence(json, occurrence);
    json.endArray().key("occurrences").beginArray();
    for (const SimilarOccurrence& occurrence : group.occurrences)
        if (!isHere(occurrence))
            writeOccurrence(json, occurrence);
    json.endArray().endObject();
}

struct CloneTriage {
    std::optional<std::size_t> top;
    std::optional<double> minBits;
    bool crossFile = false;
    bool noTests = false;
    bool text = false;

    bool enabled() const { return top || minBits || crossFile || noTests || text; }
};

// Whether the occurrence is in test code, by its path: the rule --find ranks by.
bool inTestCode(const SimilarOccurrence& occurrence)
{
    return isTestPath(occurrence.file, {});
}

std::string cloneTextLocation(std::string_view file, int first, int last)
{
    std::string path = file.find_first_of("\r\n\t") == std::string_view::npos ? std::string(file) : JsonWriter().string(file).text();
    return path + ":" + std::to_string(first) + "-" + std::to_string(last);
}

// Writes the group's row of --text: its score, two of its places and how many it has. isHere: the
// places of the query, for split, which shows one of them and one elsewhere. triage: its filters
// keep a group for a place the first two may not be, and the row then shows that place. range: the
// query's range, written first, or null.
void writeCloneText(Sink out, const SimilarGroup& group, const auto& isHere, bool split, const CloneTriage& triage, const SimilarQuery* range)
{
    const SimilarOccurrence* left = &group.occurrences.front();
    const SimilarOccurrence* right = &group.occurrences[1];
    if (split) {
        left = &*std::find_if(group.occurrences.begin(), group.occurrences.end(), isHere);
        right = &*std::find_if_not(group.occurrences.begin(), group.occurrences.end(), isHere);
    }
    auto show = [&](const auto& wanted) {
        auto found = std::find_if(group.occurrences.begin(), group.occurrences.end(), wanted);
        if (found != group.occurrences.end())
            (split && isHere(*found) ? left : right) = &*found;
    };
    if (triage.noTests && inTestCode(*left) && inTestCode(*right))
        show([](const SimilarOccurrence& occurrence) { return !inTestCode(occurrence); });
    if (triage.crossFile && left->file == right->file)
        show([&](const SimilarOccurrence& occurrence) { return occurrence.file != left->file; });
    std::string row;
    if (range)
        row = cloneTextLocation(range->file, range->first, range->last) + " | ";
    char bits[64];
    std::snprintf(bits, sizeof bits, "%.1f", group.bits);
    row += std::string(bits) + " bits, " + std::to_string(group.tokens) + " tokens: " +
           cloneTextLocation(left->file, left->first, left->last) + " <> " +
           cloneTextLocation(right->file, right->first, right->last) + " (" + std::to_string(group.occurrences.size()) + " occurrences)\n";
    say(out, row);
}

void writeCloneTriage(Sink out, const CloneTriage& triage, std::vector<SimilarGroup> groups, bool all,
                      const BranchScope* branch, std::span<const SimilarQuery> ranges)
{
    const bool grouped = all || branch != nullptr;
    // Grouped modes were ranked by dropNestedGroups (including the cached --all section).
    if (!grouped)
        std::sort(groups.begin(), groups.end(), groupBefore);

    JsonWriter json;
    if (!triage.text) {
        json.beginObject();
        if (branch)
            writeBranchMetadata(json, *branch);
        json.key(grouped ? "groups" : "ranges").beginArray();
    }
    std::size_t total = 0, returned = 0;
    auto takeRow = [&] {
        ++total;
        if (triage.top && returned >= *triage.top)
            return false;
        ++returned;
        return true;
    };
    auto branchHere = [&](const SimilarOccurrence& occurrence) { return branch && branchOccurrenceChanged(*branch, occurrence, true); };
    std::vector<std::vector<const SimilarGroup*>> rangeRows(!triage.text && !grouped ? ranges.size() : 0);
    auto covers = [](const SimilarOccurrence& occurrence, const SimilarQuery& range) {
        return occurrenceCovers(occurrence, range.file, range.first, range.last);
    };
    for (const SimilarGroup& group : groups) {
        if (triage.minBits && group.bits < *triage.minBits)
            break;
        if (triage.crossFile && std::all_of(group.occurrences.begin(), group.occurrences.end(), [&](const SimilarOccurrence& occurrence) {
                return occurrence.file == group.occurrences.front().file;
            }))
            continue;
        if (triage.noTests && std::all_of(group.occurrences.begin(), group.occurrences.end(), inTestCode))
            continue;
        if (grouped) {
            if (!takeRow())
                continue;
            if (triage.text)
                writeCloneText(out, group, branchHere, branch != nullptr, triage, nullptr);
            else if (branch)
                writeSplitClone(json, group, branchHere);
            else {
                json.beginObject().key("bits").number(group.bits, 1).key("tokens").integer(group.tokens).key("occurrences");
                writeOccurrences(json, group.occurrences);
                json.endObject();
            }
        } else {
            for (std::size_t i = 0; i < ranges.size(); ++i) {
                const SimilarQuery& range = ranges[i];
                auto isHere = [&](const SimilarOccurrence& occurrence) { return covers(occurrence, range); };
                if (!std::any_of(group.occurrences.begin(), group.occurrences.end(), isHere) ||
                    std::all_of(group.occurrences.begin(), group.occurrences.end(), isHere) || !takeRow())
                    continue;
                if (triage.text)
                    writeCloneText(out, group, isHere, true, triage, &range);
                else
                    rangeRows[i].push_back(&group);
            }
        }
    }

    if (triage.text) {
        say(out, "Showing " + std::to_string(returned) + " of " + std::to_string(total) + " " + (grouped ? "groups" : "matches") +
                     (returned < total ? " (truncated)\n" : "\n"));
        return;
    }
    for (std::size_t i = 0; i < rangeRows.size(); ++i) {
        const SimilarQuery& range = ranges[i];
        json.beginObject().key("file").string(range.file).key("first").integer(range.first).key("last").integer(range.last);
        json.key("matches").beginArray();
        for (const SimilarGroup* group : rangeRows[i])
            writeSplitClone(json, *group, [&](const SimilarOccurrence& occurrence) { return covers(occurrence, range); });
        json.endArray().endObject();
    }
    json.endArray().key("total").integer(total).key("returned").integer(returned).key("truncated").boolean(returned < total).endObject();
    say(out, json.text() + "\n");
}

void writeBranchGroups(JsonWriter& json, const BranchScope& scope, std::span<const SimilarGroup> groups)
{
    json.beginObject();
    writeBranchMetadata(json, scope);
    json.key("groups").beginArray();
    for (const SimilarGroup& group : groups)
        writeSplitClone(json, group, [&](const SimilarOccurrence& occurrence) { return branchOccurrenceChanged(scope, occurrence, true); });
    json.endArray().endObject();
}

} // namespace

namespace {

// path, as given on a command line, below the repository's top level with '/' separators, or a
// named error when it is outside. root, prefix: as in `RepositoryPosition`.
std::expected<std::string, std::string> pathBelowRoot(std::string_view root, std::string_view prefix, const std::string& path)
{
    std::string file = isAbsolutePath(path) ? compilePathUnderRoot(lexicallyNormal(path), root).value_or("../")
                                            : std::string(prefix) + slashes(path);
    file = lexicallyNormal(file);
    if (file.starts_with("../") || file == "..")
        return std::unexpected(path + ": outside the repository " + std::string(root));
    return file;
}

} // namespace

std::expected<const DatabaseUnit*, std::string> unitForPath(std::span<const DatabaseUnit> units, std::string_view root, std::string_view prefix, const std::string& path)
{
    auto file = pathBelowRoot(root, prefix, path);
    if (!file)
        return std::unexpected(file.error());
    const DatabaseUnit* unit = findUnit(units, *file);
    if (unit == nullptr)
        return std::unexpected(path + ": not a unit in compile_commands.json");
    return unit;
}

std::expected<RepositoryPosition, std::string> compileTargetPosition(const CompileTargets& targets)
{
    auto position = repositoryPosition();
    if (position || (!targets.all && targets.paths.empty()))
        return position;
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    if (ec)
        return std::unexpected("cannot locate the working directory: " + ec.message());
    return RepositoryPosition{ pathToUtf8(cwd), {} };
}

std::expected<std::vector<const DatabaseUnit*>, std::string> selectCompileUnits(
    std::span<const DatabaseUnit> units, const RepositoryPosition& position, const CompileTargets& targets,
    std::string_view command, Sink err)
{
    std::vector<const DatabaseUnit*> selected;
    std::unordered_set<std::string> seen;
    auto add = [&](const DatabaseUnit& unit) {
        if (seen.insert(normalizedPath(unit.file)).second)
            selected.push_back(&unit);
    };
    if (targets.all) {
        for (const DatabaseUnit& unit : units)
            add(unit);
        return selected;
    }
    if (!targets.paths.empty()) {
        for (const std::string& path : targets.paths) {
            auto unit = unitForPath(units, position.root, position.prefix, path);
            if (!unit)
                return std::unexpected(unit.error());
            add(**unit);
        }
        return selected;
    }

    const auto& root = position.root;
    std::string from = "HEAD";
    std::string head;
    if (targets.base) {
        auto base = branchCommit(root, *targets.base);
        if (!base)
            return std::unexpected(base.error());
        auto current = branchCommit(root, "HEAD");
        if (!current)
            return std::unexpected(current.error());
        head = std::move(*current);
        auto mergeBase = branchGit(root, { "merge-base", *base, head });
        if (!mergeBase || trim(*mergeBase).empty())
            return std::unexpected("no common ancestor for " + *targets.base + " and HEAD");
        from = trim(*mergeBase);
    } else {
        auto unmerged = branchGit(root, { "ls-files", "--unmerged", "-z" });
        if (!unmerged)
            return std::unexpected(unmerged.error());
        if (!unmerged->empty())
            return std::unexpected("unresolved merge conflicts; resolve them first");
    }

    std::vector<std::string> args{ "diff", "--name-only", "-z", "--no-ext-diff", "--no-renames", "--no-relative",
                                   "--diff-filter=AMT", from };
    if (targets.base)
        args.push_back(head);
    args.emplace_back("--");
    auto diff = branchGit(root, std::move(args), false);
    if (!diff)
        return std::unexpected("cannot list changed files: " + diff.error());

    std::unordered_map<std::string, const DatabaseUnit*> byPath;
    for (const DatabaseUnit& unit : units)
        byPath.try_emplace(normalizedPath(unit.file), &unit);
    auto addPaths = [&](std::string_view paths) {
        while (auto entry = takeNul(paths)) {
            auto found = byPath.find(normalizedPath(std::string(*entry)));
            if (found != byPath.end())
                add(*found->second);
            else if (hasFormatExtension(*entry))
                say(err, std::string(command) + ": " + std::string(*entry) + " is not a unit in compile_commands.json, skipped\n");
        }
    };
    addPaths(*diff);
    if (!targets.base) {
        auto untracked = branchGit(root, { "ls-files", "--others", "--exclude-standard", "-z" });
        if (!untracked)
            return std::unexpected(untracked.error());
        addPaths(*untracked);
    }
    return selected;
}

// --- Proactive intent search (--find) and function-level IR shingle matching (--like) ---

namespace {

std::string languageForPath(std::string_view relPath)
{
    std::size_t dot = relPath.rfind('.');
    if (dot == std::string_view::npos)
        return {};
    std::string ext = lowered(relPath.substr(dot));
    if (ext == ".c" || ext == ".h" || ext == ".cc" || ext == ".cpp" || ext == ".hpp" || ext == ".hh" ||
        ext == ".cxx" || ext == ".hxx" || ext == ".cu")
        return "cpp";
    if (ext == ".js" || ext == ".mjs" || ext == ".cjs" || ext == ".ts" || ext == ".tsx" || ext == ".jsx")
        return "js";
    if (ext == ".py")
        return "py";
    return {};
}

bool isControlKeyword(std::string_view word)
{
    static const std::unordered_set<std::string_view> kw = {
        "if", "else", "for", "while", "switch", "case", "catch", "do", "return", "sizeof", "decltype",
        "alignof", "static_assert", "namespace", "struct", "class", "union", "enum", "typedef", "using",
        "template", "try", "throw", "new", "delete", "typeof", "instanceof", "await", "yield", "import",
        "export", "from", "with", "assert", "raise", "pass", "break", "continue", "elif", "except",
        "finally", "lambda", "def", "function", "const", "let", "var", "static", "inline", "virtual",
        "constexpr", "consteval", "noexcept", "requires", "concept", "co_await", "co_return", "co_yield",
        "default", "public", "private", "protected", "friend", "explicit", "override", "final",
        "CHECK", "assert", "static_cast", "dynamic_cast", "reinterpret_cast", "const_cast", "std"
    };
    return kw.contains(word);
}

// Strips // line comments, /* */ block comments, and "..."/'...' string literals from C/JS source,
// preserving newlines so 1-based line numbers match the original text line-for-line.
std::string stripCommentsAndStringsCLike(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    bool inLine = false;
    bool inBlock = false;
    char quote = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        char next = (i + 1 < text.size()) ? text[i + 1] : '\0';
        if (inLine) {
            if (c == '\n') {
                inLine = false;
                out += '\n';
            } else {
                out += ' ';
            }
            continue;
        }
        if (inBlock) {
            if (c == '*' && next == '/') {
                inBlock = false;
                out += "  ";
                ++i;
            } else {
                out += (c == '\n') ? '\n' : ' ';
            }
            continue;
        }
        if (quote != 0) {
            if (c == '\\' && i + 1 < text.size()) {
                out += (next == '\n') ? "\n" : "  ";
                ++i;
            } else if (c == quote) {
                quote = 0;
                out += ' ';
            } else {
                out += (c == '\n') ? '\n' : ' ';
            }
            continue;
        }
        if (c == '/' && next == '/') {
            inLine = true;
            out += "  ";
            ++i;
        } else if (c == '/' && next == '*') {
            inBlock = true;
            out += "  ";
            ++i;
        } else if (c == '"' || c == '\'' || c == '`') {
            quote = c;
            out += ' ';
        } else {
            out += c;
        }
    }
    return out;
}

std::vector<std::string_view> splitLinesPreserveEmpty(std::string_view text)
{
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t nl = text.find('\n', start);
        if (nl == std::string_view::npos) {
            out.push_back(text.substr(start));
            break;
        }
        std::string_view line = text.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        out.push_back(line);
        start = nl + 1;
    }
    return out;
}

std::string collectLeadingComment(const std::vector<std::string_view>& rawLines, std::size_t declLineIdx, bool python)
{
    std::vector<std::string> collected;
    std::size_t i = declLineIdx;
    bool inBlock = false;
    while (i > 0 && collected.size() < 12) {
        --i;
        std::string_view t = trim(rawLines[i]);
        if (t.empty()) {
            if (!collected.empty())
                break;
            continue;
        }
        if (python) {
            if (t.starts_with('#')) {
                t.remove_prefix(1);
                collected.emplace_back(trim(t));
            } else if (t.starts_with('@')) {
                continue; // skip decorators above def
            } else {
                break;
            }
        } else {
            if (t.starts_with("//")) {
                while (!t.empty() && (t.front() == '/' || t.front() == ' ' || t.front() == '\t'))
                    t.remove_prefix(1);
                collected.emplace_back(t);
            } else if (t.ends_with("*/")) {
                inBlock = true;
                std::string_view body = t.substr(0, t.size() - 2);
                if (body.starts_with("/*")) {
                    body.remove_prefix(2);
                    inBlock = false;
                }
                while (!body.empty() && (body.front() == '*' || body.front() == ' ' || body.front() == '\t'))
                    body.remove_prefix(1);
                if (!body.empty())
                    collected.emplace_back(trim(body));
            } else if (inBlock) {
                if (t.starts_with("/*")) {
                    t.remove_prefix(2);
                    inBlock = false;
                }
                while (!t.empty() && (t.front() == '*' || t.front() == ' ' || t.front() == '\t'))
                    t.remove_prefix(1);
                if (!t.empty())
                    collected.emplace_back(trim(t));
            } else if (t.starts_with("template") || t.starts_with("[[")) {
                continue; // skip template/attribute lines directly above C++ functions
            } else {
                break;
            }
        }
    }
    std::reverse(collected.begin(), collected.end());
    std::string joined;
    for (std::size_t k = 0; k < collected.size(); ++k) {
        if (k > 0)
            joined += ' ';
        joined += collected[k];
    }
    if (joined.size() > 300)
        joined.resize(300);
    return joined;
}

std::vector<std::string> collectBodyCalls(const std::vector<std::string_view>& cleanLines, std::size_t firstIdx, std::size_t lastIdx,
                                          std::string_view selfName)
{
    std::unordered_set<std::string> seen;
    std::vector<std::string> calls;
    for (std::size_t li = firstIdx; li <= lastIdx && li < cleanLines.size(); ++li) {
        std::string_view line = cleanLines[li];
        for (std::size_t i = 0; i < line.size(); ++i) {
            unsigned char c = static_cast<unsigned char>(line[i]);
            if (!(std::isalpha(c) || c == '_'))
                continue;
            std::size_t start = i;
            while (i < line.size() && (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '_'))
                ++i;
            std::string_view ident = line.substr(start, i - start);
            std::size_t j = i;
            while (j < line.size() && (line[j] == ' ' || line[j] == '\t'))
                ++j;
            if (j < line.size() && line[j] == '(' && ident.size() >= 2 && ident != selfName && !isControlKeyword(ident)) {
                if (seen.emplace(ident).second) {
                    calls.emplace_back(ident);
                    if (calls.size() >= 32)
                        return calls;
                }
            }
        }
    }
    return calls;
}

// The '(' and ')' of a cleaned C/C++ header's parameter list: the first '(' outside template angle
// brackets and the ')' that closes it, or nothing when either is missing.
std::optional<std::pair<std::size_t, std::size_t>> parameterListSpan(std::string_view h)
{
    int angle = 0;
    std::size_t openParen = std::string_view::npos;
    for (std::size_t i = 0; i < h.size(); ++i) {
        if (h[i] == '<')
            ++angle;
        else if (h[i] == '>' && angle > 0)
            --angle;
        else if (h[i] == '(' && angle == 0) {
            openParen = i;
            break;
        }
    }
    if (openParen == std::string_view::npos)
        return std::nullopt;
    int depth = 0;
    for (std::size_t i = openParen; i < h.size(); ++i) {
        if (h[i] == '(')
            ++depth;
        else if (h[i] == ')' && --depth == 0)
            return std::pair{ openParen, i };
    }
    return std::nullopt;
}

// The parameter types of a cleaned C/C++ header, which tell overloads apart: each parameter without
// its default argument and its name, with a space only between two words, joined by ','; a lone
// `void` is no parameter; then the `const`, `volatile`, `&` and `&&` after the list, which tell a
// member's overloads apart. Nothing when the header has no parameter list, or a parameter is blank
// or starts with a digit, as in an object initialised with literals (`Widget fallback(1, 2)`).
std::optional<std::string> parameterTypes(std::string_view header)
{
    auto span = parameterListSpan(header);
    if (!span)
        return std::nullopt;
    const std::string_view list = header.substr(span->first + 1, span->second - span->first - 1);
    // Words that end a type, never name a parameter: `unsigned int`, `char* const`.
    static const std::unordered_set<std::string_view> typeWords = { "int", "char", "short", "long", "double", "float", "bool",
                                                                    "void", "signed", "unsigned", "const", "volatile", "auto", "wchar_t",
                                                                    "char8_t", "char16_t", "char32_t" };
    std::vector<std::string_view> params;
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= list.size(); ++i) {
        const char c = i < list.size() ? list[i] : ',';
        if (c == '(' || c == '<' || c == '[' || c == '{')
            ++depth;
        else if ((c == ')' || c == '>' || c == ']' || c == '}') && depth > 0)
            --depth;
        else if (c == ',' && depth == 0) {
            params.push_back(list.substr(start, i - start));
            start = i + 1;
        }
    }
    std::string types;
    for (std::size_t p = 0; p < params.size(); ++p) {
        std::string_view param = params[p];
        depth = 0;
        for (std::size_t i = 0; i < param.size(); ++i) {
            if (param[i] == '(' || param[i] == '<' || param[i] == '[')
                ++depth;
            else if ((param[i] == ')' || param[i] == '>' || param[i] == ']') && depth > 0)
                --depth;
            else if (param[i] == '=' && depth == 0) {
                param = param.substr(0, i);
                break;
            }
        }
        param = trim(param);
        if (param.empty() ? params.size() > 1 : std::isdigit(static_cast<unsigned char>(param.front())) != 0)
            return std::nullopt;
        std::size_t word = param.size();
        while (word > 0 && isWordChar(param[word - 1]))
            --word;
        if (std::string_view rest = trim(param.substr(0, word));
            word < param.size() && !rest.empty() && !typeWords.contains(param.substr(word)) &&
            (isWordChar(rest.back()) || std::string_view("*&>.").find(rest.back()) != std::string_view::npos))
            param = rest;
        types += p ? "," : "";
        for (std::size_t i = 0; i < param.size(); ++i) {
            if (!std::isspace(static_cast<unsigned char>(param[i])))
                types += param[i];
            else if (i + 1 < param.size() && !std::isspace(static_cast<unsigned char>(param[i + 1])) && !types.empty() &&
                     isWordChar(types.back()) && isWordChar(param[i + 1]))
                types += ' ';
        }
    }
    if (types == "void")
        types.clear();
    std::string_view after = header.substr(span->second + 1);
    after = after.substr(0, std::min(after.find("->"), after.find('=')));
    for (std::size_t i = 0; i < after.size();) {
        std::size_t end = i;
        while (end < after.size() && isWordChar(after[end]))
            ++end;
        if (end == i)
            end = after[i] == '&' ? after.find_first_not_of('&', i) : i + 1;
        end = std::min(end, after.size());
        std::string_view token = after.substr(i, end - i);
        if (token == "const" || token == "volatile" || token == "&" || token == "&&")
            types += " " + std::string(token);
        i = end;
    }
    return types;
}

// The class a C/C++ definition header writes its function against: X in `int X::name(...)`, or
// empty.
std::string memberQualifier(std::string_view header)
{
    auto span = parameterListSpan(header);
    if (!span)
        return {};
    std::string_view before = trim(header.substr(0, span->first));
    while (!before.empty() && (isWordChar(before.back()) || before.back() == '~'))
        before.remove_suffix(1);
    if (!before.ends_with("::"))
        return {};
    before.remove_suffix(2);
    std::size_t start = before.size();
    while (start > 0 && isWordChar(before[start - 1]))
        --start;
    return std::string(before.substr(start));
}

// text without the access labels it starts with (`public:`) and the space around it.
std::string_view afterAccessLabels(std::string_view text)
{
    std::string_view s = trim(text);
    for (bool stripped = true; stripped;) {
        stripped = false;
        for (std::string_view label : { "public", "protected", "private" }) {
            if (!s.starts_with(label) || (s.size() > label.size() && isWordChar(s[label.size()])))
                continue;
            std::string_view rest = trim(s.substr(label.size()));
            if (rest.starts_with(':') && !rest.starts_with("::")) {
                s = trim(rest.substr(1));
                stripped = true;
            }
        }
    }
    return s;
}

// What statement declares, without what a line above it left there with no ';' (a macro, a
// comment): the text after its last blank line outside parentheses, access labels dropped. A blank
// line inside a member initializer list or a base clause is not one: the text before it ends with
// ',' or the list's ':', or the text after it starts with one. statement: the cleaned text since
// the last ';', '{' or '}', a '\n' after each line and a preprocessor line left empty.
std::string_view lastParagraph(std::string_view statement)
{
    auto startsList = [](std::string_view text) { return text.starts_with(',') || (text.starts_with(':') && !text.starts_with("::")); };
    auto endsInList = [](std::string_view text) {
        return text.ends_with(',') || (text.ends_with(':') && !text.ends_with("::") && !text.ends_with("public:") &&
                                       !text.ends_with("protected:") && !text.ends_with("private:"));
    };
    std::string_view paragraph = afterAccessLabels(statement);
    int depth = 0;
    for (std::size_t lineStart = 0, i = 0; i < statement.size(); ++i) {
        if (statement[i] == '(')
            ++depth;
        else if (statement[i] == ')' && depth > 0)
            --depth;
        else if (statement[i] == '\n') {
            if (depth == 0 && trim(statement.substr(lineStart, i - lineStart)).empty()) {
                std::string_view below = afterAccessLabels(statement.substr(i + 1));
                if (!below.empty() && !startsList(below) && !endsInList(trim(statement.substr(0, lineStart))))
                    paragraph = below;
            }
            lineStart = i + 1;
        }
    }
    return paragraph;
}

// What a '{' opens, so that a ';' is read as ending a declaration only where one can stand: the
// class name for the body of a named class, struct or union, empty for a namespace or `extern "C"`
// block, and nothing for anything else (a function body, initializer, enum, lambda), where
// `std::string s(path);` is an object, not a declaration. statement: as `lastParagraph` takes it,
// ending before the '{'. Read whole, a macro call above `namespace testing {` made the namespace a
// body and left every function of 31 files of a test framework kept in another project's tree
// unread (2026-12-09).
std::optional<std::string> declarationScope(std::string_view statement)
{
    auto word = [](std::string_view text) {
        std::size_t n = 0;
        while (n < text.size() && isWordChar(text[n]))
            ++n;
        return text.substr(0, n);
    };
    std::string_view s = lastParagraph(statement);
    // Access labels and a template header come before what the statement declares.
    for (bool stripped = true; stripped;) {
        stripped = false;
        if (std::string_view rest = afterAccessLabels(s); rest.size() != s.size()) {
            s = rest;
            stripped = true;
        }
        if (word(s) == "template") {
            std::size_t open = s.find('<');
            int angle = 0;
            for (std::size_t i = open; open != std::string_view::npos && i < s.size(); ++i) {
                angle += s[i] == '<' ? 1 : s[i] == '>' ? -1
                                                       : 0;
                if (angle == 0) {
                    s = trim(s.substr(i + 1));
                    stripped = true;
                    break;
                }
            }
        }
    }
    const std::string_view first = word(s);
    if (first == "namespace" || first == "extern" || (first == "inline" && word(trim(s.substr(first.size()))) == "namespace"))
        return std::string();
    if ((first != "class" && first != "struct" && first != "union") || s.find_first_of("(=") != std::string_view::npos)
        return std::nullopt;
    // The name is the last word before a base clause, outside template arguments: `class Widget
    // final : public Base`, `class Array<OneD, const DataType>`.
    std::string name;
    int angle = 0;
    for (std::size_t i = first.size(); i < s.size();) {
        if (s[i] == ':' && angle == 0 && (i + 1 >= s.size() || s[i + 1] != ':'))
            break;
        if (std::string_view w = word(s.substr(i)); !w.empty()) {
            if (w != "final" && angle == 0)
                name = w;
            i += w.size();
        } else {
            angle += s[i] == '<' ? 1 : s[i] == '>' && angle > 0 ? -1
                                                                : 0;
            i += s[i] == ':' ? 2 : 1;
        }
    }
    if (name.empty())
        return std::nullopt;
    return name;
}

// The header of the C/C++ function a statement defines or declares. text: its lines, trimmed and
// joined by one space. firstLine: index of the line it starts on.
struct CppHeader {
    std::string text;
    std::string name;
    std::size_t firstLine = 0;
};

// Reads the header out of statement, which is as `lastParagraph` takes it. It is all of the
// statement, however many lines, but for what is not the function's:
// - what `lastParagraph` drops;
// - a requires-clause with its parenthesised expression and the `template <...>` before it, which
//   stay the function's first lines;
// - each function-like macro standing alone in front (`DEPRECATED("x")`), told by having nothing
//   before its name. A destructor has nothing there either, nor a constructor, which is told by
//   ownClass's name or by the member initializer list after its parameters;
// - the member initializer list, whose bases and members are not the function's to be found by.
// The name is the word before the first '(' outside `<...>`, so that neither `Ret (*fn)(...)`'s
// inner list nor an initializer is taken for the parameter list. Nothing when there is no such
// word, or it is a control keyword: `if (x)`, and `for (...) call(x);`, which is a statement and
// not a macro before a header. firstLine: index of the line statement starts on. ownClass: the
// class whose body the statement stands in, or empty.
std::optional<CppHeader> cppHeader(std::string_view statement, std::size_t firstLine, std::string_view ownClass)
{
    std::string_view header = lastParagraph(statement);
    std::optional<std::pair<std::size_t, std::size_t>> list;
    std::string_view name, lead = header;
    for (;;) {
        list = parameterListSpan(header);
        if (!list)
            return std::nullopt;
        std::string_view before = trim(header.substr(0, list->first));
        std::size_t start = before.size();
        while (start > 0 && (isWordChar(before[start - 1]) || before[start - 1] == '~'))
            --start;
        name = before.substr(start);
        std::string_view after = trim(header.substr(list->second + 1));
        if (name != "requires") {
            if (start != 0 || name.empty() || name.front() == '~' || name == ownClass || (after.starts_with(':') && !after.starts_with("::")))
                break;
            if (isControlKeyword(name))
                return std::nullopt;
            lead = after;
        }
        header = after;
    }
    if (name.empty() || isControlKeyword(name))
        return std::nullopt;
    int depth = 0;
    for (std::size_t i = list->second + 1; i < header.size(); ++i) {
        if (header[i] == '(')
            ++depth;
        else if (header[i] == ')')
            --depth;
        else if (header[i] == ':' && depth == 0) {
            if (i + 1 < header.size() && header[i + 1] == ':') {
                ++i;
                continue;
            }
            header = header.substr(0, i);
            break;
        }
    }
    CppHeader result;
    result.name = std::string(name);
    result.firstLine = firstLine + static_cast<std::size_t>(std::count(statement.data(), lead.data(), '\n'));
    for (std::size_t at = 0; at < header.size();) {
        const std::size_t end = std::min(header.find('\n', at), header.size());
        if (std::string_view line = trim(header.substr(at, end - at)); !line.empty())
            result.text += (result.text.empty() ? "" : " ") + std::string(line);
        at = end + 1;
    }
    return result;
}

// The name of the function a cleaned JS/TS header ending before '{' defines, or empty.
std::string jsFunctionName(std::string_view header)
{
    std::string_view h = trim(header);
    if (h.empty())
        return {};
    // Handle `const foo = (...) =>` or `export const foo = async (...) =>`
    if (auto arrow = h.find("=>"); arrow != std::string_view::npos) {
        std::size_t eq = h.find('=');
        if (eq != std::string_view::npos && eq < arrow) {
            std::string_view lhs = trim(h.substr(0, eq));
            // Strip optional TypeScript type annotation `: ...`
            if (auto colon = lhs.find(':'); colon != std::string_view::npos)
                lhs = trim(lhs.substr(0, colon));
            std::size_t end = lhs.size();
            while (end > 0 && (std::isalnum(static_cast<unsigned char>(lhs[end - 1])) || lhs[end - 1] == '_' || lhs[end - 1] == '$'))
                --end;
            std::string_view name = lhs.substr(end);
            if (!name.empty() && !isControlKeyword(name))
                return std::string(name);
        }
        return {};
    }
    std::size_t openParen = h.find('(');
    if (openParen == std::string_view::npos)
        return {};
    std::string_view before = trim(h.substr(0, openParen));
    if (before.empty())
        return {};
    std::size_t end = before.size();
    std::size_t start = end;
    while (start > 0 && (std::isalnum(static_cast<unsigned char>(before[start - 1])) || before[start - 1] == '_' || before[start - 1] == '$'))
        --start;
    std::string_view name = before.substr(start, end - start);
    if (name.empty() || isControlKeyword(name))
        return {};
    return std::string(name);
}

void splitIdentifierTerms(std::string_view text, std::vector<std::string>& out)
{
    std::size_t i = 0;
    while (i < text.size()) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (!std::isalnum(c)) {
            ++i;
            continue;
        }
        std::size_t start = i;
        while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_'))
            ++i;
        std::string_view token = text.substr(start, i - start);
        // Emit full lowered token when it has no underscores and mixes letters/digits (e.g.
        // uint64).
        std::string full;
        bool hasSubsplit = false;
        std::string part;
        auto flushPart = [&] {
            if (part.size() >= 2 || (!part.empty() && std::isdigit(static_cast<unsigned char>(part[0]))))
                out.push_back(part);
            part.clear();
        };
        for (std::size_t k = 0; k < token.size(); ++k) {
            unsigned char ch = static_cast<unsigned char>(token[k]);
            if (ch == '_') {
                hasSubsplit = true;
                flushPart();
                continue;
            }
            bool upper = std::isupper(ch) != 0;
            bool digit = std::isdigit(ch) != 0;
            if (!part.empty()) {
                bool prevUpper = std::isupper(static_cast<unsigned char>(token[k - 1])) != 0;
                bool prevDigit = std::isdigit(static_cast<unsigned char>(token[k - 1])) != 0;
                bool nextLower = (k + 1 < token.size()) && (std::islower(static_cast<unsigned char>(token[k + 1])) != 0);
                if ((upper && (!prevUpper || nextLower)) || (digit != prevDigit)) {
                    hasSubsplit = true;
                    flushPart();
                }
            }
            char low = static_cast<char>(std::tolower(ch));
            part.push_back(low);
            full.push_back(low);
        }
        flushPart();
        if (hasSubsplit && full.size() >= 3 && full.find('_') == std::string::npos)
            out.push_back(std::move(full));
    }
}

void collectRepoSourceFiles(const std::filesystem::path& dir, const std::string& relPrefix,
                            std::vector<std::pair<std::string, std::vector<GrepIgnoreRule>>>& ignoreStack,
                            std::span<const GrepIgnoreRule> exclusions,
                            std::string_view langFilter, std::vector<std::string>& outRelPaths)
{
    std::error_code ec;
    // Load local .gitignore if present
    bool pushedIgnore = false;
    std::filesystem::path gitignorePath = dir / ".gitignore";
    if (std::filesystem::is_regular_file(gitignorePath, ec)) {
        if (auto txt = readFile(pathToUtf8(gitignorePath))) {
            auto rules = parseGrepIgnoreFile(*txt);
            if (!rules.empty()) {
                ignoreStack.emplace_back(relPrefix, std::move(rules));
                pushedIgnore = true;
            }
        }
    }

    auto isIgnored = [&](const std::string& relPath, bool isDir) {
        bool ignored = false;
        for (const auto& [base, rules] : ignoreStack) {
            std::string_view sub = relPath;
            if (!base.empty()) {
                if (!sub.starts_with(base))
                    continue;
                sub.remove_prefix(base.size());
            }
            if (auto d = grepIgnoreDecision(rules, sub, isDir))
                ignored = *d;
        }
        return ignored;
    };

    std::vector<std::pair<std::string, bool>> entries;
    std::filesystem::directory_iterator it(dir, ec);
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        std::string name = pathToUtf8(it->path().filename());
        if (name == ".git" || name == "node_modules" || name == ".venv" || name == "build" ||
            name == ".pytest_cache" || name == ".vscode-test" || name == ".worktrees" || name == ".superpowers")
            continue;
        bool isDir = it->is_directory(ec);
        if (ec) {
            ec.clear();
            continue;
        }
        entries.emplace_back(std::move(name), isDir);
    }
    std::sort(entries.begin(), entries.end());

    for (const auto& [name, isDir] : entries) {
        std::string rel = relPrefix.empty() ? name : (relPrefix + name);
        if ((!exclusions.empty() && grepIgnoreDecision(exclusions, rel, isDir).value_or(false)) || isIgnored(rel, isDir))
            continue;
        if (isDir) {
            collectRepoSourceFiles(dir / pathFromUtf8(name), rel + "/", ignoreStack, exclusions, langFilter, outRelPaths);
        } else {
            std::string lang = languageForPath(rel);
            if (lang.empty())
                continue;
            if (!langFilter.empty() && lang != langFilter)
                continue;
            outRelPaths.push_back(std::move(rel));
        }
    }

    if (pushedIgnore)
        ignoreStack.pop_back();
}

// build/similar/functions.index: the tag; the time the run that wrote it started and the racy
// window (both in the ticks `statFileMeta` gives); the file count; per source file its
// repository-relative path, size, modification time and function count, and per function its first
// and last line, language, name, signature, comment, calls, whether it is a declaration (0 or 1)
// and `memberOf`; then the checksum of everything before it. Bump the tag when this layout or
// anything `extractFileFunctions` emits changes, so that an index written by an older build is
// rebuilt rather than trusted. FSF2: declarations and `memberOf` added. FSF3: definitions in nested
// namespaces and classes. FSF4: a C/C++ header read from its whole statement.
constexpr std::string_view functionIndexTag = "FSF4";

// One source file as the function index last read it.
struct IndexedFile {
    std::uint64_t size = 0;
    std::int64_t mtimeTicks = 0;
    std::vector<IndexedFunction> functions;
};

// The function index as read. racyCutoff: a file modified at or after this time may have changed
// after the index read it without its size or time showing it.
struct FunctionIndex {
    std::int64_t racyCutoff = 0;
    std::map<std::string, IndexedFile> files; // by repository-relative path
};

// The index at path, or nothing when it is missing, truncated, altered or of another tag.
std::optional<FunctionIndex> readFunctionIndex(std::string_view path)
{
    std::error_code ec;
    auto fileSize = std::filesystem::file_size(pathFromUtf8(path), ec);
    if (ec || fileSize < 40 || fileSize > cloneIndexMaxBytes)
        return std::nullopt;
    auto raw = readFile(path);
    if (!raw || raw->size() < 40 || std::string_view(*raw).substr(0, 4) != functionIndexTag)
        return std::nullopt;
    std::string_view bytes(raw->data(), raw->size() - 16);
    if (checksum(bytes) != std::string_view(raw->data() + raw->size() - 16, 16))
        return std::nullopt;
    std::size_t pos = 4;
    std::uint64_t savedTicks = 0, racyWindow = 0;
    std::uint32_t fileCount = 0;
    if (!readU64(bytes, pos, savedTicks) || !readU64(bytes, pos, racyWindow) || !readU32(bytes, pos, fileCount))
        return std::nullopt;
    FunctionIndex index;
    index.racyCutoff = static_cast<std::int64_t>(savedTicks) - static_cast<std::int64_t>(racyWindow);
    for (std::uint32_t f = 0; f < fileCount; ++f) {
        std::string path;
        IndexedFile file;
        std::uint64_t mtime = 0;
        std::uint32_t functionCount = 0;
        if (!readStr(bytes, pos, path) || !readU64(bytes, pos, file.size) || !readU64(bytes, pos, mtime) ||
            !readU32(bytes, pos, functionCount))
            return std::nullopt;
        file.mtimeTicks = static_cast<std::int64_t>(mtime);
        for (std::uint32_t i = 0; i < functionCount; ++i) {
            IndexedFunction fn;
            fn.file = path;
            std::uint32_t first = 0, last = 0, callCount = 0;
            if (!readU32(bytes, pos, first) || !readU32(bytes, pos, last) || !readStr(bytes, pos, fn.lang) ||
                !readStr(bytes, pos, fn.name) || !readStr(bytes, pos, fn.signature) || !readStr(bytes, pos, fn.comment) ||
                !readU32(bytes, pos, callCount))
                return std::nullopt;
            fn.first = static_cast<int>(first);
            fn.last = static_cast<int>(last);
            for (std::uint32_t c = 0; c < callCount; ++c)
                if (!readStr(bytes, pos, fn.calls.emplace_back()))
                    return std::nullopt;
            std::uint32_t declaration = 0;
            if (!readU32(bytes, pos, declaration) || declaration > 1 || !readStr(bytes, pos, fn.memberOf))
                return std::nullopt;
            fn.declaration = declaration == 1;
            file.functions.push_back(std::move(fn));
        }
        index.files.emplace(std::move(path), std::move(file));
    }
    if (pos != bytes.size())
        return std::nullopt;
    return index;
}

// Replaces root's function index with files. startTicks: when the run that read them started.
void writeFunctionIndex(std::string_view root, std::int64_t startTicks, const std::map<std::string, IndexedFile>& files)
{
    std::string bytes(functionIndexTag);
    appendU64(bytes, static_cast<std::uint64_t>(startTicks));
    appendU64(bytes, static_cast<std::uint64_t>(racyGuardWindowTicks()));
    appendU32(bytes, static_cast<std::uint32_t>(files.size()));
    for (const auto& [path, file] : files) {
        appendStr(bytes, path);
        appendU64(bytes, file.size);
        appendU64(bytes, static_cast<std::uint64_t>(file.mtimeTicks));
        appendU32(bytes, static_cast<std::uint32_t>(file.functions.size()));
        for (const IndexedFunction& fn : file.functions) {
            appendU32(bytes, static_cast<std::uint32_t>(fn.first));
            appendU32(bytes, static_cast<std::uint32_t>(fn.last));
            appendStr(bytes, fn.lang);
            appendStr(bytes, fn.name);
            appendStr(bytes, fn.signature);
            appendStr(bytes, fn.comment);
            appendU32(bytes, static_cast<std::uint32_t>(fn.calls.size()));
            for (const std::string& call : fn.calls)
                appendStr(bytes, call);
            appendU32(bytes, fn.declaration ? 1 : 0);
            appendStr(bytes, fn.memberOf);
        }
    }
    bytes += checksum(bytes);
    // A cache that cannot be written costs the next run its reads, which its summary line shows.
    if (bytes.size() <= cloneIndexMaxBytes && makeSimilarCacheDirectory(root))
        writeAtomicIndexFile(joinPath(root, "build/similar/functions.index"), bytes);
}

} // namespace

std::vector<IndexedFunction> attachDeclarations(std::vector<IndexedFunction> functions, DeclarationCounts* counts)
{
    // A function's identity: name, class and parameter types. Two definitions with one identity (an
    // overload's twin under `#if`, a fixture's copy, or an unrelated function in another file)
    // leave no way to tell which a declaration declares, so neither gets it; nor does a definition
    // whose types cannot be read, as in a signature cut at 200 characters.
    using Identity = std::tuple<std::string, std::string, std::string>;
    auto identity = [](const IndexedFunction& fn) -> std::optional<Identity> {
        auto types = parameterTypes(fn.signature);
        if (!types)
            return std::nullopt;
        return Identity{ fn.name, fn.memberOf, std::move(*types) };
    };
    std::map<Identity, std::vector<std::size_t>> definitions, declarations;
    std::set<std::pair<std::string, std::string>> defined; // name and class of every definition
    DeclarationCounts tally;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const IndexedFunction& fn = functions[i];
        if (fn.lang != "cpp")
            continue;
        if (!fn.declaration)
            defined.emplace(fn.name, fn.memberOf);
        if (auto key = identity(fn))
            (fn.declaration ? declarations : definitions)[std::move(*key)].push_back(i);
        else if (fn.declaration)
            ++tally.refused;
        tally.declarations += fn.declaration ? 1 : 0;
    }
    for (const auto& [key, indices] : declarations) {
        auto found = definitions.find(key);
        if (found == definitions.end() || found->second.size() != 1) {
            const bool any = defined.contains({ std::get<0>(key), std::get<1>(key) });
            (any ? tally.refused : tally.undefined) += indices.size();
            continue;
        }
        // The one commented declaration, or the only declaration when none has a comment.
        std::vector<std::size_t> commented;
        std::copy_if(indices.begin(), indices.end(), std::back_inserter(commented),
                     [&](std::size_t i) { return !functions[i].comment.empty(); });
        const std::vector<std::size_t>& candidates = commented.empty() ? indices : commented;
        if (candidates.size() != 1) {
            tally.refused += indices.size();
            continue;
        }
        const IndexedFunction& declaration = functions[candidates.front()];
        functions[found->second.front()].declared = FunctionDeclaration{ declaration.file, declaration.first, declaration.comment };
        ++tally.attached;
        tally.refused += indices.size() - 1;
    }
    std::erase_if(functions, [](const IndexedFunction& fn) { return fn.declaration; });
    if (counts)
        *counts = tally;
    return functions;
}

namespace {

// The directory the function index covers: the repository root, else the working directory.
std::filesystem::path indexRootOf(const std::expected<RepositoryPosition, std::string>& position)
{
    if (position)
        return pathFromUtf8(position->root);
    std::error_code ec;
    return std::filesystem::current_path(ec);
}

} // namespace

std::string repoIndexRoot()
{
    return pathToUtf8(indexRootOf(repositoryPosition()));
}

RepoFunctions indexRepoFunctions(std::span<const GrepIgnoreRule> exclusions, std::string_view langFilter)
{
    // Taken before any file is looked at, so that no file this run reads was modified before it
    // without its time showing that.
    const std::int64_t startTicks = currentFileTimeTicks();
    auto position = repositoryPosition();
    std::filesystem::path rootPath = indexRootOf(position);
    std::vector<std::string> relFiles;
    std::vector<std::pair<std::string, std::vector<GrepIgnoreRule>>> ignoreStack;
    collectRepoSourceFiles(rootPath, "", ignoreStack, exclusions, langFilter, relFiles);

    // Outside a repository there is no cache directory, so nothing is kept between runs.
    FunctionIndex index;
    if (position)
        if (auto read = readFunctionIndex(joinPath(position->root, "build/similar/functions.index")))
            index = std::move(*read);
    RepoFunctions result;
    result.files = relFiles.size();
    std::map<std::string, IndexedFile> kept;
    bool changed = false;
    for (const std::string& rel : relFiles) {
        const std::string path = pathToUtf8(rootPath / pathFromUtf8(rel));
        // Size and time first, then the bytes: a write in between changes the time, and the next
        // run re-reads.
        FileStatMeta meta = statFileMeta(path);
        auto old = index.files.find(rel);
        IndexedFile file;
        bool fresh = old != index.files.end() && meta.exists && old->second.size == meta.size &&
                     old->second.mtimeTicks == meta.mtimeTicks && meta.mtimeTicks < index.racyCutoff;
        if (fresh) {
            file = std::move(old->second);
        } else {
            ++result.reread;
            changed = true;
            auto bytes = readFile(path);
            if (!meta.exists || !bytes) {
                if (old != index.files.end())
                    index.files.erase(old);
                continue;
            }
            file = IndexedFile{ meta.size, meta.mtimeTicks, extractFileFunctions(rel, *bytes) };
        }
        if (old != index.files.end())
            index.files.erase(old);
        result.functions.insert(result.functions.end(), file.functions.begin(), file.functions.end());
        kept.emplace(rel, std::move(file));
    }
    // What is left was not listed: gone, or left out by --exclude or --lang. A filtered run keeps
    // the files the index still vouches for; one that could have changed unseen is dropped, since
    // the index written now carries a later time that would vouch for it.
    const bool filtered = !exclusions.empty() || !langFilter.empty();
    for (auto& [rel, file] : index.files) {
        if (filtered && file.mtimeTicks < index.racyCutoff)
            kept.emplace(rel, std::move(file));
        else
            changed = true;
    }
    if (position && changed)
        writeFunctionIndex(position->root, startTicks, kept);
    result.functions = attachDeclarations(std::move(result.functions), &result.declarations);
    return result;
}

std::vector<IndexedFunction> extractFileFunctions(std::string_view relPath, std::string_view text)
{
    std::vector<IndexedFunction> out;
    std::string lang = languageForPath(relPath);
    if (lang.empty() || text.empty())
        return out;

    std::vector<std::string_view> rawLines = splitLinesPreserveEmpty(text);

    if (lang == "py") {
        auto indentOf = [](std::string_view s) {
            std::size_t n = 0;
            while (n < s.size() && (s[n] == ' ' || s[n] == '\t'))
                n += (s[n] == '\t') ? 4 : 1;
            return n;
        };
        for (std::size_t i = 0; i < rawLines.size(); ++i) {
            std::string_view t = trim(rawLines[i]);
            bool isDef = t.starts_with("def ") || t.starts_with("async def ");
            if (!isDef)
                continue;
            std::size_t nameStart = t.starts_with("async def ") ? 10 : 4;
            std::size_t nameEnd = nameStart;
            while (nameEnd < t.size() && (std::isalnum(static_cast<unsigned char>(t[nameEnd])) || t[nameEnd] == '_'))
                ++nameEnd;
            if (nameEnd == nameStart)
                continue;
            std::string name(t.substr(nameStart, nameEnd - nameStart));
            std::size_t baseIndent = indentOf(rawLines[i]);
            std::size_t last = i;
            for (std::size_t j = i + 1; j < rawLines.size(); ++j) {
                std::string_view jt = trim(rawLines[j]);
                if (jt.empty() || jt.starts_with('#'))
                    continue;
                if (indentOf(rawLines[j]) <= baseIndent)
                    break;
                last = j;
            }
            std::string comment = collectLeadingComment(rawLines, i, true);
            // Capture immediate docstring if present on the first non-empty body line.
            for (std::size_t j = i + 1; j <= last && j <= i + 3; ++j) {
                std::string_view jt = trim(rawLines[j]);
                if (jt.empty())
                    continue;
                if (jt.starts_with("\"\"\"") || jt.starts_with("'''")) {
                    std::string_view delim = jt.substr(0, 3);
                    std::string doc(jt.substr(3));
                    if (auto endPos = doc.find(delim); endPos != std::string::npos) {
                        doc.resize(endPos);
                    } else {
                        for (std::size_t k = j + 1; k <= last && k <= j + 4; ++k) {
                            std::string_view kt = trim(rawLines[k]);
                            if (auto endPos = kt.find(delim); endPos != std::string_view::npos) {
                                if (endPos > 0)
                                    doc += " " + std::string(kt.substr(0, endPos));
                                break;
                            }
                            doc += " " + std::string(kt);
                        }
                    }
                    doc = std::string(trim(doc));
                    if (!doc.empty())
                        comment = comment.empty() ? doc : (comment + " " + doc);
                }
                break;
            }
            if (comment.size() > 300)
                comment.resize(300);
            std::string sig(t);
            if (sig.size() > 200)
                sig.resize(200);
            IndexedFunction fn;
            fn.file = std::string(relPath);
            fn.first = static_cast<int>(i + 1);
            fn.last = static_cast<int>(last + 1);
            fn.lang = lang;
            fn.name = std::move(name);
            fn.signature = std::move(sig);
            fn.comment = std::move(comment);
            fn.calls = collectBodyCalls(rawLines, i + 1, last, fn.name);
            out.push_back(std::move(fn));
        }
        return out;
    }

    // C/C++ and JS/TS
    std::string cleaned = stripCommentsAndStringsCLike(text);
    std::vector<std::string_view> cleanLines = splitLinesPreserveEmpty(cleaned);
    bool isJs = (lang == "js");
    int depth = 0;
    // Per open brace, what `declarationScope` says it opens; statement: the text since the last
    // ';', '{' or '}', a '\n' after each line, and statementLine the line it starts on. innermost:
    // the scope a declaration would stand in, or nothing inside a body.
    std::vector<std::optional<std::string>> scopes;
    std::string statement;
    std::size_t statementLine = 0;
    // The statement before the line's body brace and the scope it stands in; the statement the
    // line's last ';' ended; each with the line it starts on.
    std::string braceStatement, endedStatement;
    std::size_t braceLine = 0, endedLine = 0;
    std::optional<std::string> braceScope;
    // Whether the line continues a preprocessor directive: the line before ended with '\\'.
    bool continued = false;
    // A C/C++ brace inside parentheses opens no body and ends no statement: a default argument
    // (`Options options = {}`), a lambda passed to a call. Reading each as a body lost 25 of this
    // repository's 3,438 definitions once the header came from the statement (2026-12-09). parens:
    // the '(' open in statement. insideParens: per open brace, whether it is one of these, and
    // bracesInParens how many are. afterInner: the last of them has just closed. A word right after
    // it is a new declaration, not the rest of an expression (`Options{}.verbose()`, `{} + x`): the
    // parentheses did not balance (two branches of an `#if` each opening one), the brace was a
    // body, and the statement starts over there.
    int parens = 0;
    std::vector<char> insideParens;
    std::size_t bracesInParens = 0;
    bool afterInner = false;
    auto innermost = [&] { return scopes.empty() ? std::optional<std::string>(std::string()) : scopes.back(); };
    for (std::size_t i = 0; i < cleanLines.size(); ++i) {
        std::string_view line = cleanLines[i];
        int depthAtStart = depth;
        const std::optional<std::string> enclosing = innermost();
        const bool directive = continued || trim(line).starts_with('#');
        continued = directive && trim(line).ends_with('\\');
        // A body opens at file scope or one brace down (a function in a JS function), and at any
        // depth where declarations stand: in a namespace inside a namespace, in a class inside
        // both. Reading only the first brace level gave 622 functions for the 881 C/C++ files of a
        // library written as `namespace A { namespace B {`, and none of its 28 definitions of one
        // method (2026-12-08).
        const bool bodiesOpenHere = depthAtStart <= 1 || enclosing.has_value();
        std::size_t bracePos = std::string_view::npos;
        for (std::size_t c = 0; c < line.size(); ++c) {
            const char ch = line[c];
            if (afterInner && !std::isspace(static_cast<unsigned char>(ch))) {
                afterInner = false;
                if (isWordChar(ch)) {
                    statement.clear();
                    statementLine = i;
                    parens = 0;
                }
            }
            if (ch == '{') {
                const bool inner = !isJs && parens > 0;
                if (!inner && bracePos == std::string_view::npos && (depth <= 1 || innermost())) {
                    bracePos = c;
                    braceStatement = statement;
                    braceLine = statementLine;
                    braceScope = innermost();
                }
                ++depth;
                scopes.push_back(!inner && innermost() ? declarationScope(statement) : std::nullopt);
                insideParens.push_back(inner);
                if (inner) {
                    ++bracesInParens;
                    statement.push_back(ch);
                    continue;
                }
            } else if (ch == '}') {
                if (depth > 0)
                    --depth;
                bool inner = false;
                if (!scopes.empty()) {
                    scopes.pop_back();
                    inner = insideParens.back() != 0;
                    insideParens.pop_back();
                }
                if (inner) {
                    statement.push_back(ch);
                    afterInner = --bracesInParens == 0;
                    continue;
                }
            } else if (ch == ';' && bracesInParens == 0) {
                endedStatement.swap(statement);
                endedLine = statementLine;
            } else {
                if (!directive) {
                    statement.push_back(ch);
                    parens += ch == '(' ? 1 : ch == ')' && parens > 0 ? -1
                                                                      : 0;
                }
                continue;
            }
            statement.clear();
            statementLine = i;
            parens = 0;
        }
        statement.push_back('\n');
        // A definition's header ends at the '{' of its body; a C/C++ declaration's at the ';' that
        // ends a line where declarations stand. A preprocessor line's own text is in no statement,
        // so its brace or ';' finds no header there.
        const bool definition = bracePos != std::string_view::npos && bodiesOpenHere;
        const bool declaration = !definition && !isJs && trim(line).ends_with(';') && innermost();
        if (!declaration && !definition)
            continue;

        std::size_t headerStart = i;
        std::string header, name;
        if (isJs) {
            // One to four lines ending right before the '{', as many as it takes to hold a '('.
            header = std::string(trim(line.substr(0, bracePos)));
            while (headerStart > 0 && headerStart + 3 > i && header.find('(') == std::string::npos) {
                std::string_view prev = trim(cleanLines[headerStart - 1]);
                if (prev.empty() || prev.ends_with(';') || prev.ends_with('{') || prev.ends_with('}') || prev.starts_with('#'))
                    break;
                --headerStart;
                header = std::string(prev) + (header.empty() ? "" : " ") + header;
            }
            if (header.find(';') == std::string::npos && !header.starts_with('#'))
                name = jsFunctionName(header);
        } else {
            // The whole statement. Four lines before the body gave 3,241 of a library's 4,233
            // out-of-class definitions, 170 more under the name of a base class or a member, and
            // missed 822 (2026-12-09).
            auto read = definition ? cppHeader(braceStatement, braceLine, braceScope.value_or(""))
                                   : cppHeader(endedStatement, endedLine, *innermost());
            if (read) {
                header = std::move(read->text);
                name = std::move(read->name);
                headerStart = read->firstLine;
            }
        }
        if (name.empty())
            continue;
        if (declaration) {
            // An object, not a function: initialised by a call (`int n = count(x)`), with literals
            // (`Widget w(1, 2)`), with a braced value (`Widget w(Options{})`), or with string
            // literals the cleaning blanked (`std::string s("x")`); or a call with no type before
            // it (`std::filesystem::remove(path)`). After the list an '=' is followed by `0`,
            // `default` or `delete` and nothing else. Not an initializer: the '=' of a template
            // parameter's default, inside angle brackets, and the brace of a default argument,
            // after an '=' inside the list. A typedef names a function type, not a function.
            auto types = parameterTypes(header);
            auto span = parameterListSpan(header);
            if (!types || !span || header.starts_with("typedef "))
                continue;
            const std::string_view head = header;
            bool initialised = false;
            int angle = 0;
            for (std::size_t j = 0; j < head.size(); ++j) {
                if (j < span->first) {
                    angle += head[j] == '<' ? 1 : head[j] == '>' && angle > 0 ? -1
                                                                              : 0;
                    initialised = initialised || (head[j] == '=' && angle == 0);
                }
                if (head[j] == '{')
                    initialised = initialised || j < span->first || j > span->second || !trim(head.substr(0, j)).ends_with('=');
            }
            bool quoted = false;
            for (std::size_t j = headerStart; j <= i; ++j)
                quoted = quoted || rawLines[j].find_first_of("\"'") != std::string_view::npos;
            std::string_view returns = trim(head.substr(0, span->first));
            returns.remove_suffix(name.size());
            while (returns.ends_with("::")) {
                returns.remove_suffix(2);
                while (!returns.empty() && isWordChar(returns.back()))
                    returns.remove_suffix(1);
            }
            const std::size_t assigned = head.find('=', span->second);
            const std::string_view assignedTo = assigned == std::string_view::npos ? "0" : trim(head.substr(assigned + 1));
            if (initialised ||
                (quoted && trim(head.substr(span->first + 1, span->second - span->first - 1)).empty()) ||
                (trim(returns).empty() && name != *innermost() && !name.starts_with('~')) ||
                (assignedTo != "0" && assignedTo != "default" && assignedTo != "delete"))
                continue;
            IndexedFunction fn;
            fn.file = std::string(relPath);
            fn.first = static_cast<int>(headerStart + 1);
            fn.last = static_cast<int>(i + 1);
            fn.lang = lang;
            fn.name = std::move(name);
            fn.signature = header.size() > 200 ? header.substr(0, 200) : header;
            fn.comment = collectLeadingComment(rawLines, headerStart, false);
            fn.declaration = true;
            // A friend declared in a class body is a free function, not a member.
            fn.memberOf = header.starts_with("friend ") ? std::string() : *innermost();
            out.push_back(std::move(fn));
            continue;
        }

        // Find matching closing '}' for the brace opened at (i, bracePos)
        int bodyDepth = depthAtStart;
        std::size_t last = i;
        bool closed = false;
        for (std::size_t j = i; j < cleanLines.size() && !closed; ++j) {
            std::size_t startCol = (j == i) ? bracePos : 0;
            for (std::size_t c = startCol; c < cleanLines[j].size(); ++c) {
                if (cleanLines[j][c] == '{')
                    ++bodyDepth;
                else if (cleanLines[j][c] == '}') {
                    --bodyDepth;
                    if (bodyDepth == depthAtStart) {
                        last = j;
                        closed = true;
                        break;
                    }
                }
            }
        }
        if (!closed)
            continue;

        IndexedFunction fn;
        fn.file = std::string(relPath);
        fn.first = static_cast<int>(headerStart + 1);
        fn.last = static_cast<int>(last + 1);
        fn.lang = lang;
        fn.name = std::move(name);
        fn.signature = header.size() > 200 ? header.substr(0, 200) : header;
        fn.comment = collectLeadingComment(rawLines, headerStart, false);
        fn.calls = collectBodyCalls(cleanLines, i, last, fn.name);
        if (!isJs) {
            fn.memberOf = memberQualifier(header);
            if (fn.memberOf.empty())
                fn.memberOf = enclosing.value_or("");
        }
        out.push_back(std::move(fn));
    }
    return out;
}

std::expected<Thesaurus, std::string> parseThesaurus(std::string_view text)
{
    Thesaurus thesaurus;
    std::set<std::string, std::less<>> grouped;
    std::size_t number = 0;
    for (std::string_view line : splitLines(text)) {
        ++number;
        const std::string where = "line " + std::to_string(number) + ": ";
        line = trim(line.substr(0, line.find('#')));
        const bool filler = line.starts_with("filler:");
        if (filler)
            line.remove_prefix(std::string_view("filler:").size());
        std::vector<std::string> words;
        for (std::size_t at = 0; at < line.size();) {
            std::size_t end = line.find_first_of(" \t", at);
            end = end == std::string_view::npos ? line.size() : end;
            if (std::string_view word = line.substr(at, end - at); !word.empty()) {
                // The form `splitIdentifierTerms` gives a part of an identifier; anything else
                // would never match.
                if (word.size() < 2 || !std::all_of(word.begin(), word.end(), [](char c) { return c >= 'a' && c <= 'z'; }))
                    return std::unexpected(where + "'" + std::string(word) + "' is not two or more lowercase ASCII letters");
                if (filler ? grouped.contains(word) : thesaurus.filler.contains(word))
                    return std::unexpected(where + "'" + std::string(word) + "' is both filler and in a group");
                words.emplace_back(word);
            }
            at = end + 1;
        }
        if (filler) {
            thesaurus.filler.insert(words.begin(), words.end());
            continue;
        }
        if (words.empty())
            continue;
        if (words.size() < 2)
            return std::unexpected(where + "a group needs two or more words");
        for (const std::string& word : words) {
            grouped.insert(word);
            std::vector<std::string>& others = thesaurus.synonyms[word];
            for (const std::string& other : words)
                if (other != word)
                    others.push_back(other);
            std::sort(others.begin(), others.end());
            others.erase(std::unique(others.begin(), others.end()), others.end());
        }
    }
    return thesaurus;
}

namespace {

// toolkit/synonyms.txt, compiled in by build.sh; similarTests.cpp's
// thesaurusParsesAndRejectsMalformedGroups fails on any error, so one here is a build that skipped
// the tests.
const Thesaurus& compiledThesaurus()
{
    static const Thesaurus thesaurus = [] {
        auto parsed = parseThesaurus(std::string_view(synonymWordsText, synonymWordsSize));
        if (!parsed)
            throw std::runtime_error("toolkit/synonyms.txt: " + parsed.error());
        return std::move(*parsed);
    }();
    return thesaurus;
}

// How many edits a misspelled word or name of length characters may hold and still match: none
// below 4 characters, 1 for 4 to 7, 2 from 8. A convention (about one edit per four characters, the
// "auto" fuzziness of common text search engines), not a derived constant: a knob to re-measure.
std::size_t typoBound(std::size_t length)
{
    return length < 4 ? 0 : length < 8 ? 1
                                       : 2;
}

// The optimal-string-alignment distance between a and b (insertions, deletions, substitutions and
// swaps of adjacent characters, one edit each, no character edited twice), or bound + 1 when it is
// more than bound. Strings whose lengths differ by more than bound are that far apart already; only
// cells within bound of the diagonal are computed, since a path leaving that band costs more than
// bound; and a row with no cell within bound ends the computation.
std::size_t typoDistance(std::string_view a, std::string_view b, std::size_t bound)
{
    const std::size_t n = a.size(), m = b.size(), over = bound + 1;
    if ((n > m ? n - m : m - n) > bound)
        return over;
    // Rows i - 2, i - 1 and i of the edit table; cells outside the band stay `over`.
    std::vector<std::size_t> before(m + 1, over), previous(m + 1, over), current(m + 1, over);
    for (std::size_t j = 0; j <= std::min(m, bound); ++j)
        previous[j] = j;
    for (std::size_t i = 1; i <= n; ++i) {
        std::fill(current.begin(), current.end(), over);
        current[0] = std::min(i, over);
        std::size_t best = current[0];
        for (std::size_t j = i > bound ? i - bound : 1; j <= std::min(m, i + bound); ++j) {
            std::size_t edit = std::min({ previous[j] + 1, current[j - 1] + 1, previous[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1) });
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
                edit = std::min(edit, before[j - 2] + 1);
            current[j] = std::min(edit, over);
            best = std::min(best, current[j]);
        }
        if (best > bound)
            return over;
        std::swap(before, previous);
        std::swap(previous, current);
    }
    return previous[m];
}

} // namespace

std::vector<SimilarFindHit> searchFunctionsByIntent(std::span<const IndexedFunction> functions, std::string_view query,
                                                    std::size_t limit, FindNotes* notes)
{
    if (notes)
        *notes = FindNotes{};
    // The query without whitespace, matched against each name the way seek matches file names.
    // Names are ASCII (`cppHeader` and `jsFunctionName` keep ASCII letters, digits, '_', '~' and
    // '$'), so folding ASCII case suffices, and a query with any other byte names nothing.
    std::string squashed;
    for (char c : query)
        if (!std::isspace(static_cast<unsigned char>(c)))
            squashed.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    auto ascii = [](std::string_view text) {
        return std::all_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 128; });
    };
    const bool nameable = !squashed.empty() && ascii(squashed);
    const std::size_t firstWord = query.find_first_not_of(" \t\r\n\f\v");
    const std::size_t lastWord = query.find_last_not_of(" \t\r\n\f\v");
    const bool severalWords =
        firstWord != query.npos && query.substr(firstWord, lastWord - firstWord + 1).find_first_of(" \t\r\n\f\v") != query.npos;
    const std::u32string points(squashed.begin(), squashed.end());
    const std::size_t nameBound = typoBound(squashed.size());
    auto nameMatch = [&](const std::string& name) -> std::optional<TextScore> {
        if (!nameable || !ascii(name))
            return std::nullopt;
        std::string lower = lowered(name);
        auto match = scoreText(lower, squashed, points);
        // A subsequence of one or two characters is in most names. So are the letters of several
        // words in a long name: on this repository "slurp a file" matched, as a subsequence,
        // `spellCommandReportsUnknownWordsAndPassesCleanFiles`. Only one word abbreviates a name.
        if (match && match->tier == 3 && (squashed.size() < 3 || severalWords))
            match.reset();
        if (!match && nameBound != 0)
            if (std::size_t distance = typoDistance(squashed, lower, nameBound); distance <= nameBound)
                match = TextScore{ 4, distance, 0, name.size() };
        return match;
    };

    const Thesaurus& thesaurus = compiledThesaurus();
    std::vector<std::string> qTerms;
    splitIdentifierTerms(query, qTerms);
    if ((qTerms.empty() && !nameable) || functions.empty() || limit == 0)
        return {};
    std::sort(qTerms.begin(), qTerms.end());
    qTerms.erase(std::unique(qTerms.begin(), qTerms.end()), qTerms.end());
    // A request's filler words (need, routine, into) carry no intent, yet are parts of names
    // (`formatInto`): BM25 leaves them out while another word remains. The name tiers above still
    // see the whole query, so `format into` names `formatInto`.
    auto filler = [&](const std::string& word) { return thesaurus.filler.contains(word); };
    if (!std::all_of(qTerms.begin(), qTerms.end(), filler)) {
        if (notes)
            std::copy_if(qTerms.begin(), qTerms.end(), std::back_inserter(notes->dropped), filler);
        std::erase_if(qTerms, filler);
    }

    struct DocTerms {
        std::unordered_map<std::string, double> tf;
        double length = 0.0;
    };
    std::vector<DocTerms> docs(functions.size());
    std::unordered_map<std::string, std::size_t> df;
    double totalLen = 0.0;

    auto addField = [](std::string_view text, double weight, DocTerms& doc) {
        std::vector<std::string> terms;
        splitIdentifierTerms(text, terms);
        for (const std::string& t : terms) {
            doc.tf[t] += weight;
            doc.length += weight;
        }
    };

    for (std::size_t i = 0; i < functions.size(); ++i) {
        const IndexedFunction& fn = functions[i];
        DocTerms& doc = docs[i];
        addField(fn.name, 3.0, doc);
        addField(fn.comment, 2.0, doc);
        // The declaration's comment is searched as comment text, since a C/C++ helper's doc comment
        // is usually on its header declaration only, but is left out of the length BM25 normalises
        // by: counted, it ranks a documented helper below an undocumented one for words both
        // already match (`lowered` fell from 1 to 9 for "make a string lowercase"; README,
        // "--find", has both request sets measured each way). The same text twice says nothing new.
        if (fn.declared && fn.declared->comment != fn.comment) {
            std::vector<std::string> terms;
            splitIdentifierTerms(fn.declared->comment, terms);
            for (const std::string& term : terms)
                doc.tf[term] += 2.0;
        }
        addField(fn.signature, 1.5, doc);
        for (const std::string& c : fn.calls)
            addField(c, 1.0, doc);
        totalLen += doc.length;
        for (const auto& [term, _] : doc.tf)
            ++df[term];
    }

    // A query word and its synonyms are one concept, which scores a function by the member it
    // scores best on: a function naming two members, or a query listing two, counts once. literal:
    // the words of the query, or a misspelled word's replacements, which also match as a prefix; a
    // synonym matches only whole.
    struct Concept {
        std::set<std::string> literal;
        std::set<std::string> members;
    };
    std::vector<Concept> concepts;
    auto addConcept = [&](const std::string& word, std::span<const std::string> synonyms) {
        auto same = std::find_if(concepts.begin(), concepts.end(), [&](const Concept& c) { return c.members.contains(word); });
        Concept& idea = same != concepts.end() ? *same : concepts.emplace_back();
        idea.literal.insert(word);
        idea.members.insert(word);
        idea.members.insert(synonyms.begin(), synonyms.end());
    };
    // A query word no function has, nor begins (the prefix fallback below), nor the thesaurus
    // lists, is scored as the words at the fewest edits from it within `typoBound`; a word some
    // function has is never replaced, and a listed word is known vocabulary, so slurp never becomes
    // slurm.
    for (const std::string& qt : qTerms) {
        const auto listed = thesaurus.synonyms.find(qt);
        bool known = listed != thesaurus.synonyms.end() || df.contains(qt) ||
                     (qt.size() >= 4 && std::any_of(df.begin(), df.end(), [&](const auto& entry) {
                          return entry.first.size() > qt.size() && entry.first.starts_with(qt);
                      }));
        const std::size_t bound = typoBound(qt.size());
        std::size_t fewest = bound + 1;
        std::vector<std::string> nearest;
        if (!known && bound != 0) {
            for (const auto& [term, _] : df) {
                std::size_t distance = typoDistance(qt, term, bound);
                if (distance < fewest) {
                    fewest = distance;
                    nearest.clear();
                }
                if (distance == fewest && distance <= bound)
                    nearest.push_back(term);
            }
        }
        if (nearest.empty()) {
            const std::span<const std::string> synonyms =
                listed != thesaurus.synonyms.end() ? std::span<const std::string>(listed->second) : std::span<const std::string>();
            addConcept(qt, synonyms);
            if (notes) {
                std::vector<std::string> present;
                std::copy_if(synonyms.begin(), synonyms.end(), std::back_inserter(present),
                             [&](const std::string& synonym) { return df.contains(synonym); });
                if (!present.empty())
                    notes->expanded[qt] = std::move(present);
            }
            continue;
        }
        std::sort(nearest.begin(), nearest.end());
        for (const std::string& replacement : nearest)
            addConcept(replacement, {});
        if (notes)
            notes->corrected[qt] = std::move(nearest);
    }

    const double N = static_cast<double>(functions.size());
    const double avgLen = std::max(1.0, totalLen / N);
    constexpr double k1 = 1.5;
    constexpr double b = 0.75;
    // n: how many functions have the term.
    auto bm25Idf = [&](double n) { return std::log((N - n + 0.5) / (n + 0.5) + 1.0); };
    auto bm25 = [&](double n, double tf, const DocTerms& doc) {
        return bm25Idf(n) * (tf * (k1 + 1.0)) / (tf + k1 * (1.0 - b + b * (doc.length / avgLen)));
    };
    // A concept is one term to BM25: its document frequency is the number of functions having any
    // member, so a rare spelling (del) weighs no more than the common word (delete) it stands for.
    std::vector<double> conceptDf;
    for (const Concept& idea : concepts)
        conceptDf.push_back(static_cast<double>(std::count_if(docs.begin(), docs.end(), [&](const DocTerms& doc) {
            return std::any_of(idea.members.begin(), idea.members.end(), [&](const std::string& m) { return doc.tf.contains(m); });
        })));
    // How a result reports a concept: its literal words (the query's, or a misspelled word's
    // replacement), joined by '/' when the query named two members of one concept. weights: each
    // concept's inverse document frequency, BM25's own, so that coverage weighs a rare word as the
    // score does; total: their sum.
    std::vector<std::string> conceptNames;
    std::vector<double> weights;
    double total = 0.0;
    for (std::size_t c = 0; c < concepts.size(); ++c) {
        std::string joined;
        for (const std::string& word : concepts[c].literal)
            joined += (joined.empty() ? "" : "/") + word;
        conceptNames.push_back(std::move(joined));
        weights.push_back(bm25Idf(conceptDf[c]));
        total += weights.back();
    }
    std::vector<bool> matchedSomewhere(concepts.size(), false);

    // literal: a literal word scored, not only synonyms.
    struct Ranked {
        SimilarFindHit hit;
        bool literal = false;
    };
    std::vector<Ranked> hits;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const DocTerms& doc = docs[i];
        double score = 0.0;
        bool literal = false;
        std::vector<std::string> matched, missing;
        double covered = 0.0;
        for (std::size_t c = 0; c < concepts.size(); ++c) {
            const Concept& idea = concepts[c];
            double best = 0.0;
            for (const std::string& member : idea.members) {
                double s = 0.0;
                if (auto it = doc.tf.find(member); it != doc.tf.end()) {
                    s = bm25(conceptDf[c], it->second, doc);
                } else if (member.size() >= 4 && idea.literal.contains(member)) {
                    // Deterministic prefix fallback (e.g. `escap` -> `escape`, `serializ` ->
                    // `serialize`)
                    for (const auto& [term, tf] : doc.tf)
                        if (term.size() > member.size() && term.starts_with(member))
                            s = std::max(s, 0.5 * bm25(static_cast<double>(df.find(term)->second), tf, doc));
                }
                best = std::max(best, s);
                literal = literal || (s > 0.0 && idea.literal.contains(member));
            }
            score += best;
            // Matched exactly when the concept added to the score: what the ranking used.
            (best > 0.0 ? matched : missing).push_back(conceptNames[c]);
            if (best > 0.0) {
                covered += weights[c];
                matchedSomewhere[c] = true;
            }
        }
        auto match = nameMatch(functions[i].name);
        if (score > 0.0 || match)
            hits.push_back(Ranked{ SimilarFindHit{ score, functions[i], match, isTestPath(functions[i].file, {}), std::move(matched),
                                                   std::move(missing), total > 0.0 ? covered / total : 0.0 },
                                   literal });
    }
    if (notes)
        for (std::size_t c = 0; c < concepts.size(); ++c)
            if (!matchedSomewhere[c])
                notes->unmatched.push_back(conceptNames[c]);

    // Every name match before every BM25-only hit, each by seek's order; no weight blends the two.
    // Among BM25 hits, those outside test code first (a test calls the helper it tests and repeats
    // its words, but is not the code to reuse), then those a query word matched before those only
    // its synonyms did, each by score. The README has the measurement behind both orders.
    std::sort(hits.begin(), hits.end(), [](const Ranked& ra, const Ranked& rb) {
        const SimilarFindHit& a = ra.hit;
        const SimilarFindHit& b = rb.hit;
        if (a.nameMatch.has_value() != b.nameMatch.has_value())
            return a.nameMatch.has_value();
        if (a.nameMatch) {
            const TextScore& x = *a.nameMatch;
            const TextScore& y = *b.nameMatch;
            if (std::tie(x.tier, x.gaps, x.start, x.length) != std::tie(y.tier, y.gaps, y.start, y.length))
                return std::tie(x.tier, x.gaps, x.start, x.length) < std::tie(y.tier, y.gaps, y.start, y.length);
        } else if (a.test != b.test) {
            return b.test;
        } else if (ra.literal != rb.literal) {
            return ra.literal;
        } else if (std::fabs(a.score - b.score) > 1e-9) {
            return a.score > b.score;
        }
        return std::tie(a.fn.file, a.fn.first, a.fn.name) < std::tie(b.fn.file, b.fn.first, b.fn.name);
    });
    if (hits.size() > limit)
        hits.resize(limit);
    std::vector<SimilarFindHit> ranked;
    for (Ranked& r : hits)
        ranked.push_back(std::move(r.hit));
    return ranked;
}

std::vector<SimilarFunctionHit> findLikeFunctions(std::span<const SimilarUnit> units, std::string_view file, int first, int last,
                                                  std::size_t limit)
{
    if (units.empty() || limit == 0)
        return {};
    ShinglePassIndex index = buildShinglePassIndex(units);
    return queryShinglePassIndex(
        index, [&](std::uint32_t u) -> const std::string& { return units[u].file; }, file, first, last, limit);
}

// --- Copies on the parser's trees (`--source`): the engine is match.cpp's `sourceMatch`; this
// reads the command line and the lines a range, --changed or --base selects.

namespace {

// Implements `forge similar --source`. args: every argument after "similar". Returns the engine's
// code, or 2 after a named error.
int similarSourceCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    const std::string name = "forge similar: ";
    auto fail = [&](const std::string& message) {
        say(err, name + message + "\n");
        return 2;
    };
    SourceMatchRequest request;
    request.jobs = std::max(1u, std::thread::hardware_concurrency());
    bool all = false;
    bool changed = false;
    std::optional<std::string> baseRev;
    std::vector<SimilarQuery> ranges;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view argument = args[i];
        const std::string_view flag = argument.substr(0, argument.find('='));
        if (argument == "--source")
            continue;
        if (argument == "--all")
            all = true;
        else if (argument == "--changed")
            changed = true;
        else if (argument == "--text")
            request.text = true;
        else if (argument == "--no-tests")
            request.noTests = true;
        else if (argument == "--candidates")
            request.candidates = true;
        else if (argument == "--base") {
            if (baseRev || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return fail("--base requires exactly one local revision");
            baseRev = std::string(args[++i]);
        } else if (flag == "--top" || flag == "--jobs") {
            const std::string_view value = flag.size() < argument.size() ? argument.substr(flag.size() + 1) : i + 1 < args.size() ? args[++i]
                                                                                                                                  : std::string_view{};
            // --jobs: 256 threads is past any machine this runs on; --top: a million entries is
            // past any repository's list.
            const unsigned high = flag == "--jobs" ? 256 : 1000000;
            unsigned parsed = 0;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (value.empty() || error != std::errc{} || end != value.data() + value.size() || parsed < (flag == "--jobs" ? 1u : 0u) || parsed > high)
                return fail(std::string(flag) + " takes a number from " + (flag == "--jobs" ? "1 to 256" : "0 to 1000000") + ", not '" + std::string(value) + "'");
            (flag == "--jobs" ? request.jobs : request.top) = parsed;
        } else if (flag == "--min-tokens")
            return fail("--min-tokens is gone from --source: a pair is a copy when its anchors hold 30 tokens or half of "
                        "the smaller unit, a bar the engine fixes (see --help), not a knob");
        else if (flag == "--like" || flag == "--find" || flag == "--explain" || flag == "--compile-commands" || flag == "--min-bits" ||
                 flag == "--cross-file" || flag == "--lang" || flag == "--exclude")
            return fail(std::string(flag) + " is for the IR modes and cannot be combined with --source");
        else if (argument.starts_with("-"))
            return fail("unknown option " + std::string(argument));
        else {
            auto query = parseQuery(argument);
            if (!query)
                return fail(query.error());
            ranges.push_back(std::move(*query));
        }
    }
    if (all + changed + baseRev.has_value() + !ranges.empty() != 1)
        return fail("--source takes one of: ranges, --changed, --base <rev> or --all");
    if (request.candidates && request.text)
        return fail("--candidates is for the JSON output, not --text");

    if (!all) {
        // The lines selected, by file below the repository's top.
        auto position = repositoryPosition();
        if (!position)
            return fail(position.error());
        const std::string& root = position->root;
        auto below = [&](const std::string& path) { return underRoot(path, root).value_or(slashes(path)); };
        auto& selected = request.selected.emplace();
        if (!ranges.empty()) {
            auto tracked = listTrackedFiles(".", hasSourceExtension);
            if (!tracked)
                return fail(tracked.error());
            std::unordered_set<std::string> known;
            for (const FormatTarget& target : *tracked)
                known.insert(normalizedPath(below(target.path)));
            for (const SimilarQuery& range : ranges) {
                auto file = pathBelowRoot(root, position->prefix, range.file);
                if (!file)
                    return fail(file.error());
                if (!known.contains(normalizedPath(*file)))
                    return fail(range.file + ": not a C or C++ source file that git tracks");
                selected[normalizedPath(*file)].push_back(LineRange{ range.first, range.last });
            }
        } else if (changed) {
            auto targets = listChangedFiles(".", hasSourceExtension);
            if (!targets)
                return fail(targets.error());
            for (const FormatTarget& target : *targets) {
                const std::string file = below(target.path);
                auto bytes = readFile(joinPath(root, file));
                auto now = bytes ? decodeSource(*bytes) : std::unexpected(bytes.error());
                auto before = decodeSource(target.base);
                if (!now || !before)
                    return fail(file + ": " + (!now ? now.error() : "its HEAD version: " + before.error()));
                if (auto lines = changedLines(before->text, now->text); !lines.empty())
                    selected[normalizedPath(file)] = std::move(lines);
            }
        } else {
            auto scope = readBranchScope(root, *baseRev, [](const std::string& file) { return hasSourceExtension(file); });
            if (!scope)
                return fail(scope.error());
            if (auto clean = checkBranchCheckout(root, scope->head); !clean)
                return fail(clean.error());
            for (auto& [file, lines] : scope->changed)
                if (!lines.empty())
                    selected[normalizedPath(file)] = std::move(lines);
        }
        if (selected.empty() && ranges.empty()) {
            // Nothing to list, so nothing is parsed.
            say(err, name + (baseRev ? "no source file has added or modified lines in the branch\n" : "no source file has changed lines\n"));
            if (!request.text)
                say(out, "{\"groups\":[],\"summary\":{\"total\":0,\"returned\":0}}\n");
            return 0;
        }
    }
    return sourceMatch(request, out, err);
}

} // namespace

int similarCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    const std::string name = "forge similar: ";
    bool all = false;
    bool changed = false;
    bool likeMode = false;
    CloneTriage triage;
    std::optional<std::string> baseRev;
    std::optional<std::string> findQuery;
    std::string langFilter;
    std::string compileCommands;
    std::vector<GrepIgnoreRule> exclusions;
    std::size_t limit = 10;
    std::optional<std::uint64_t> top; // --top: rows for exact clone queries, results for --find and --like
    std::vector<SimilarQuery> queries;
    for (std::string_view argument : args) {
        if (argument == "--help" || argument == "-h") {
            sayHelp(out, similarHelp());
            return 0;
        }
    }
    // --source runs the match engine; an option that steers the IR modes beside it is a mistake to
    // name, not to ignore.
    if (std::find(args.begin(), args.end(), "--source") != args.end())
        return similarSourceCommand(args, out, err);
    if (!args.empty() && args.front() == "--explain")
        return similarExplainCommand(args.subspan(1), out, err);
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view argument = args[i];
        if (argument == "--all")
            all = true;
        else if (argument == "--changed")
            changed = true;
        else if (argument == "--like")
            likeMode = true;
        else if (argument == "--cross-file")
            triage.crossFile = true;
        else if (argument == "--no-tests")
            triage.noTests = true;
        else if (argument == "--text")
            triage.text = true;
        else if (argument == "--top" || argument.starts_with("--top=") || argument == "--min-bits" || argument.starts_with("--min-bits=")) {
            std::size_t equal = argument.find('=');
            std::string_view flag = argument.substr(0, equal);
            std::string_view value = equal != std::string_view::npos ? argument.substr(equal + 1)
                                     : i + 1 < args.size()           ? args[++i]
                                                                     : std::string_view{};
            if (flag == "--top") {
                top = parseUnsignedInt64(value);
                if (!top || *top > SIZE_MAX) {
                    say(err, name + "--top expects a nonnegative integer\n");
                    return 2;
                }
            } else {
                double bits = 0;
                if (value.empty()) {
                    say(err, name + "--min-bits expects a finite, nonnegative number\n");
                    return 2;
                }
                auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), bits);
                if (error != std::errc() || end != value.data() + value.size() || !std::isfinite(bits) || bits < 0) {
                    say(err, name + "--min-bits expects a finite, nonnegative number\n");
                    return 2;
                }
                triage.minBits = bits;
            }
        } else if (argument == "--base") {
            if (baseRev || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-')) {
                say(err, name + "--base requires exactly one local revision\n");
                return 2;
            }
            baseRev = std::string(args[++i]);
        } else if (argument == "--find") {
            if (i + 1 >= args.size()) {
                say(err, name + "missing query after --find\n");
                return 2;
            }
            findQuery = std::string(args[++i]);
        } else if (argument == "--lang") {
            if (i + 1 >= args.size()) {
                say(err, name + "missing language after --lang (cpp, js, py)\n");
                return 2;
            }
            langFilter = lowered(args[++i]);
            if (langFilter != "cpp" && langFilter != "js" && langFilter != "py") {
                say(err, name + "unknown --lang '" + langFilter + "' (expected cpp, js, or py)\n");
                return 2;
            }
        } else if (argument == "--exclude" || argument.starts_with("--exclude=")) {
            std::string_view pattern;
            if (argument.starts_with("--exclude="))
                pattern = argument.substr(std::string_view("--exclude=").size());
            else if (i + 1 < args.size() && !args[i + 1].starts_with("--"))
                pattern = args[++i];
            auto rule = parseGrepIgnoreLine(pattern);
            if (!rule || rule->negate) {
                say(err, name + "--exclude expects a nonempty gitignore pattern without negation\n");
                return 2;
            }
            exclusions.push_back(std::move(*rule));
        } else if (auto cc = parseCompileCommandsFlag(args, i, compileCommands); !cc) {
            say(err, name + cc.error() + "\n");
            return 2;
        } else if (*cc) {
            continue;
        } else if (auto retired = retiredOption("similar", argument)) {
            say(err, name + *retired + "\n");
            return 2;
        } else if (argument.starts_with("-")) {
            say(err, name + "unknown option " + std::string(argument) + "\n");
            return 2;
        } else {
            auto query = parseQuery(argument);
            if (!query) {
                say(err, name + query.error() + "\n");
                return 2;
            }
            queries.push_back(std::move(*query));
        }
    }

    // One --top: the rows of an exact clone query, or the results of --find and --like.
    if (top && (findQuery || likeMode)) {
        if (*top == 0 || *top > 10000) {
            say(err, name + "--top expects an integer in 1..10000 with --find or --like\n");
            return 2;
        }
        limit = static_cast<std::size_t>(*top);
    } else if (top) {
        triage.top = static_cast<std::size_t>(*top);
    }
    if (triage.enabled() && likeMode) {
        say(err, name + "--min-bits, --cross-file, --no-tests, and --text are only for exact clone queries\n");
        return 2;
    }
    if ((triage.top || triage.minBits || triage.crossFile || triage.noTests) && findQuery) {
        say(err, name + "--min-bits, --cross-file, and --no-tests are only for exact clone queries\n");
        return 2;
    }
    if (!exclusions.empty() && !findQuery) {
        say(err, name + "--exclude is only for --find\n");
        return 2;
    }

    // Proactive intent search mode (--find): fast, polyglot, no compile_commands.json required.
    if (findQuery) {
        if (all || changed || baseRev || likeMode || !queries.empty()) {
            say(err, name + "--find cannot be combined with ranges, --changed, --base, --all, or --like\n");
            return 2;
        }
        auto started = std::chrono::steady_clock::now();
        RepoFunctions repo = indexRepoFunctions(exclusions, langFilter);
        const std::size_t indexedFiles = repo.files;
        const std::vector<IndexedFunction>& allFunctions = repo.functions;
        FindNotes notes;
        auto hits = searchFunctionsByIntent(allFunctions, *findQuery, limit, &notes);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        char elapsed[32];
        std::snprintf(elapsed, sizeof elapsed, "%.1f", ms);
        const DeclarationCounts& declared = repo.declarations;
        say(err, name + "indexed " + std::to_string(indexedFiles) + " files (" + std::to_string(repo.reread) + " re-read, " +
                     std::to_string(indexedFiles - repo.reread) + " from the index), " + std::to_string(allFunctions.size()) +
                     " functions, " + std::to_string(declared.declarations) + " declarations (" + std::to_string(declared.attached) +
                     " attached, " + std::to_string(declared.refused) + " refused, " + std::to_string(declared.undefined) +
                     " without a definition), " + std::to_string(hits.size()) + " hits, " + elapsed + " ms\n");
        // A rewritten, widened or dropped word is said, so that a near or synonym match never reads
        // as an exact one.
        auto sayRewritten = [&](std::string_view verb, const std::map<std::string, std::vector<std::string>>& rewritten,
                                std::string_view why) {
            if (rewritten.empty())
                return;
            std::string words;
            for (const auto& [word, replacements] : rewritten) {
                words += (words.empty() ? "" : ", ") + word + " ->";
                for (std::size_t r = 0; r < replacements.size(); ++r)
                    words += (r ? " or " : " ") + replacements[r];
            }
            say(err, name + std::string(verb) + " " + words + " (" + std::string(why) + ")\n");
        };
        sayRewritten("corrected", notes.corrected, "words no function has");
        sayRewritten("expanded", notes.expanded, "synonyms searched too");
        auto joinWords = [](const std::vector<std::string>& words, std::string_view separator) {
            std::string joined;
            for (const std::string& word : words)
                joined += (joined.empty() ? "" : std::string(separator)) + word;
            return joined;
        };
        if (!notes.dropped.empty())
            say(err, name + "dropped " + joinWords(notes.dropped, ", ") + " (filler words)\n");
        if (!notes.unmatched.empty())
            say(err, name + "unmatched " + joinWords(notes.unmatched, ", ") + " (no function has them)\n");

        constexpr std::string_view matchKinds[] = { "exact", "prefix", "substring", "subsequence", "typo" };
        auto kind = [&](const SimilarFindHit& hit) { return hit.nameMatch ? matchKinds[hit.nameMatch->tier] : "bm25"; };
        if (triage.text) {
            std::string lines;
            for (const SimilarFindHit& hit : hits) {
                lines += hit.fn.file + ":" + std::to_string(hit.fn.first) + ": " + hit.fn.signature + "  [" + std::string(kind(hit));
                if (hit.nameMatch && hit.nameMatch->tier == 4)
                    lines += " " + std::to_string(hit.nameMatch->gaps);
                char coverage[16];
                std::snprintf(coverage, sizeof coverage, " %.2f", hit.coverage);
                lines += coverage;
                if (!hit.missing.empty())
                    lines += " missing " + joinWords(hit.missing, ",");
                lines += "]\n";
            }
            say(out, lines);
            return 0;
        }

        JsonWriter json;
        json.beginObject()
            .key("query")
            .string(*findQuery)
            .key("indexedFiles")
            .integer(indexedFiles)
            .key("indexedFunctions")
            .integer(allFunctions.size());
        for (const auto& [key, rewritten] : { std::pair{ "corrected", &notes.corrected }, std::pair{ "expanded", &notes.expanded } }) {
            json.key(key).beginObject();
            for (const auto& [word, replacements] : *rewritten) {
                json.key(word).beginArray();
                for (const std::string& replacement : replacements)
                    json.string(replacement);
                json.endArray();
            }
            json.endObject();
        }
        auto words = [&](std::string_view key, const std::vector<std::string>& list) {
            json.key(key).beginArray();
            for (const std::string& word : list)
                json.string(word);
            json.endArray();
        };
        words("dropped", notes.dropped);
        words("unmatched", notes.unmatched);
        json.key("results").beginArray();
        for (const SimilarFindHit& hit : hits) {
            json.beginObject().key("score").number(hit.score, 2).key("match").string(kind(hit));
            if (hit.nameMatch && hit.nameMatch->tier == 4)
                json.key("distance").integer(hit.nameMatch->gaps);
            json.key("coverage").number(hit.coverage, 2);
            words("matched", hit.matched);
            words("missing", hit.missing);
            json.key("test").boolean(hit.test).key("file").string(hit.fn.file).key("first").integer(hit.fn.first).key("last").integer(hit.fn.last).key("lang").string(hit.fn.lang).key("name").string(hit.fn.name).key("signature").string(hit.fn.signature).key("comment").string(hit.fn.comment).key("calls").beginArray();
            for (const std::string& c : hit.fn.calls)
                json.string(c);
            json.endArray();
            if (const auto& declared = hit.fn.declared)
                json.key("declared").beginObject().key("file").string(declared->file).key("line").integer(declared->line).key("comment").string(declared->comment).endObject();
            json.endObject();
        }
        json.endArray().endObject();
        say(out, json.text() + "\n");
        return 0;
    }

    if (likeMode && (all || changed || baseRev || queries.empty())) {
        say(err, name + "--like requires one or more <file>:<first>-<last> ranges (not --changed, --base, or --all)\n");
        return 2;
    }
    if (!likeMode) {
        if (int modes = (all ? 1 : 0) + (changed ? 1 : 0) + (baseRev ? 1 : 0) + (queries.empty() ? 0 : 1); modes != 1) {
            say(err, name + (modes == 0 ? "give <file>:<first>-<last> ranges, --changed, --base, --all, --like, --explain, or --find\n"
                                        : "give ranges, --changed, --base, --all, --like, or --find, not a mix\n"));
            return 2;
        }
    }
    auto position = repositoryPosition();
    if (!position) {
        say(err, name + position.error() + "\n");
        return 2;
    }
    const std::string& root = position->root;
    auto database = readDatabaseUnits(root, compileCommands);
    if (!database) {
        say(err, name + database.error() + "\n");
        return 2;
    }
    const std::vector<DatabaseUnit>& units = *database;

    std::optional<BranchScope> branch;
    if (baseRev) {
        auto scope = readBranchScope(root, *baseRev, [&](const std::string& file) {
            if (findUnit(units, file) != nullptr)
                return true;
            if (hasFormatExtension(file))
                say(err, name + file + " is not a unit in compile_commands.json, skipped\n");
            return false;
        });
        if (!scope) {
            say(err, name + scope.error() + "\n");
            return 2;
        }
        branch = std::move(*scope);
        if (branch->changed.empty()) {
            say(err, name + "no unit has added or modified lines in the branch\n");
            if (triage.enabled())
                writeCloneTriage(out, triage, {}, false, &*branch, {});
            else {
                JsonWriter json;
                writeBranchGroups(json, *branch, {});
                say(out, json.text() + "\n");
            }
            return 0;
        }
    }

    // The ranges to ask about, before anything is compiled: a file that is not a unit is an error
    // now, and nothing changed means nothing to compile.
    std::vector<SimilarQuery> ranges;
    if (!all && !branch) {
        if (changed) {
            auto targets = listChangedFiles(".");
            if (!targets) {
                say(err, name + targets.error() + "\n");
                return 2;
            }
            for (const FormatTarget& target : *targets) {
                std::string file = underRoot(target.path, root).value_or(slashes(target.path));
                const DatabaseUnit* unit = findUnit(units, file);
                if (unit == nullptr) {
                    say(err, name + file + " is not a unit in compile_commands.json, skipped\n");
                    continue;
                }
                auto bytes = readFile(target.path);
                auto text = bytes ? decodeSource(*bytes) : std::unexpected(bytes.error());
                auto base = decodeSource(target.base);
                if (!text || !base) {
                    say(err, name + file + ": " + (!text ? text.error() : base.error()) + "\n");
                    return 2;
                }
                for (const LineRange& range : changedLines(base->text, text->text))
                    ranges.push_back(SimilarQuery{ unit->file, range.first, range.last });
            }
            if (ranges.empty()) {
                say(err, name + "no unit has changed lines\n");
                if (triage.enabled())
                    writeCloneTriage(out, triage, {}, false, nullptr, {});
                else
                    say(out, JsonWriter().beginObject().key("ranges").beginArray().endArray().endObject().text() + "\n");
                return 0;
            }
        } else {
            for (const SimilarQuery& query : queries) {
                auto unit = unitForPath(units, root, position->prefix, query.file);
                if (!unit) {
                    say(err, name + unit.error() + "\n");
                    return 2;
                }
                ranges.push_back(SimilarQuery{ (*unit)->file, query.first, query.last });
            }
        }
    }

    auto started = std::chrono::steady_clock::now();
    const std::size_t jobs = units.size() * 2;
    const std::string manifestPath = joinPath(root, "build/similar/manifest.bin");
    const std::string cloneIndexPath = joinPath(root, "build/similar/groups.index");
    const std::string shingleIndexPath = joinPath(root, "build/similar/shingles.index");

    // A flag per unit, set for the units a query names (--base, --changed, ranges), so that only
    // their raw groups are read back from the index.
    std::vector<std::uint8_t> wantedUnits;
    const std::vector<std::uint8_t>* wantedUnitsPtr = nullptr;
    if (!likeMode && !all) {
        wantedUnits.assign(units.size(), 0u);
        if (branch) {
            for (std::size_t u = 0; u < units.size(); ++u)
                if (branch->changed.contains(normalizedPath(units[u].file)))
                    wantedUnits[u] = 1u;
        } else {
            for (const SimilarQuery& range : ranges)
                for (std::size_t u = 0; u < units.size(); ++u)
                    if (units[u].file == range.file)
                        wantedUnits[u] = 1u;
        }
        wantedUnitsPtr = &wantedUnits;
    }

    // The summary line on err: compiles from the cache, tokens per pass, detail (each part ending
    // ", "), then seconds since started to the millisecond, since a warm index hit takes a few.
    auto saySummary = [&](std::size_t cachedCount, std::uint64_t inlTokens, std::uint64_t sepTokens,
                          const std::string& detail) {
        double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        char elapsed[32];
        std::snprintf(elapsed, sizeof elapsed, "%.3f", seconds);
        say(err, name + std::to_string(cachedCount) + " of " + std::to_string(jobs) + " compiles came from the cache, " +
                     std::to_string(inlTokens) + " tokens as built and " + std::to_string(sepTokens) + " with -fno-inline, " +
                     detail + elapsed + " s\n");
    };

    auto formatLikeJson = [&](const ShingleCorpusIndex& corpus, std::size_t cachedCount, std::uint64_t inlTokens,
                              std::uint64_t sepTokens, bool indexHit) {
        auto unitFileOf = [&](std::uint32_t u) -> const std::string& { return units[u].file; };
        JsonWriter json;
        json.beginObject().key("ranges").beginArray();
        for (const SimilarQuery& range : ranges) {
            auto inlHits = queryShinglePassIndex(corpus.inlined, unitFileOf, range.file, range.first, range.last, limit * 2);
            auto sepHits = queryShinglePassIndex(corpus.separate, unitFileOf, range.file, range.first, range.last, limit * 2);
            std::unordered_map<std::string, SimilarFunctionHit> best;
            for (auto& list : { inlHits, sepHits }) {
                for (const SimilarFunctionHit& h : list) {
                    std::string key = h.file + '\0' + std::to_string(h.first) + ',' + std::to_string(h.last);
                    auto it = best.find(key);
                    if (it == best.end() || h.similarity > it->second.similarity)
                        best[key] = h;
                }
            }
            std::vector<SimilarFunctionHit> merged;
            merged.reserve(best.size());
            for (auto& [_, h] : best)
                merged.push_back(std::move(h));
            std::sort(merged.begin(), merged.end(), likeHitBefore);
            if (merged.size() > limit)
                merged.resize(limit);

            json.beginObject()
                .key("file")
                .string(range.file)
                .key("first")
                .integer(range.first)
                .key("last")
                .integer(range.last)
                .key("similar")
                .beginArray();
            for (const SimilarFunctionHit& h : merged) {
                json.beginObject()
                    .key("similarity")
                    .number(h.similarity, 3)
                    .key("sharedShingles")
                    .integer(h.sharedShingles)
                    .key("here")
                    .beginObject()
                    .key("function")
                    .string(h.hereFunction)
                    .key("first")
                    .integer(h.hereFirst)
                    .key("last")
                    .integer(h.hereLast)
                    .endObject()
                    .key("match")
                    .beginObject()
                    .key("file")
                    .string(h.file)
                    .key("function")
                    .string(h.function)
                    .key("first")
                    .integer(h.first)
                    .key("last")
                    .integer(h.last)
                    .endObject()
                    .endObject();
            }
            json.endArray().endObject();
        }
        json.endArray().endObject();
        saySummary(cachedCount, inlTokens, sepTokens, indexHit ? "shingle index hit, " : "");
        say(out, json.text() + "\n");
    };

    // Prints the summary line and the groups for the manifest fast path and the compiling path
    // alike; returns the exit code. deduped: groups already passed through dropNestedGroups.
    // failed: a unit did not compile.
    auto formatGroups = [&](std::vector<SimilarGroup> groups, bool deduped, std::size_t cachedCount,
                            std::uint64_t inlTokens, std::uint64_t sepTokens, bool indexHit, bool failed) {
        saySummary(cachedCount, inlTokens, sepTokens,
                   std::to_string(groups.size()) + " groups, " + (indexHit ? "clone index hit, " : ""));
        if (branch) {
            if (auto clean = checkBranchCheckout(root, branch->head); !clean) {
                say(err, name + clean.error() + "\n");
                return 2;
            }
            groups = selectBranchGroups(*branch, std::move(groups));
        } else if (all && !deduped) {
            groups = dropNestedGroups(std::move(groups));
        }
        if (triage.enabled()) {
            writeCloneTriage(out, triage, std::move(groups), all, branch ? &*branch : nullptr, ranges);
            return failed ? 2 : 0;
        }
        JsonWriter json;
        if (branch) {
            json.reserve(groups.size() * 128);
            writeBranchGroups(json, *branch, groups);
        } else if (all) {
            json.reserve(groups.size() * 512);
            json.beginObject().key("groups").beginArray();
            for (const SimilarGroup& group : groups) {
                json.beginObject().key("bits").number(group.bits, 1).key("tokens").integer(group.tokens).key("occurrences");
                writeOccurrences(json, group.occurrences);
                json.endObject();
            }
            json.endArray().endObject();
        } else {
            json.reserve(groups.size() * 128);
            json.beginObject().key("ranges").beginArray();
            for (const SimilarQuery& range : ranges) {
                json.beginObject().key("file").string(range.file).key("first").integer(range.first).key("last").integer(range.last);
                json.key("matches").beginArray();
                for (const SimilarMatch& match : coveringGroups(groups, range.file, range.first, range.last)) {
                    json.beginObject().key("bits").number(match.bits, 1).key("tokens").integer(match.tokens).key("here");
                    writeOccurrences(json, match.here);
                    json.key("occurrences");
                    writeOccurrences(json, match.others);
                    json.endObject();
                }
                json.endArray().endObject();
            }
            json.endArray().endObject();
        }
        say(out, json.text() + "\n");
        return failed ? 2 : 0;
    };

    // Fast path: validate the persistent corpus manifest once and read only the needed index
    // section.
    if (!units.empty()) {
        if (auto manifest = validateCorpusManifest(manifestPath, root, units)) {
            std::uint64_t inlTokens = 0, sepTokens = 0;
            for (std::size_t u = 0; u < units.size(); ++u) {
                inlTokens += manifest->passes[2 * u].tokenCount;
                sepTokens += manifest->passes[2 * u + 1].tokenCount;
            }
            if (likeMode) {
                std::string sKey = shingleIndexKey(units, manifest->passes);
                if (auto corpus = readShingleIndex(shingleIndexPath, sKey, units)) {
                    formatLikeJson(*corpus, jobs, inlTokens, sepTokens, true);
                    return 0;
                }
            } else {
                std::string cKey = cloneIndexKey(units, manifest->passes);
                auto indexed = all ? readCloneIndexAll(cloneIndexPath, cKey, units)
                                   : readCloneIndexRaw(cloneIndexPath, cKey, units, wantedUnitsPtr);
                if (indexed)
                    return formatGroups(std::move(*indexed), all, jobs, inlTokens, sepTokens, true, false);
            }
        }
    }

    // Slow/incremental path: compile or validate every unit in both passes on workers using the
    // compact binary .tok cache and a shared per-run validation cache.
    std::int64_t validationStartTicks = currentFileTimeTicks();
    std::vector<std::string> clangs(units.size());
    PinnedClangs pinned;
    for (std::size_t u = 0; u < units.size(); ++u) {
        auto clang = pinned.find(units[u].command);
        if (!clang) {
            say(err, name + clang.error() + "\n");
            return 2;
        }
        clangs[u] = std::move(*clang);
    }
    int workers = similarWorkers(jobs, availablePhysicalBytes());
    say(err, name + std::to_string(units.size()) + " units, " + std::to_string(jobs) + " IR compiles, " + std::to_string(workers) +
                 " workers, " + std::to_string(availablePhysicalBytes() >> 20) + " MB free\n");
    ValidationCache validationCache;
    std::vector<PassResult> results(jobs);
    std::atomic<std::size_t> nextJob{ 0 };
    // Every unit's as-built pass comes first, so a -fno-inline pass finds its unit's bitcode made
    // or being made; it holds a worker waiting only when few units compile, when a worker is free
    // anyway.
    std::vector<UnitFrontEnd> frontEnds(units.size());
    auto work = [&] {
        for (std::size_t job = nextJob++; job < jobs; job = nextJob++) {
            const std::size_t u = job % units.size();
            const std::size_t pass = job / units.size();
            const DatabaseUnit& unit = units[u];
            PassResult& result = results[2 * u + pass];
            auto tok = compileUnitTokensCached(clangs[u], unit.command, pass == 0, root, unit.absolute, &validationCache,
                                               &result.resolvedDeps, &frontEnds[u]);
            if (!tok) {
                result.error = tok.error();
                continue;
            }
            result.fromCache = tok->fromCache;
            result.functions = std::move(tok->functions);
            result.tokenFingerprint = hashFunctions(result.functions);
            result.tokenCount = countFunctionTokens(result.functions);
        }
    };
    std::vector<std::thread> threads;
    for (int w = 1; w < workers; ++w)
        threads.emplace_back(work);
    work();
    for (std::thread& thread : threads)
        thread.join();

    std::vector<SimilarUnit> inlined;
    std::vector<SimilarUnit> separate;
    std::size_t cached = 0;
    int errors = 0;
    std::uint64_t inlTokens = 0, sepTokens = 0;
    for (std::size_t u = 0; u < units.size(); ++u) {
        for (std::size_t pass = 0; pass < 2; ++pass) {
            PassResult& result = results[2 * u + pass];
            cached += result.fromCache ? 1 : 0;
            if (!result.error.empty()) {
                // Both passes of a unit that does not compile fail alike: name it once.
                if (pass == 0 || result.error != results[2 * u].error) {
                    say(err, name + result.error + "\n");
                    ++errors;
                }
                continue;
            }
            (pass == 0 ? inlTokens : sepTokens) += result.tokenCount;
            (pass == 0 ? inlined : separate).push_back(SimilarUnit{ units[u].file, std::move(result.functions) });
        }
    }

    if (errors == 0 && !units.empty())
        saveCorpusManifest(manifestPath, root, validationStartTicks, clangs, units, results, validationCache);

    if (likeMode) {
        std::optional<ShingleCorpusIndex> indexedShingles;
        std::string sKey;
        if (errors == 0 && !units.empty()) {
            sKey = shingleIndexKey(units, results);
            indexedShingles = readShingleIndex(shingleIndexPath, sKey, units);
        }
        ShingleCorpusIndex corpus;
        bool hit = indexedShingles.has_value();
        if (hit) {
            corpus = std::move(*indexedShingles);
        } else {
            corpus.inlined = buildShinglePassIndex(inlined);
            corpus.separate = buildShinglePassIndex(separate);
            if (errors == 0 && !units.empty())
                saveShingleIndex(shingleIndexPath, sKey, corpus);
        }
        formatLikeJson(corpus, cached, inlTokens, sepTokens, hit);
        return errors == 0 ? 0 : 2;
    }

    std::optional<std::vector<SimilarGroup>> indexed;
    std::string indexKey;
    if (errors == 0 && !units.empty()) {
        indexKey = cloneIndexKey(units, results);
        indexed = all ? readCloneIndexAll(cloneIndexPath, indexKey, units)
                      : readCloneIndexRaw(cloneIndexPath, indexKey, units, wantedUnitsPtr);
    }
    std::vector<SimilarGroup> groups;
    bool allAlreadyDeduped = false;
    if (indexed) {
        groups = std::move(*indexed);
        allAlreadyDeduped = all;
    } else {
        groups = findSimilarGroups(inlined, separate);
        if (errors == 0 && !units.empty()) {
            std::vector<SimilarGroup> deduped = dropNestedGroups(groups);
            saveCloneIndex(cloneIndexPath, indexKey, units, groups, deduped);
            if (all) {
                groups = std::move(deduped);
                allAlreadyDeduped = true;
            }
        }
    }
    return formatGroups(std::move(groups), allAlreadyDeduped, cached, inlTokens, sepTokens, indexed.has_value(), errors != 0);
}
