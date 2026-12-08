// forge du: fast parallel disk-usage and space-hog analyzer.
// The pure core (argument parsing, filters, duration parsing, hardlink deduplication, aggregation,
// trimming and rendering) takes its directory contents from a DuSource, so it runs and is tested on
// every platform on a synthetic tree. Only the Windows DuSource (GetFileInformationByHandleEx with
// FileIdExtdDirectoryInfo) lives under #ifdef _WIN32; elsewhere duCommand names "Windows only".
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace {

// Entries listed in each issue sample (access denied, reparse points, errors). Counts stay exact;
// the sample only keeps the document bounded.
constexpr std::size_t sampleLimit = 20;

// Default for --top: children kept per directory.
constexpr std::uint64_t defaultTop = 20;

// Largest --depth. Each level nests two JSON containers (object, children array), and forge's JSON
// parser, which --pretty and `forge json` use, rejects nesting past 128; 32 levels use about 68.
constexpr std::uint64_t maxDepth = 32;

// Seconds between progress lines on stderr; a scan faster than this prints none.
constexpr std::chrono::seconds progressInterval{ 1 };

std::string duUsage()
{
    return "usage: forge du [options] [path...]\n"
           "\n"
           "Disk usage of each path (default \".\"), logical and allocated (on-disk) bytes\n"
           "per directory. Symlinks and junctions are reported, never followed. NTFS\n"
           "hardlinks are counted once (by file ID).\n"
           "\n"
           "options:\n"
           "  --depth N          list directories N levels below each path (default 1;\n"
           "                     0 = totals only; max 32); deeper directories are included\n"
           "                     in their ancestor's totals\n"
           "  --top N            keep the N largest children per directory and rows in\n"
           "                     --by-ext (default 20)\n"
           "  --largest-files N  also list the N largest files\n"
           "  --ext a,b          count only files with these extensions\n"
           "                     (case-insensitive, with or without a dot; repeatable)\n"
           "  --by-ext           also summarize bytes per extension\n"
           "  --older-than X     count only files last written before X: N followed by\n"
           "                     s, m, h, d or w (30d, 12h) ago, or a UTC date\n"
           "                     YYYY-MM-DD\n"
           "  --sort logical|allocated\n"
           "                     what orders children, --largest-files, and --by-ext\n"
           "                     rows (default allocated)\n"
           "  -j, --jobs N       directory-listing threads, 1..64 (default: the smaller\n"
           "                     of 4 and the hardware threads)\n"
           "  --text             plain text with human-readable sizes instead of JSON\n"
           "  --pretty           indented JSON\n"
           "  --                 end of options\n"
           "\n"
           "newestModified (per directory, ISO-8601 UTC; --text shows the date) is the last\n"
           "    write of the newest counted file at or below it: files only, not folders;\n"
           "    null when it holds none. Filters apply.\n"
           "stdout: one JSON document (roots, totals, hardlinks, reparsePoints,\n"
           "    accessDeniedCount, errorCount, complete, truncated). complete is false\n"
           "    when any directory could not be read: totals then miss it. truncated is\n"
           "    true when --top, --largest-files, or issue samples cut a list.\n"
           "exit codes: 0 scanned (check complete), 1 a path cannot be opened or the\n"
           "            platform is unsupported, 2 invalid arguments. Windows only.\n";
}

// One file kept from a listing. Hardlinks of one file share idLo and idHi (both 0: unknown).
struct FileRec {
    std::uint64_t idLo = 0;
    std::uint64_t idHi = 0;
    std::uint64_t logical = 0;
    std::uint64_t allocated = 0;
    std::uint32_t nameOffset = 0;
    std::uint16_t nameLength = 0;
    bool duplicate = false;
};

// One scanned directory. Created by the worker that lists its parent and filled only by the worker
// that lists it, so the tree needs no lock.
struct DirNode {
    DirNode* parent = nullptr;
    std::string name;
    std::vector<DirNode*> children;
    std::vector<FileRec> files;
    std::string names;
    std::uint64_t volume = 0;
    std::uint32_t rank = 0;
    std::uint64_t logical = 0;
    std::uint64_t allocated = 0;
    std::uint64_t fileCount = 0;
    std::uint64_t dirCount = 0;
    std::uint64_t ownLogical = 0;
    std::uint64_t ownAllocated = 0;
    std::uint64_t ownFiles = 0;
    // Last write of the newest kept file at or below this directory; empty when there is none. Only
    // files count, not folders. aggregate() folds the children in.
    std::optional<std::int64_t> newest;
};

enum class SortKey { Allocated, Logical };

struct Options {
    std::optional<std::string> olderThan;
    std::vector<std::string> exts;
    std::vector<std::string> roots;
    std::uint64_t depth = 1;
    std::uint64_t top = defaultTop;
    std::uint64_t largestFiles = 0;
    SortKey sort = SortKey::Allocated;
    unsigned threads = 0;
    bool byExt = false;
    bool text = false;
    bool pretty = false;
    bool help = false;
};

char lowerAscii(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string lowerAscii(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = lowerAscii(c);
    return out;
}

// The extension of a file name, with its dot ("a.tar.gz" -> ".gz"); empty when the only dot leads
// or ends the name (".gitignore", "a.").
std::string_view extensionOf(std::string_view name)
{
    std::size_t dot = name.rfind('.');
    if (dot == name.npos || dot == 0 || dot + 1 == name.size())
        return {};
    return name.substr(dot);
}

bool equalsLower(std::string_view text, std::string_view lowerText)
{
    if (text.size() != lowerText.size())
        return false;
    for (std::size_t i = 0; i < text.size(); ++i)
        if (lowerAscii(text[i]) != lowerText[i])
            return false;
    return true;
}

// Days from 1970-01-01 to a proleptic Gregorian date (Howard Hinnant's civil-from-days inverse).
std::int64_t daysFromCivil(std::int64_t year, unsigned month, unsigned day)
{
    year -= month <= 2;
    std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    std::int64_t yearOfEra = year - era * 400;
    std::int64_t dayOfYear = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    std::int64_t dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
    return era * 146097 + dayOfEra - 719468;
}

// Formats Unix seconds as an ISO-8601 UTC time (YYYY-MM-DDTHH:MM:SSZ); Hinnant's civil-from-days.
std::string formatDuTime(std::int64_t unixSeconds)
{
    std::int64_t days = unixSeconds / 86400;
    std::int64_t rest = unixSeconds % 86400;
    if (rest < 0) {
        rest += 86400;
        --days;
    }
    days += 719468;
    std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    std::int64_t dayOfEra = days - era * 146097;
    std::int64_t yearOfEra = (dayOfEra - dayOfEra / 1460 + dayOfEra / 36524 - dayOfEra / 146096) / 365;
    std::int64_t dayOfYear = dayOfEra - (365 * yearOfEra + yearOfEra / 4 - yearOfEra / 100);
    std::int64_t monthIndex = (5 * dayOfYear + 2) / 153;
    std::int64_t day = dayOfYear - (153 * monthIndex + 2) / 5 + 1;
    std::int64_t month = monthIndex < 10 ? monthIndex + 3 : monthIndex - 9;
    std::int64_t year = yearOfEra + era * 400 + (month <= 2 ? 1 : 0);
    char text[48];
    std::snprintf(text, sizeof(text), "%04lld-%02lld-%02lldT%02lld:%02lld:%02lldZ", static_cast<long long>(year), static_cast<long long>(month),
                  static_cast<long long>(day), static_cast<long long>(rest / 3600), static_cast<long long>(rest / 60 % 60),
                  static_cast<long long>(rest % 60));
    return text;
}

// Joins a parent path and a child name with '/', without doubling a separator the parent ends in.
std::string joinPath(const std::string& base, std::string_view name)
{
    std::string out = base;
    if (!out.empty() && out.back() != '/' && out.back() != '\\')
        out += '/';
    out += name;
    return out;
}

// Parses the command line after "du". Returns the options, or the named error for exit code 2.
std::expected<Options, std::string> parseOptions(std::span<const std::string_view> args)
{
    Options options;
    bool onlyRoots = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (onlyRoots || arg.empty() || arg[0] != '-') {
            options.roots.emplace_back(arg);
            continue;
        }
        if (arg == "--help" || arg == "-h") {
            options.help = true;
            continue;
        }
        if (arg == "--") {
            onlyRoots = true;
            continue;
        }
        if (arg == "--by-ext") {
            options.byExt = true;
            continue;
        }
        if (arg == "--text") {
            options.text = true;
            continue;
        }
        if (arg == "--pretty") {
            options.pretty = true;
            continue;
        }
        bool takesValue = arg == "--depth" || arg == "--top" || arg == "--largest-files" || arg == "--ext" ||
                          arg == "--older-than" || arg == "--sort" || arg == "-j" || arg == "--jobs";
        if (!takesValue) {
            if (auto retired = retiredOption("du", arg))
                return std::unexpected("forge du: " + *retired);
            return std::unexpected("forge du: unknown option '" + std::string(arg) + "'");
        }
        if (i + 1 >= args.size())
            return std::unexpected("forge du: " + std::string(arg) + " needs a value");
        std::string_view value = args[++i];
        if (arg == "--ext") {
            while (true) {
                std::size_t comma = value.find(',');
                std::string_view token = value.substr(0, comma);
                if (token.starts_with('.'))
                    token.remove_prefix(1);
                if (token.empty() || token.find_first_of("./\\") != token.npos)
                    return std::unexpected("forge du: invalid --ext entry in '" + std::string(args[i]) + "'");
                options.exts.push_back("." + lowerAscii(token));
                if (comma == value.npos)
                    break;
                value.remove_prefix(comma + 1);
            }
        } else if (arg == "--older-than") {
            options.olderThan = std::string(value);
        } else if (arg == "--sort") {
            if (value == "allocated")
                options.sort = SortKey::Allocated;
            else if (value == "logical")
                options.sort = SortKey::Logical;
            else
                return std::unexpected("forge du: invalid --sort value '" + std::string(value) + "' (expected logical or allocated)");
        } else {
            std::optional<std::uint64_t> number = parseUnsignedInt64(value);
            if (!number)
                return std::unexpected("forge du: invalid " + std::string(arg) + " value '" + std::string(value) + "'");
            if (arg == "--depth") {
                if (*number > maxDepth)
                    return std::unexpected("forge du: --depth must be at most " + std::to_string(maxDepth));
                options.depth = *number;
            } else if (arg == "--top") {
                if (*number == 0)
                    return std::unexpected("forge du: --top must be at least 1");
                options.top = *number;
            } else if (arg == "--largest-files") {
                options.largestFiles = *number;
            } else {
                if (*number == 0 || *number > 64)
                    return std::unexpected("forge du: " + std::string(arg) + " must be 1..64");
                options.threads = static_cast<unsigned>(*number);
            }
        }
    }
    if (options.text && options.pretty)
        return std::unexpected("forge du: --text and --pretty cannot be combined");
    if (options.roots.empty() && !options.help)
        options.roots.push_back(".");
    return options;
}

// A root as the user typed it (forward slashes, no trailing separator) is what reports show.
std::string displayRoot(std::string_view arg)
{
    std::string path = slashes(std::string(arg));
    while (path.size() > 1 && path.back() == '/' && !(path.size() == 3 && path[1] == ':'))
        path.pop_back();
    return path;
}

// Whether two roots (as reported) are the same directory or one lies inside the other, compared by
// their text ignoring ASCII case. A shared file would otherwise be attributed to one root only.
bool rootsOverlap(const std::string& a, const std::string& b)
{
    std::string x = lowerAscii(a);
    std::string y = lowerAscii(b);
    if (x.size() > y.size())
        std::swap(x, y);
    if (!y.starts_with(x))
        return false;
    return y.size() == x.size() || x.back() == '/' || y[x.size()] == '/';
}

// One scanned run: the shared state of the worker threads.
struct Scan {
    const DuSource& source;
    const Options& options;
    std::optional<std::int64_t> cutoff;
    bool keepNames;

    Scan(const DuSource& sourceIn, const Options& optionsIn, std::optional<std::int64_t> cutoffIn, bool keepNamesIn)
        : source(sourceIn), options(optionsIn), cutoff(cutoffIn), keepNames(keepNamesIn)
    {
    }

    struct Task {
        DirNode* node;
        std::string path;
    };
    struct Worker {
        std::deque<DirNode> arena;
    };
    struct Reparse {
        std::string path;
        std::uint32_t tag;
    };
    struct Issue {
        std::string path;
        std::string message;
    };

    std::mutex mutex;
    std::condition_variable wake;
    std::vector<Task> stack;
    std::size_t pending = 0;
    std::string failure;
    std::vector<std::string> denied;
    std::vector<Issue> errors;
    std::vector<Reparse> reparse;
    std::atomic<std::uint64_t> filesSeen{ 0 };
    std::atomic<std::uint64_t> dirsSeen{ 0 };

    // The path to report for node: the root as typed, then each name below it.
    static std::string displayPath(const DirNode* node)
    {
        std::vector<const DirNode*> chain;
        for (; node != nullptr; node = node->parent)
            chain.push_back(node);
        std::string path = chain.back()->name;
        for (std::size_t i = chain.size() - 1; i-- > 0;)
            path = joinPath(path, chain[i]->name);
        return path;
    }

    bool wanted(const DuEntry& entry) const
    {
        if (cutoff && entry.mtime >= *cutoff)
            return false;
        if (options.exts.empty())
            return true;
        std::string_view ext = extensionOf(entry.name);
        return std::ranges::any_of(options.exts, [&](const std::string& want) { return equalsLower(ext, want); });
    }

    // Lists one directory, adds its files and reports its subdirectories as new tasks.
    void process(Worker& worker, const Task& task)
    {
        DuListing listing = source.list(task.path);
        DirNode* node = task.node;
        if (listing.status == DuListing::Status::Denied) {
            std::lock_guard lock(mutex);
            denied.push_back(displayPath(node));
        } else if (listing.status == DuListing::Status::Failed) {
            std::lock_guard lock(mutex);
            errors.push_back({ displayPath(node), listing.message });
        }
        std::vector<Task> next;
        std::vector<Reparse> links;
        std::uint64_t files = 0;
        for (DuEntry& entry : listing.entries) {
            if (entry.isLink) {
                links.push_back({ joinPath(displayPath(node), entry.name), entry.reparseTag });
            } else if (entry.isDir) {
                DirNode& child = worker.arena.emplace_back();
                child.parent = node;
                child.name = entry.name;
                child.volume = node->volume;
                node->children.push_back(&child);
                next.push_back({ &child, joinPath(task.path, entry.name) });
            } else {
                ++files;
                if (!wanted(entry))
                    continue;
                if (entry.name.size() > UINT16_MAX)
                    throw std::length_error("a file name longer than 65535 bytes");
                FileRec rec;
                rec.idLo = entry.id.lo;
                rec.idHi = entry.id.hi;
                rec.logical = entry.logicalBytes;
                rec.allocated = entry.allocatedBytes;
                if (keepNames) {
                    rec.nameOffset = static_cast<std::uint32_t>(node->names.size());
                    rec.nameLength = static_cast<std::uint16_t>(entry.name.size());
                    node->names += entry.name;
                }
                node->files.push_back(rec);
                node->newest = std::max(node->newest.value_or(entry.mtime), entry.mtime);
            }
        }
        filesSeen += files;
        dirsSeen += next.size();
        std::lock_guard lock(mutex);
        reparse.insert(reparse.end(), links.begin(), links.end());
        pending += next.size();
        stack.insert(stack.end(), std::make_move_iterator(next.begin()), std::make_move_iterator(next.end()));
    }

    // A worker thread: takes tasks until none are pending or one has failed.
    void run(Worker& worker)
    {
        std::unique_lock lock(mutex);
        while (true) {
            wake.wait(lock, [&] { return !stack.empty() || pending == 0 || !failure.empty(); });
            if (!failure.empty() || (stack.empty() && pending == 0))
                break;
            Task task = std::move(stack.back());
            stack.pop_back();
            lock.unlock();
            try {
                process(worker, task);
            } catch (const std::exception& error) {
                lock.lock();
                failure = error.what();
                wake.notify_all();
                break;
            }
            lock.lock();
            --pending;
            wake.notify_all();
        }
    }
};

// The aggregated result of scanning every root, ready to trim and render.
struct Scanned {
    std::vector<DirNode*> roots;
    std::vector<DirNode*> order;
    std::uint64_t duplicateLinks = 0;
    std::uint64_t duplicateBytes = 0;
    std::uint64_t filesCounted = 0;
    std::vector<std::string> denied;
    std::vector<Scan::Issue> errors;
    std::vector<Scan::Reparse> reparse;
};

// Marks every hardlink but one of each file as a duplicate. The one kept is the first by directory
// rank (name order) then listing order, so the choice does not depend on thread scheduling.
void markDuplicates(Scanned& scanned)
{
    struct Claim {
        std::uint64_t volume, lo, hi;
        std::uint32_t rank;
        std::uint32_t index;
        DirNode* node;
    };
    std::vector<Claim> claims;
    for (DirNode* node : scanned.order)
        for (std::uint32_t i = 0; i < node->files.size(); ++i) {
            const FileRec& rec = node->files[i];
            if (rec.idLo != 0 || rec.idHi != 0)
                claims.push_back({ node->volume, rec.idLo, rec.idHi, node->rank, i, node });
        }
    std::ranges::sort(claims, [](const Claim& a, const Claim& b) {
        return std::tie(a.volume, a.lo, a.hi, a.rank, a.index) < std::tie(b.volume, b.lo, b.hi, b.rank, b.index);
    });
    for (std::size_t i = 1; i < claims.size(); ++i) {
        const Claim& a = claims[i - 1];
        const Claim& b = claims[i];
        if (a.volume != b.volume || a.lo != b.lo || a.hi != b.hi)
            continue;
        FileRec& rec = b.node->files[b.index];
        rec.duplicate = true;
        ++scanned.duplicateLinks;
        scanned.duplicateBytes += rec.logical;
    }
}

// Sums every directory's files and children into its totals. order is pre-order, so walking it
// backwards finishes each directory's children before the directory itself.
void aggregate(Scanned& scanned)
{
    for (DirNode* node : scanned.order)
        for (const FileRec& rec : node->files)
            if (!rec.duplicate) {
                ++node->ownFiles;
                node->ownLogical += rec.logical;
                node->ownAllocated += rec.allocated;
            }
    for (DirNode* node : scanned.order) {
        node->logical += node->ownLogical;
        node->allocated += node->ownAllocated;
        node->fileCount += node->ownFiles;
    }
    for (std::size_t i = scanned.order.size(); i-- > 0;) {
        DirNode* node = scanned.order[i];
        if (DirNode* parent = node->parent) {
            parent->logical += node->logical;
            parent->allocated += node->allocated;
            parent->fileCount += node->fileCount;
            if (node->newest)
                parent->newest = std::max(parent->newest.value_or(*node->newest), *node->newest);
            parent->dirCount += node->dirCount + 1;
        }
    }
    for (DirNode* root : scanned.roots)
        scanned.filesCounted += root->fileCount;
}

// Sorts each directory's children by name and numbers all directories in pre-order, root by root.
void rankDirectories(Scanned& scanned)
{
    std::vector<DirNode*> stack;
    for (DirNode* root : scanned.roots) {
        stack.push_back(root);
        while (!stack.empty()) {
            DirNode* node = stack.back();
            stack.pop_back();
            node->rank = static_cast<std::uint32_t>(scanned.order.size());
            scanned.order.push_back(node);
            std::ranges::sort(node->children, [](const DirNode* a, const DirNode* b) { return a->name < b->name; });
            for (std::size_t i = node->children.size(); i-- > 0;)
                stack.push_back(node->children[i]);
        }
    }
}

// What a trimmed report holds for one directory.
struct OutNode {
    std::string path;
    std::uint64_t logical = 0, allocated = 0, files = 0, dirs = 0;
    std::uint64_t ownLogical = 0, ownAllocated = 0, ownFiles = 0;
    std::optional<std::int64_t> newest;
    bool collapsed = false;
    std::vector<OutNode> children;
    std::uint64_t omitted = 0, omittedLogical = 0, omittedAllocated = 0;
};

struct OutFile {
    std::string path;
    std::uint64_t logical = 0, allocated = 0;
};

struct OutExt {
    std::string ext;
    std::uint64_t files = 0, logical = 0, allocated = 0;
};

struct Report {
    std::vector<OutNode> roots;
    std::uint64_t files = 0, dirs = 0, logical = 0, allocated = 0;
    std::uint64_t duplicateLinks = 0, duplicateBytes = 0;
    std::uint64_t reparseCount = 0;
    std::vector<Scan::Reparse> reparseSample;
    std::uint64_t deniedCount = 0;
    std::vector<std::string> deniedSample;
    std::uint64_t errorCount = 0;
    std::vector<Scan::Issue> errorSample;
    std::vector<OutFile> largest;
    std::uint64_t largestMatched = 0;
    bool wantLargest = false;
    std::vector<OutExt> byExt;
    std::uint64_t byExtOmitted = 0;
    bool wantByExt = false;
    bool complete = true;
    bool truncated = false;
    bool listTruncated = false;
    bool sampleTruncated = false;
};

std::uint64_t sizeOf(const DirNode* node, SortKey key)
{
    return key == SortKey::Allocated ? node->allocated : node->logical;
}

// Builds the trimmed tree for node: children down to options.depth, the largest options.top of
// each, with what the cut hid counted in the omitted fields. path: node's reported path.
OutNode buildNode(const DirNode* node, const std::string& path, std::uint64_t level, const Options& options, bool& cut)
{
    OutNode out;
    out.path = path;
    out.logical = node->logical;
    out.allocated = node->allocated;
    out.files = node->fileCount;
    out.dirs = node->dirCount;
    out.ownLogical = node->ownLogical;
    out.ownAllocated = node->ownAllocated;
    out.ownFiles = node->ownFiles;
    out.newest = node->newest;
    if (node->children.empty())
        return out;
    if (level >= options.depth) {
        out.collapsed = true;
        return out;
    }
    std::vector<const DirNode*> kids(node->children.begin(), node->children.end());
    auto larger = [&](const DirNode* a, const DirNode* b) {
        std::uint64_t x = sizeOf(a, options.sort), y = sizeOf(b, options.sort);
        return x != y ? x > y : a->name < b->name;
    };
    std::size_t keep = static_cast<std::size_t>(std::min<std::uint64_t>(options.top, kids.size()));
    std::ranges::partial_sort(kids, kids.begin() + static_cast<std::ptrdiff_t>(keep), larger);
    for (std::size_t i = 0; i < kids.size(); ++i) {
        if (i < keep) {
            out.children.push_back(buildNode(kids[i], joinPath(path, kids[i]->name), level + 1, options, cut));
        } else {
            ++out.omitted;
            out.omittedLogical += kids[i]->logical;
            out.omittedAllocated += kids[i]->allocated;
        }
    }
    cut = cut || out.omitted > 0;
    return out;
}

// Fills the by-extension rows and largest-file list from the kept (non-duplicate) files.
void summarizeFiles(const Scanned& scanned, const Options& options, Report& report)
{
    struct Candidate {
        std::uint64_t primary;
        std::uint64_t secondary;
        std::uint32_t rank;
        std::uint32_t index;
        const DirNode* node;
    };
    // The heap's top is the worst candidate: smallest by options.sort (then the other size), then
    // latest in directory and listing order.
    auto better = [](const Candidate& a, const Candidate& b) {
        if (a.primary != b.primary)
            return a.primary > b.primary;
        if (a.secondary != b.secondary)
            return a.secondary > b.secondary;
        return std::tie(a.rank, a.index) < std::tie(b.rank, b.index);
    };
    std::priority_queue<Candidate, std::vector<Candidate>, decltype(better)> heap(better);
    std::map<std::string, OutExt> exts;
    for (const DirNode* node : scanned.order)
        for (std::uint32_t i = 0; i < node->files.size(); ++i) {
            const FileRec& rec = node->files[i];
            if (rec.duplicate)
                continue;
            if (options.largestFiles > 0) {
                std::uint64_t primary = options.sort == SortKey::Allocated ? rec.allocated : rec.logical;
                std::uint64_t secondary = options.sort == SortKey::Allocated ? rec.logical : rec.allocated;
                heap.push({ primary, secondary, node->rank, i, node });
                if (heap.size() > options.largestFiles)
                    heap.pop();
            }
            if (options.byExt) {
                std::string ext = lowerAscii(extensionOf(std::string_view(node->names).substr(rec.nameOffset, rec.nameLength)));
                OutExt& row = exts[ext];
                row.ext = ext.empty() ? "(none)" : ext;
                ++row.files;
                row.logical += rec.logical;
                row.allocated += rec.allocated;
            }
        }
    report.largestMatched = scanned.filesCounted;
    std::vector<Candidate> winners;
    for (; !heap.empty(); heap.pop())
        winners.push_back(heap.top());
    std::ranges::sort(winners, better);
    for (const Candidate& c : winners) {
        const FileRec& rec = c.node->files[c.index];
        std::string name = c.node->names.substr(rec.nameOffset, rec.nameLength);
        report.largest.push_back({ joinPath(Scan::displayPath(c.node), name), rec.logical, rec.allocated });
    }
    for (auto& [key, row] : exts)
        report.byExt.push_back(row);
    std::ranges::sort(report.byExt, [&](const OutExt& a, const OutExt& b) {
        std::uint64_t x = options.sort == SortKey::Allocated ? a.allocated : a.logical;
        std::uint64_t y = options.sort == SortKey::Allocated ? b.allocated : b.logical;
        return x != y ? x > y : a.ext < b.ext;
    });
    if (report.byExt.size() > options.top) {
        report.byExtOmitted = report.byExt.size() - options.top;
        report.byExt.resize(options.top);
    }
}

Report buildReport(Scanned& scanned, const std::vector<std::string>& displays, const Options& options)
{
    Report report;
    report.wantLargest = options.largestFiles > 0;
    report.wantByExt = options.byExt;
    for (std::size_t i = 0; i < scanned.roots.size(); ++i) {
        const DirNode* root = scanned.roots[i];
        report.roots.push_back(buildNode(root, displays[i], 0, options, report.truncated));
        report.files += root->fileCount;
        report.dirs += root->dirCount;
        report.logical += root->logical;
        report.allocated += root->allocated;
    }
    report.duplicateLinks = scanned.duplicateLinks;
    report.duplicateBytes = scanned.duplicateBytes;
    std::ranges::sort(scanned.denied);
    std::ranges::sort(scanned.errors, [](const Scan::Issue& a, const Scan::Issue& b) { return a.path < b.path; });
    std::ranges::sort(scanned.reparse, [](const Scan::Reparse& a, const Scan::Reparse& b) { return a.path < b.path; });
    report.deniedCount = scanned.denied.size();
    report.errorCount = scanned.errors.size();
    report.reparseCount = scanned.reparse.size();
    auto sample = [](auto& from, auto& to) {
        to.assign(from.begin(), from.begin() + static_cast<std::ptrdiff_t>(std::min(from.size(), sampleLimit)));
        return from.size() > sampleLimit;
    };
    bool sampleCut = sample(scanned.denied, report.deniedSample);
    sampleCut = sample(scanned.errors, report.errorSample) || sampleCut;
    sampleCut = sample(scanned.reparse, report.reparseSample) || sampleCut;
    report.complete = report.deniedCount == 0 && report.errorCount == 0;
    if (report.wantLargest || report.wantByExt)
        summarizeFiles(scanned, options, report);
    report.listTruncated = report.truncated || report.byExtOmitted > 0 ||
                           (report.wantLargest && report.largestMatched > report.largest.size());
    report.sampleTruncated = sampleCut;
    report.truncated = report.listTruncated || report.sampleTruncated;
    return report;
}

void writeNode(JsonWriter& w, const OutNode& node)
{
    w.beginObject();
    w.key("path").string(node.path);
    w.key("logicalBytes").integer(node.logical);
    w.key("allocatedBytes").integer(node.allocated);
    w.key("files").integer(node.files);
    w.key("dirs").integer(node.dirs);
    w.key("ownFiles").integer(node.ownFiles);
    w.key("ownLogicalBytes").integer(node.ownLogical);
    w.key("ownAllocatedBytes").integer(node.ownAllocated);
    w.key("newestModified");
    if (node.newest)
        w.string(formatDuTime(*node.newest));
    else
        w.null();
    if (node.collapsed)
        w.key("collapsed").boolean(true);
    if (!node.children.empty()) {
        w.key("children").beginArray();
        for (const OutNode& child : node.children)
            writeNode(w, child);
        w.endArray();
    }
    if (node.omitted > 0) {
        w.key("omittedChildren").beginObject();
        w.key("count").integer(node.omitted);
        w.key("logicalBytes").integer(node.omittedLogical);
        w.key("allocatedBytes").integer(node.omittedAllocated);
        w.endObject();
    }
    w.endObject();
}

std::string renderJson(const Report& report)
{
    JsonWriter w;
    w.beginObject();
    w.key("roots").beginArray();
    for (const OutNode& root : report.roots)
        writeNode(w, root);
    w.endArray();
    w.key("totals").beginObject();
    w.key("files").integer(report.files);
    w.key("dirs").integer(report.dirs);
    w.key("logicalBytes").integer(report.logical);
    w.key("allocatedBytes").integer(report.allocated);
    w.endObject();
    w.key("hardlinks").beginObject();
    w.key("duplicateLinks").integer(report.duplicateLinks);
    w.key("logicalBytesNotCounted").integer(report.duplicateBytes);
    w.endObject();
    w.key("reparsePoints").beginObject();
    w.key("count").integer(report.reparseCount);
    w.key("sample").beginArray();
    for (const Scan::Reparse& r : report.reparseSample) {
        char tag[16];
        std::snprintf(tag, sizeof(tag), "0x%08X", static_cast<unsigned>(r.tag));
        w.beginObject().key("path").string(r.path).key("tag").string(tag).endObject();
    }
    w.endArray().endObject();
    w.key("accessDeniedCount").integer(report.deniedCount);
    w.key("accessDenied").beginArray();
    for (const std::string& path : report.deniedSample)
        w.string(path);
    w.endArray();
    w.key("errorCount").integer(report.errorCount);
    w.key("errors").beginArray();
    for (const Scan::Issue& e : report.errorSample)
        w.beginObject().key("path").string(e.path).key("message").string(e.message).endObject();
    w.endArray();
    if (report.wantLargest) {
        w.key("largestFiles").beginArray();
        for (const OutFile& f : report.largest)
            w.beginObject().key("path").string(f.path).key("logicalBytes").integer(f.logical).key("allocatedBytes").integer(f.allocated).endObject();
        w.endArray();
        w.key("filesCounted").integer(report.largestMatched);
    }
    if (report.wantByExt) {
        w.key("byExt").beginArray();
        for (const OutExt& row : report.byExt)
            w.beginObject().key("ext").string(row.ext).key("files").integer(row.files).key("logicalBytes").integer(row.logical).key("allocatedBytes").integer(row.allocated).endObject();
        w.endArray();
        w.key("byExtOmitted").integer(report.byExtOmitted);
    }
    w.key("complete").boolean(report.complete);
    w.key("truncated").boolean(report.truncated);
    w.endObject();
    return w.text();
}

void writeTextNode(std::string& out, const OutNode& node, std::size_t level)
{
    char line[112];
    std::snprintf(line, sizeof(line), "%11s %11s %9llu  %-10s  ", formatDuSize(node.allocated).c_str(), formatDuSize(node.logical).c_str(),
                  static_cast<unsigned long long>(node.files), node.newest ? formatDuTime(*node.newest).substr(0, 10).c_str() : "-");
    out += line;
    out.append(level * 2, ' ');
    out += node.path;
    out += '\n';
    for (const OutNode& child : node.children)
        writeTextNode(out, child, level + 1);
    if (node.omitted > 0) {
        std::snprintf(line, sizeof(line), "%11s %11s %9s  %10s  ", formatDuSize(node.omittedAllocated).c_str(),
                      formatDuSize(node.omittedLogical).c_str(), "", "");
        out += line;
        out.append((level + 1) * 2, ' ');
        out += "... " + std::to_string(node.omitted) + " more directories\n";
    }
}

std::string renderText(const Report& report)
{
    std::string out = "  ALLOCATED     LOGICAL     FILES  NEWEST      PATH\n";
    for (const OutNode& root : report.roots)
        writeTextNode(out, root, 0);
    if (report.wantLargest) {
        out += "\nlargest files (allocated, logical):\n";
        for (const OutFile& f : report.largest)
            out += "  " + formatDuSize(f.allocated) + "  " + formatDuSize(f.logical) + "  " + f.path + "\n";
        out += "  " + std::to_string(report.largestMatched) + " files counted\n";
    }
    if (report.wantByExt) {
        out += "\nby extension (files, allocated, logical):\n";
        for (const OutExt& row : report.byExt)
            out += "  " + row.ext + "  " + std::to_string(row.files) + "  " + formatDuSize(row.allocated) + "  " + formatDuSize(row.logical) + "\n";
        if (report.byExtOmitted > 0)
            out += "  ... " + std::to_string(report.byExtOmitted) + " more extensions\n";
    }
    out += "\n" + std::to_string(report.files) + " files, " + std::to_string(report.dirs) + " directories, " +
           formatDuSize(report.allocated) + " allocated, " + formatDuSize(report.logical) + " logical\n";
    if (report.duplicateLinks > 0)
        out += std::to_string(report.duplicateLinks) + " hardlinks counted once (" + formatDuSize(report.duplicateBytes) + " not counted)\n";
    if (report.reparseCount > 0) {
        out += std::to_string(report.reparseCount) + " links not followed:\n";
        for (const Scan::Reparse& r : report.reparseSample)
            out += "  " + r.path + "\n";
    }
    if (report.deniedCount > 0) {
        out += "PARTIAL: " + std::to_string(report.deniedCount) + " directories denied access:\n";
        for (const std::string& path : report.deniedSample)
            out += "  " + path + "\n";
    }
    if (report.errorCount > 0) {
        out += "PARTIAL: " + std::to_string(report.errorCount) + " directories failed:\n";
        for (const Scan::Issue& e : report.errorSample)
            out += "  " + e.path + ": " + e.message + "\n";
    }
    if (report.truncated) {
        if (report.listTruncated && report.sampleTruncated)
            out += "truncated: output lists and issue samples were capped\n";
        else if (report.listTruncated)
            out += "truncated: --top or --largest-files cut a list\n";
        else
            out += "truncated: issue samples were capped at " + std::to_string(sampleLimit) + "\n";
    }
    return out;
}

} // namespace

std::string formatDuSize(std::uint64_t bytes)
{
    static constexpr const char* units[] = { "B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB" };
    std::size_t unit = 0;
    while (unit + 1 < std::size(units) && (bytes >> (10 * (unit + 1))) != 0)
        ++unit;
    if (unit == 0)
        return std::to_string(bytes) + " B";
    std::uint64_t scale = std::uint64_t{ 1 } << (10 * unit);
    // Tenths by integer division (truncated, not rounded), so a value is never shown larger than it is.
    std::uint64_t tenths = (bytes % scale) * 10 / scale;
    return std::to_string(bytes / scale) + "." + std::to_string(tenths) + " " + units[unit];
}

std::expected<std::int64_t, std::string> parseDuCutoff(std::string_view text, std::int64_t nowUnixSeconds)
{
    auto invalid = [&] {
        return std::unexpected("forge du: invalid --older-than value '" + std::string(text) +
                               "' (expected N followed by s, m, h, d or w, or a YYYY-MM-DD date)");
    };
    if (text.size() == 10 && text[4] == '-' && text[7] == '-') {
        std::optional<std::uint64_t> year = parseUnsignedInt64(text.substr(0, 4));
        std::optional<std::uint64_t> month = parseUnsignedInt64(text.substr(5, 2));
        std::optional<std::uint64_t> day = parseUnsignedInt64(text.substr(8, 2));
        if (!year || !month || !day || *year == 0 || *month < 1 || *month > 12 || *day < 1)
            return invalid();
        bool leap = (*year % 4 == 0 && *year % 100 != 0) || *year % 400 == 0;
        static constexpr unsigned monthDays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
        unsigned limit = monthDays[*month - 1] + (*month == 2 && leap ? 1 : 0);
        if (*day > limit)
            return invalid();
        return daysFromCivil(static_cast<std::int64_t>(*year), static_cast<unsigned>(*month), static_cast<unsigned>(*day)) * 86400;
    }
    if (text.size() < 2)
        return invalid();
    std::int64_t unit = 0;
    switch (text.back()) {
    case 's': unit = 1; break;
    case 'm': unit = 60; break;
    case 'h': unit = 3600; break;
    case 'd': unit = 86400; break;
    case 'w': unit = 7 * 86400; break;
    default: return invalid();
    }
    std::optional<std::uint64_t> count = parseUnsignedInt64(text.substr(0, text.size() - 1));
    std::int64_t seconds = 0;
    if (!count || *count > static_cast<std::uint64_t>(INT64_MAX) || __builtin_mul_overflow(static_cast<std::int64_t>(*count), unit, &seconds))
        return invalid();
    std::int64_t cutoff = 0;
    if (__builtin_sub_overflow(nowUnixSeconds, seconds, &cutoff))
        return invalid();
    return cutoff;
}

int runDuWithSource(std::span<const std::string_view> args, Sink out, Sink err, const DuSource& source, std::int64_t nowUnixSeconds)
{
    std::expected<Options, std::string> parsed = parseOptions(args);
    if (!parsed) {
        say(err, parsed.error() + "\n");
        return 2;
    }
    Options& options = *parsed;
    if (options.help) {
        sayHelp(out, duUsage());
        return 0;
    }
    std::optional<std::int64_t> cutoff;
    if (options.olderThan) {
        std::expected<std::int64_t, std::string> value = parseDuCutoff(*options.olderThan, nowUnixSeconds);
        if (!value) {
            say(err, value.error() + "\n");
            return 2;
        }
        cutoff = *value;
    }
    std::vector<std::string> displays;
    for (const std::string& root : options.roots) {
        displays.push_back(displayRoot(root));
        for (std::size_t i = 0; i + 1 < displays.size(); ++i)
            if (rootsOverlap(displays[i], displays.back())) {
                say(err, "forge du: paths overlap: '" + displays[i] + "' and '" + displays.back() + "'\n");
                return 2;
            }
    }
    if (!source.list || !source.openRoot) {
        say(err, "forge du: Windows only\n");
        return 1;
    }

    Scan scan{ source, options, cutoff, options.largestFiles > 0 || options.byExt };
    Scanned scanned;
    std::deque<DirNode> rootArena;
    std::vector<std::string> resolved;
    for (const std::string& display : displays) {
        std::expected<DuRoot, std::string> root = source.openRoot(display);
        if (!root) {
            say(err, "forge du: " + display + ": " + root.error() + "\n");
            return 1;
        }
        std::string canonical = displayRoot(root->path);
        if (canonical.starts_with("//?/"))
            canonical.erase(0, 4);
        for (std::size_t i = 0; i < resolved.size(); ++i)
            if (rootsOverlap(resolved[i], canonical)) {
                say(err, "forge du: paths overlap: '" + displays[i] + "' and '" + display + "'\n");
                return 2;
            }
        resolved.push_back(std::move(canonical));
        DirNode& node = rootArena.emplace_back();
        node.name = display;
        node.volume = root->volume;
        scanned.roots.push_back(&node);
        scan.stack.push_back({ &node, root->path });
    }
    scan.pending = scan.stack.size();

    unsigned threads = options.threads != 0 ? options.threads : std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
    std::vector<Scan::Worker> workers(threads);
    std::vector<std::thread> pool;
    for (Scan::Worker& worker : workers)
        pool.emplace_back([&] { scan.run(worker); });
    {
        std::unique_lock lock(scan.mutex);
        while (!scan.wake.wait_for(lock, progressInterval, [&] { return scan.pending == 0 || !scan.failure.empty(); })) {
            say(err, "forge du: scanned " + std::to_string(scan.filesSeen.load()) + " files in " +
                         std::to_string(scan.dirsSeen.load()) + " directories...\n");
        }
    }
    for (std::thread& thread : pool)
        thread.join();
    if (!scan.failure.empty()) {
        say(err, "forge du: scan failed: " + scan.failure + "\n");
        return 1;
    }

    scanned.denied = std::move(scan.denied);
    scanned.errors = std::move(scan.errors);
    scanned.reparse = std::move(scan.reparse);
    rankDirectories(scanned);
    markDuplicates(scanned);
    aggregate(scanned);
    Report report = buildReport(scanned, displays, options);

    if (options.text) {
        say(out, renderText(report));
    } else {
        std::string json = renderJson(report);
        if (options.pretty) {
            std::optional<JsonValue> value = parseJson(json);
            if (!value) {
                say(err, "forge du: internal error: failed to format JSON output\n");
                return 1;
            }
            json = formatJsonValue(*value, 2);
        }
        say(out, json + "\n");
    }
    if (!report.complete)
        say(err, "forge du: partial result: " + std::to_string(report.deniedCount) + " directories denied access, " +
                     std::to_string(report.errorCount) + " failed\n");
    return 0;
}

#ifdef _WIN32
namespace {

std::string windowsMessage(DWORD code)
{
    wchar_t* buffer = nullptr;
    DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                  code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text = length != 0 ? utf16ToUtf8(std::wstring_view(buffer, length)) : "error " + std::to_string(code);
    LocalFree(buffer);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '.'))
        text.pop_back();
    return text;
}

// The wide, \\?\-prefixed form of an absolute forward-slash path, so paths past MAX_PATH open.
std::wstring widenPath(const std::string& path)
{
    std::wstring wide = utf8ToUtf16(path);
    std::ranges::replace(wide, L'/', L'\\');
    if (wide.starts_with(L"\\\\?\\"))
        return wide;
    if (wide.starts_with(L"\\\\"))
        return L"\\\\?\\UNC\\" + wide.substr(2);
    return L"\\\\?\\" + wide;
}

DuListing listWindows(const std::string& path)
{
    DuListing listing;
    HANDLE handle = CreateFileW(widenPath(path).c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD code = GetLastError();
        listing.status = code == ERROR_ACCESS_DENIED ? DuListing::Status::Denied : DuListing::Status::Failed;
        listing.message = windowsMessage(code);
        return listing;
    }
    // 16 KiB measured fastest of 16, 64 and 256 KiB on one tree (spec section 2); thread_local so the
    // buffer is reused across directories without being zeroed.
    alignas(8) static thread_local char buffer[16384];
    bool first = true;
    while (true) {
        if (!GetFileInformationByHandleEx(handle, first ? FileIdExtdDirectoryRestartInfo : FileIdExtdDirectoryInfo, buffer, sizeof(buffer))) {
            DWORD code = GetLastError();
            if (code != ERROR_NO_MORE_FILES) {
                listing.status = code == ERROR_ACCESS_DENIED ? DuListing::Status::Denied : DuListing::Status::Failed;
                listing.message = windowsMessage(code);
            }
            break;
        }
        first = false;
        const char* cursor = buffer;
        while (true) {
            auto* info = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(cursor);
            std::wstring_view name(info->FileName, info->FileNameLength / sizeof(wchar_t));
            if (name != L"." && name != L"..") {
                DuEntry entry;
                entry.name = utf16ToUtf8(name);
                entry.isDir = (info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                bool reparse = (info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                if (reparse) {
                    entry.reparseTag = info->ReparsePointTag;
                    // A file reparse point that is not a link (a OneDrive placeholder, a deduplicated or
                    // WOF-compressed file) holds real data and is counted like any file.
                    entry.isLink = entry.isDir || entry.reparseTag == IO_REPARSE_TAG_SYMLINK || entry.reparseTag == IO_REPARSE_TAG_MOUNT_POINT;
                }
                if (!entry.isDir && !entry.isLink) {
                    entry.logicalBytes = static_cast<std::uint64_t>(info->EndOfFile.QuadPart);
                    entry.allocatedBytes = static_cast<std::uint64_t>(info->AllocationSize.QuadPart);
                    entry.mtime = info->LastWriteTime.QuadPart / 10000000 - 11644473600LL;
                    std::memcpy(&entry.id.lo, info->FileId.Identifier, 8);
                    std::memcpy(&entry.id.hi, info->FileId.Identifier + 8, 8);
                }
                listing.entries.push_back(std::move(entry));
            }
            if (info->NextEntryOffset == 0)
                break;
            cursor += info->NextEntryOffset;
        }
    }
    CloseHandle(handle);
    return listing;
}

// Resolves a user-typed root to an absolute path and its volume serial; errors if it is not a
// directory. A root that is itself a link is followed: the user named it.
std::expected<DuRoot, std::string> openRootWindows(const std::string& typed)
{
    std::wstring wide = utf8ToUtf16(typed);
    std::ranges::replace(wide, L'/', L'\\');
    std::wstring full(32768, L'\0');
    DWORD length = GetFullPathNameW(wide.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (length == 0 || length >= full.size())
        return std::unexpected(windowsMessage(GetLastError()));
    full.resize(length);
    std::string path = slashes(utf16ToUtf8(full));
    Handle handle(CreateFileW(widenPath(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!handle)
        return std::unexpected(windowsMessage(GetLastError()));
    FILE_BASIC_INFO basic{};
    FILE_ID_INFO id{};
    if (!GetFileInformationByHandleEx(handle.value, FileBasicInfo, &basic, sizeof(basic)) ||
        !GetFileInformationByHandleEx(handle.value, FileIdInfo, &id, sizeof(id)))
        return std::unexpected(windowsMessage(GetLastError()));
    if (!(basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return std::unexpected("not a directory");
    return DuRoot{ path, id.VolumeSerialNumber };
}

} // namespace
#endif

int duCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
#ifdef _WIN32
    DuSource source{ listWindows, openRootWindows };
#else
    DuSource source;
#endif
    return runDuWithSource(args, out, err, source, now);
}
