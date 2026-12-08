#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <limits>
#include <queue>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace {
// Format 2. Header: magic, timestamp, entry count, payload length, volume count (8 bytes each).
// Then one volume record per volume: drive letter, journal ID, checkpoint USN (8 bytes each).
// Then one entry per name: path offset (8), length (4), basename offset (4); the same three for
// the lowercase copy; the file ID (8). Then the payload the offsets point into. Format 1 had no
// volume records and no IDs, so a change reported by ID could not be applied to it.
constexpr std::size_t headerSize = 40;
constexpr std::size_t volumeSize = 24;
constexpr std::size_t entrySize = 40;
constexpr unsigned maxWorkers = 64;
constexpr std::string_view magic = "FGSEEK02";

std::uint64_t number(std::string_view bytes, std::size_t at, unsigned width = 8)
{
    std::uint64_t result = 0;
    for (unsigned i = 0; i < width; ++i)
        result |= std::uint64_t(static_cast<unsigned char>(bytes[at + i])) << (8 * i);
    return result;
}

void putNumber(std::string& bytes, std::size_t at, std::uint64_t value, unsigned width = 8)
{
    for (unsigned i = 0; i < width; ++i)
        bytes[at + i] = static_cast<char>((value >> (8 * i)) & 255);
}

// Moves every element of from onto the end of to; from is left with moved-from elements.
template <class T> void append(std::vector<T>& to, std::vector<T>&& from)
{
    to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
}

bool printable(std::string_view text)
{
    return std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

bool absolutePath(std::string_view text)
{
    return text.size() >= 3 && ((text[0] >= 'A' && text[0] <= 'Z') || (text[0] >= 'a' && text[0] <= 'z')) &&
           text[1] == ':' && text[2] == '\\';
}

std::expected<std::string, std::string> folded(std::string_view text)
{
    if (auto valid = validateUtf8(text); !valid)
        return std::unexpected("invalid UTF-8: " + valid.error());
    if (!printable(text))
        return std::unexpected("control characters are not supported");
    if (std::all_of(text.begin(), text.end(), [](unsigned char c) { return c < 128; })) {
        std::string result(text);
        for (char& c : result) {
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (c == '/') c = '\\';
        }
        return result;
    }
#ifdef _WIN32
    auto wide = utf8ToUtf16(text);
    if (wide.empty()) return std::string();
    if (wide.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return std::unexpected("text exceeds Windows string limits");
    int length = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide.data(), static_cast<int>(wide.size()),
                               nullptr, 0, nullptr, nullptr, 0);
    if (!length)
        return std::unexpected("cannot fold text: Windows error " + std::to_string(GetLastError()));
    std::wstring lower(static_cast<std::size_t>(length), L'\0');
    if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide.data(), static_cast<int>(wide.size()),
                       lower.data(), length, nullptr, nullptr, 0))
        return std::unexpected("cannot fold text: Windows error " + std::to_string(GetLastError()));
    std::string result = utf16ToUtf8(lower);
#else
    std::string result(text);
    for (char& c : result)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
#endif
    std::replace(result.begin(), result.end(), '/', '\\');
    return result;
}

struct Entry {
    std::string_view path;
    std::string_view lower;
    std::size_t name;
    std::uint64_t id;
};

// Where a validated snapshot keeps its parts. drives has bit n set when drive 'A' + n has a volume record.
struct Layout {
    std::size_t count;
    std::size_t volumes;
    std::size_t entries;
    std::uint32_t drives;
};

std::optional<unsigned> driveBit(char drive)
{
    if (drive >= 'a' && drive <= 'z') drive = static_cast<char>(drive - 'a' + 'A');
    if (drive < 'A' || drive > 'Z') return std::nullopt;
    return static_cast<unsigned>(drive - 'A');
}

std::expected<Layout, std::string> validateIndex(std::string_view bytes)
{
    auto bad = [](std::string_view why) -> std::expected<Layout, std::string> { return std::unexpected("invalid seek snapshot: " + std::string(why)); };
    if (bytes.size() < headerSize || bytes.substr(0, 8) != magic)
        return bad("header or version; rebuild with --index");
    std::uint64_t volumes = number(bytes, 32);
    // Divided, not multiplied: a count near 2^64 times volumeSize would wrap to something small.
    // More than 26 that fit are refused below, since drive letters cannot all be distinct.
    if (volumes > (bytes.size() - headerSize) / volumeSize) return bad("volume count");
    Layout layout{ 0, static_cast<std::size_t>(volumes), headerSize + static_cast<std::size_t>(volumes) * volumeSize, 0 };
    for (std::size_t i = 0; i < layout.volumes; ++i) {
        std::size_t at = headerSize + i * volumeSize;
        std::uint64_t drive = number(bytes, at);
        if (drive < 'A' || drive > 'Z' || (layout.drives & (1u << (drive - 'A')))) return bad("volume drive");
        layout.drives |= 1u << (drive - 'A');
        if (static_cast<std::int64_t>(number(bytes, at + 16)) < 0) return bad("volume checkpoint");
    }
    std::uint64_t count = number(bytes, 16);
    if (count > (bytes.size() - layout.entries) / entrySize)
        return bad("entry count");
    layout.count = static_cast<std::size_t>(count);
    std::size_t offset = layout.entries + layout.count * entrySize;
    if (number(bytes, 24) != bytes.size() - offset || (count == 0 && bytes.size() != layout.entries))
        return bad("payload length");
    return layout;
}

std::expected<Entry, std::string> validatedEntry(std::string_view bytes, std::size_t i, const Layout& layout)
{
    auto bad = [](std::string_view why) -> std::expected<Entry, std::string> { return std::unexpected("invalid seek snapshot: " + std::string(why)); };
    std::size_t count = layout.count;
    std::size_t at = layout.entries + i * entrySize;
    std::size_t offset = layout.entries + count * entrySize;
    if (i != 0) {
        auto previous = number(bytes, at - entrySize + 16);
        auto length = number(bytes, at - entrySize + 24, 4);
        if (previous > bytes.size() || length > bytes.size() - previous) return bad("previous entry bounds");
        offset = static_cast<std::size_t>(previous + length);
    }
    Entry entry{};
    for (unsigned part : { 0u, 16u }) {
        auto start = number(bytes, at + part);
        auto length = number(bytes, at + part + 8, 4);
        auto name = number(bytes, at + part + 12, 4);
        if (start != offset || offset > bytes.size() || length > bytes.size() - offset || name > length)
            return bad("entry bounds");
        auto path = bytes.substr(offset, static_cast<std::size_t>(length));
        if (!absolutePath(path) || path.find('/') != path.npos || name != path.find_last_of('\\') + 1)
            return bad("entry path");
        if (!printable(path) || !validateUtf8(path)) return bad("entry text");
        // A change to this name arrives through its volume's journal; without that volume's record
        // the name could never be brought up to date.
        if (!(layout.drives & (1u << *driveBit(path[0])))) return bad("entry volume");
        if (part == 0) entry.path = path;
        else {
            entry.lower = path;
            entry.name = static_cast<std::size_t>(name);
        }
        offset += static_cast<std::size_t>(length);
    }
    if (i + 1 == count && offset != bytes.size()) return bad("trailing data");
    // Strictly after the entry before it: catching up finds everything below a directory by
    // bisection, which an entry out of place would hide from it.
    if (i != 0) {
        auto previous = number(bytes, at - entrySize);
        auto length = number(bytes, at - entrySize + 8, 4);
        if (previous > bytes.size() || length > bytes.size() - previous) return bad("previous entry bounds");
        if (!(bytes.substr(static_cast<std::size_t>(previous), static_cast<std::size_t>(length)) < entry.path)) return bad("entry order");
    }
    entry.id = number(bytes, at + 32);
    return entry;
}

// Called only on validated UTF-8, and advances over a whole code point, not individual bytes.
char32_t nextCodePoint(std::string_view text, std::size_t& at)
{
    auto first = static_cast<unsigned char>(text[at++]);
    if (first < 128) return first;
    unsigned tail = first < 224 ? 1 : first < 240 ? 2
                                                  : 3;
    char32_t result = first & ((1u << (6 - tail)) - 1);
    for (unsigned i = 0; i < tail; ++i)
        result = (result << 6) | (static_cast<unsigned char>(text[at++]) & 63);
    return result;
}

} // namespace

std::optional<TextScore> scoreText(std::string_view text, std::string_view query, std::u32string_view points)
{
    if (text == query) return TextScore{ 0, 0, 0, text.size() };
    if (text.starts_with(query)) return TextScore{ 1, 0, 0, text.size() };
    auto found = text.find(query);
    if (found != text.npos) return TextScore{ 2, 0, found, text.size() };
    std::size_t matched = 0, first = 0, last = 0, position = 0;
    for (std::size_t at = 0; at < text.size(); ++position) {
        char32_t point = nextCodePoint(text, at);
        if (point != points[matched]) continue;
        if (matched == 0) first = position;
        last = position;
        if (++matched == points.size())
            return TextScore{ 3, last - first + 1 - points.size(), first, text.size() };
    }
    return std::nullopt;
}

namespace {

struct Hit {
    TextScore score;
    std::string_view path;
};

struct Better {
    bool operator()(const Hit& a, const Hit& b) const
    {
        return std::tie(a.score.tier, a.score.gaps, a.score.start, a.score.length, a.path) <
               std::tie(b.score.tier, b.score.gaps, b.score.start, b.score.length, b.path);
    }
};

// An overlay: magic, then the snapshot's timestamp, size in bytes and entry count, then the bitmap's
// length (8 bytes each); a bitmap with bit i set when snapshot entry i no longer holds; then a
// format 2 snapshot of the added names, whose volume records are the checkpoints reached. The three
// snapshot fields tie an overlay to the one snapshot it was made for.
constexpr std::size_t overlayHeader = 40;
constexpr std::string_view overlayMagic = "FGSEEKO1";

struct Overlay {
    std::string_view dropped;
    std::string_view added;
};

std::expected<Overlay, std::string> validateOverlay(std::string_view base, const Layout& layout, std::string_view overlay)
{
    auto bad = [](std::string_view why) -> std::expected<Overlay, std::string> { return std::unexpected("invalid seek overlay: " + std::string(why)); };
    if (overlay.size() < overlayHeader || overlay.substr(0, 8) != overlayMagic) return bad("header or version");
    if (number(overlay, 8) != number(base, 8) || number(overlay, 16) != base.size() || number(overlay, 24) != layout.count)
        return bad("made for another snapshot");
    std::size_t length = (layout.count + 7) / 8;
    if (number(overlay, 32) != length || length > overlay.size() - overlayHeader) return bad("bitmap length");
    Overlay parts{ overlay.substr(overlayHeader, length), overlay.substr(overlayHeader + length) };
    if (layout.count % 8 && (static_cast<unsigned char>(parts.dropped.back()) >> (layout.count % 8)))
        return bad("bitmap drops an entry the snapshot does not have");
    auto added = validateIndex(parts.added);
    if (!added) return std::unexpected(added.error());
    if (added->drives != layout.drives) return bad("volumes differ from the snapshot's");
    return parts;
}

// Whether the bitmap drops snapshot entry i. An empty bitmap, from no overlay, drops nothing.
bool dropped(std::string_view bitmap, std::size_t i)
{
    return !bitmap.empty() && ((static_cast<unsigned char>(bitmap[i / 8]) >> (i % 8)) & 1);
}

std::vector<SeekVolume> volumesOf(std::string_view bytes, const Layout& layout)
{
    std::vector<SeekVolume> volumes;
    for (std::size_t i = 0; i < layout.volumes; ++i) {
        std::size_t at = headerSize + i * volumeSize;
        volumes.push_back({ static_cast<char>(number(bytes, at)), number(bytes, at + 8), static_cast<std::int64_t>(number(bytes, at + 16)) });
    }
    return volumes;
}

// What one query looks for: the folded text, its code points, and whether it names a path.
struct Query {
    std::string lower;
    std::u32string points;
    bool path;
};

// The best `limit` entries of one snapshot for the query, skipping entries the bitmap drops, each
// worker validating the entries it scores. The hits borrow their paths from bytes.
std::expected<std::vector<Hit>, std::string> scanIndex(std::string_view bytes, const Layout& layout, std::string_view bitmap,
                                                       const Query& query, std::size_t limit, unsigned workers)
{
    std::size_t count = layout.count;
    // Below this grain, starting more OS threads costs more than the scan; measured in the README.
    workers = std::min(workers, static_cast<unsigned>(std::min<std::size_t>(maxWorkers, std::max<std::size_t>(1, count / 25000))));
    std::vector<std::vector<Hit>> results(workers);
    std::vector<std::string> errors(workers);
    auto scan = [&](unsigned worker) {
        try {
            std::priority_queue<Hit, std::vector<Hit>, Better> best;
            std::size_t begin = count * worker / workers, end = count * (worker + 1) / workers;
            for (std::size_t i = begin; i < end; ++i) {
                auto validated = validatedEntry(bytes, i, layout);
                if (!validated) {
                    errors[worker] = validated.error();
                    return;
                }
                if (dropped(bitmap, i)) continue;
                Entry entry = *validated;
                std::optional<TextScore> score;
                if (!query.path) score = scoreText(entry.lower.substr(entry.name), query.lower, query.points);
                if (!score) {
                    score = scoreText(entry.lower, query.lower, query.points);
                    if (score && !query.path) score->tier += 4;
                }
                if (!score) continue;
                Hit hit{ *score, entry.path };
                if (best.size() < limit) best.push(hit);
                else if (Better{}(hit, best.top())) {
                    best.pop();
                    best.push(hit);
                }
            }
            while (!best.empty()) {
                results[worker].push_back(best.top());
                best.pop();
            }
        } catch (const std::bad_alloc&) {
            errors[worker] = "insufficient memory for a seek search worker";
        }
    };
    {
        std::vector<std::jthread> threads;
        for (unsigned i = 1; i < workers; ++i) threads.emplace_back(scan, i);
        scan(0);
    }
    std::vector<Hit> merged;
    for (const auto& error : errors)
        if (!error.empty()) return std::unexpected(error);
    for (auto& result : results) append(merged, std::move(result));
    return merged;
}

constexpr std::string_view seekHelp =
    "usage: forge seek [options] <query>\n"
    "       forge seek --index [C: D: ...] [options]\n\n"
    "Windows NTFS filename/path index, with case-insensitive ranked fuzzy\n"
    "subsequences. No administrator, service, scheduled task or watcher is involved.\n"
    "\n"
    "options:\n"
    "  --index          Build the snapshot now, by listing every directory\n"
    "                   (minutes on a large drive). A query does this itself when\n"
    "                   it has no snapshot it can use.\n"
    "  --database PATH  Snapshot file; parent must exist. Default:\n"
    "                   %LOCALAPPDATA%\\Forge\\seek\\index.bin.\n"
    "  -j, --jobs N     Bounded workers, 1..64; default up to 4 CPUs. Small\n"
    "                   searches stay serial.\n"
    "  --top N          Maximum ranked results, 1..10000; default 20 (search only).\n"
    "  --as-indexed     Search the snapshot as it was indexed, without bringing it\n"
    "                   up to date from the journal (search only).\n"
    "  --               Treat remaining arguments as query/volumes, not options.\n"
    "  --help, -h       Show this help.\n"
    "\n"
    "Default indexing covers fixed local NTFS drives with drive letters. Explicit\n"
    "drives must be NTFS. Names are listed as the ordinary user sees them; from an\n"
    "administrator terminal that means with the unelevated desktop shell's token,\n"
    "and without such a shell nothing is listed. Inaccessible directories, what is\n"
    "below a reparse point and names that cannot be UTF-8 output lines are excluded\n"
    "and counted. Hard-link names are included.\n"
    "Snapshots are private to the user and replaced atomically, so a search can run\n"
    "during a build. A query first brings the snapshot up to date; it reads the USN\n"
    "journal from the snapshot's position, asks what each changed file ID is called\n"
    "now, and saves the difference beside the snapshot (<snapshot>.overlay) for the\n"
    "next query. A name counts only when every directory above it can be listed.\n"
    "With no snapshot, one that cannot be read, or one older than the journal still\n"
    "holds, the query first builds a new one as --index does and says so;\n"
    "--as-indexed never builds. seek reads a journal that exists and never creates\n"
    "one. No file content is read. Fuzzy matching preserves character order; it is\n"
    "not typo correction.\n"
    "Ranking: exact basename, prefix, substring, subsequence; then the full path. A\n"
    "path query matches the full path directly. Ties use gaps, position, length and\n"
    "the original path.\n"
    "stdout: paths, one per line. stderr: snapshot age/count, whether it was brought\n"
    "up to date, progress, exclusions and errors.\n"
    "Exit 0: matches, or the snapshot built; 1: no matches; 2: error/unsupported OS.\n\n"
    "Examples: forge seek --index\n"
    "          forge seek \"frgcpp\" --top 10\n";
} // namespace

std::expected<std::string, std::string> makeSeekIndex(std::span<const SeekName> names, std::span<const SeekVolume> volumes,
                                                      std::uint64_t timestamp)
{
    std::vector<const SeekName*> sorted;
    sorted.reserve(names.size());
    for (const auto& name : names) sorted.push_back(&name);
    // By path, then ID: of two names with one path the lower ID is kept, whatever order they came in.
    std::sort(sorted.begin(), sorted.end(), [](const SeekName* a, const SeekName* b) {
        return a->path != b->path ? a->path < b->path : a->id < b->id;
    });
    sorted.erase(std::unique(sorted.begin(), sorted.end(), [](const SeekName* a, const SeekName* b) { return a->path == b->path; }),
                 sorted.end());
    std::uint32_t drives = 0;
    for (const auto& volume : volumes) {
        if (volume.drive < 'A' || volume.drive > 'Z' || (drives & (1u << (volume.drive - 'A'))))
            return std::unexpected("seek volumes are distinct drive letters A to Z");
        if (volume.checkpoint < 0) return std::unexpected("seek volume checkpoint is negative");
        drives |= 1u << (volume.drive - 'A');
    }
    std::size_t entries = headerSize + volumes.size() * volumeSize;
    if (sorted.size() > (std::numeric_limits<std::size_t>::max() - entries) / entrySize)
        return std::unexpected("seek index is too large");
    std::string bytes(entries + sorted.size() * entrySize, '\0');
    bytes.replace(0, magic.size(), magic);
    putNumber(bytes, 8, timestamp);
    putNumber(bytes, 16, sorted.size());
    putNumber(bytes, 32, volumes.size());
    for (std::size_t i = 0; i < volumes.size(); ++i) {
        std::size_t at = headerSize + i * volumeSize;
        putNumber(bytes, at, static_cast<unsigned char>(volumes[i].drive));
        putNumber(bytes, at + 8, volumes[i].journal);
        putNumber(bytes, at + 16, static_cast<std::uint64_t>(volumes[i].checkpoint));
    }
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        std::string_view path = sorted[i]->path;
        if (!absolutePath(path) || path.find('/') != path.npos)
            return std::unexpected("seek requires absolute drive paths with backslash separators");
        if (!(drives & (1u << *driveBit(path[0]))))
            return std::unexpected("seek name is on a volume without a journal checkpoint: " + std::string(path.substr(0, 2)));
        auto lower = folded(path);
        if (!lower) return std::unexpected(lower.error());
        if (path.size() > std::numeric_limits<std::uint32_t>::max() || lower->size() > std::numeric_limits<std::uint32_t>::max())
            return std::unexpected("seek path is too long");
        std::size_t at = entries + i * entrySize;
        putNumber(bytes, at + 32, sorted[i]->id);
        putNumber(bytes, at, bytes.size());
        putNumber(bytes, at + 8, path.size(), 4);
        putNumber(bytes, at + 12, path.find_last_of('\\') + 1, 4);
        bytes.append(path);
        putNumber(bytes, at + 16, bytes.size());
        putNumber(bytes, at + 24, lower->size(), 4);
        putNumber(bytes, at + 28, lower->find_last_of('\\') + 1, 4);
        bytes.append(*lower);
    }
    putNumber(bytes, 24, bytes.size() - entries - sorted.size() * entrySize);
    return bytes;
}

std::expected<SeekSnapshot, std::string> readSeekIndex(std::string_view bytes, std::string_view overlay)
{
    auto layout = validateIndex(bytes);
    if (!layout) return std::unexpected(layout.error());
    SeekSnapshot snapshot{ number(bytes, 8), volumesOf(bytes, *layout), {} };
    Overlay parts{};
    if (!overlay.empty()) {
        auto valid = validateOverlay(bytes, *layout, overlay);
        if (!valid) return std::unexpected(valid.error());
        parts = *valid;
        auto added = readSeekIndex(parts.added);
        if (!added) return std::unexpected(added.error());
        snapshot = std::move(*added);
    }
    std::size_t addedCount = snapshot.names.size();
    snapshot.names.reserve(layout->count + addedCount);
    for (std::size_t i = 0; i < layout->count; ++i) {
        auto entry = validatedEntry(bytes, i, *layout);
        if (!entry) return std::unexpected(entry.error());
        if (!dropped(parts.dropped, i)) snapshot.names.push_back({ std::string(entry->path), entry->id });
    }
    if (addedCount)
        std::sort(snapshot.names.begin(), snapshot.names.end(), [](const SeekName& a, const SeekName& b) { return a.path < b.path; });
    return snapshot;
}

SeekCatchUp::SeekCatchUp(char drive, std::span<const SeekChange> changes,
                         const std::function<std::optional<SeekResolved>(std::uint64_t)>& resolve)
    : drive(drive)
{
    for (const auto& change : changes) rewalk[change.id] = rewalk[change.id] || change.rewalk;
    for (const auto& [id, walkIt] : rewalk) {
        (void)walkIt;
        now.emplace(id, resolve(id));
    }
}

bool SeekCatchUp::onDrive(std::string_view path) const
{
    return !path.empty() && driveBit(path[0]) == driveBit(drive);
}

void SeekCatchUp::note(std::string_view path, std::uint64_t id)
{
    if (!onDrive(path) || !rewalk.contains(id)) return;
    known.insert(id);
    const auto& current = now.at(id);
    if (!current) moved.emplace(path, nullptr);
    // A file's old name is recorded too; nothing is below a file, so it is never looked up.
    else if (current->paths.front() != path) moved.emplace(path, &current->paths.front());
}

bool SeekCatchUp::touches(std::uint64_t id) const
{
    return rewalk.contains(id);
}

std::vector<std::string> SeekCatchUp::reached() const
{
    std::vector<std::string> directories(walked.begin(), walked.end());
    for (const auto& [from, to] : moved) {
        (void)to;
        directories.push_back(from);
    }
    return directories;
}

void SeekCatchUp::seal()
{
    // A directory is walked when the journal asked for it, or when it is new to the old names: it
    // may have arrived with contents that were never listed and so have no record.
    for (const auto& [id, current] : now)
        if (current && current->directory && (rewalk.at(id) || !known.contains(id))) walked.insert(current->paths.front());
}

namespace {
// The nearest path above `path` that satisfies `found`, as the length of that prefix, or npos.
std::size_t nearestAbove(std::string_view path, const auto& found)
{
    for (std::size_t at = path.rfind('\\'); at != path.npos && at != 0; at = path.rfind('\\', at - 1))
        if (found(path.substr(0, at))) return at;
    return path.npos;
}
} // namespace

bool SeekCatchUp::belowWalked(std::string_view path) const
{
    return nearestAbove(path, [&](std::string_view prefix) { return walked.contains(prefix); }) != path.npos;
}

bool SeekCatchUp::affects(std::string_view path, std::uint64_t id) const
{
    if (!onDrive(path)) return false;
    return rewalk.contains(id) || nearestAbove(path, [&](std::string_view prefix) { return moved.contains(prefix); }) != path.npos ||
           belowWalked(path);
}

std::vector<SeekName> SeekCatchUp::replace(std::span<const SeekName> affected,
                                           const std::function<std::vector<SeekName>(std::string_view)>& walk) const
{
    // All moves are applied to the old paths at once, each name following only the nearest moved
    // directory above it. One after another would be wrong: when two directories swap names, the
    // second move would also carry off what the first had just put there. The nearest wins because
    // its new path is already complete, whatever happened to the directories above it.
    std::vector<SeekName> result;
    for (const auto& name : affected) {
        if (rewalk.contains(name.id)) continue; // added back below under its current names
        std::string_view path = name.path;
        std::size_t above = nearestAbove(path, [&](std::string_view prefix) { return moved.contains(prefix); });
        if (above == path.npos) continue; // affected only by a walk above it, which lists it again if it is still there
        if (const std::string* to = moved.find(path.substr(0, above))->second) result.push_back({ *to + std::string(path.substr(above)), name.id });
    }
    for (const auto& [id, current] : now)
        if (current)
            for (const auto& path : current->paths) result.push_back({ path, id });
    std::erase_if(result, [&](const SeekName& name) { return belowWalked(name.path); });
    for (const auto& directory : walked) {
        if (belowWalked(directory)) continue; // the walk of the directory above it covers this one
        auto seen = walk(directory);
        append(result, std::move(seen));
    }
    return result;
}

std::vector<SeekName> applySeekChanges(char drive, std::span<const SeekName> names, std::span<const SeekChange> changes,
                                       const std::function<std::optional<SeekResolved>(std::uint64_t)>& resolve,
                                       const std::function<std::vector<SeekName>(std::string_view)>& walk)
{
    SeekCatchUp catchUp(drive, changes, resolve);
    for (const auto& name : names) catchUp.note(name.path, name.id);
    catchUp.seal();
    std::vector<SeekName> result, affected;
    for (const auto& name : names) (catchUp.affects(name.path, name.id) ? affected : result).push_back(name);
    auto replaced = catchUp.replace(affected, walk);
    append(result, std::move(replaced));
    // No path is repeated when resolve and walk describe one moment: a touched name is dropped and
    // added once, and a walked directory is cleared before its walk. If the files changed between
    // two answers a path can appear twice; makeSeekIndex keeps one, and the next catch-up sees the
    // change that caused it.
    std::sort(result.begin(), result.end(), [](const SeekName& a, const SeekName& b) { return a.path != b.path ? a.path < b.path : a.id < b.id; });
    return result;
}

std::expected<std::string, std::string>
advanceSeekOverlay(std::string_view base, std::string_view overlay, std::span<const SeekVolumeChanges> volumes,
                   const std::function<std::optional<SeekResolved>(char, std::uint64_t)>& resolve,
                   const std::function<std::vector<SeekName>(std::string_view)>& walk, std::uint64_t timestamp)
{
    auto layout = validateIndex(base);
    if (!layout) return std::unexpected(layout.error());
    std::string bitmap((layout->count + 7) / 8, '\0');
    std::vector<SeekName> added;
    std::vector<SeekVolume> held = volumesOf(base, *layout);
    if (!overlay.empty()) {
        auto parts = validateOverlay(base, *layout, overlay);
        if (!parts) return std::unexpected(parts.error());
        auto before = readSeekIndex(parts->added);
        if (!before) return std::unexpected(before.error());
        bitmap = parts->dropped;
        added = std::move(before->names);
        held = std::move(before->volumes);
    }

    // One catch-up per volume, in the snapshot's volume order. Every held volume must move forward on
    // its own journal: a volume left out would keep a checkpoint the others have passed, and another
    // journal's numbers say nothing about this one's.
    if (volumes.size() != held.size()) return std::unexpected("seek catch-up must cover each of the snapshot's volumes once");
    std::vector<SeekCatchUp> catchUps;
    std::vector<SeekVolume> reached;
    for (const auto& volume : held) {
        auto found = std::find_if(volumes.begin(), volumes.end(), [&](const SeekVolumeChanges& v) { return v.reached.drive == volume.drive; });
        if (found == volumes.end()) return std::unexpected(std::string("seek catch-up has no changes for volume ") + volume.drive + ":");
        if (found->reached.journal != volume.journal)
            return std::unexpected(std::string("seek catch-up is from another journal on ") + volume.drive + ":");
        if (found->reached.checkpoint < volume.checkpoint)
            return std::unexpected(std::string("seek catch-up ends before the checkpoint already held on ") + volume.drive + ":");
        char drive = volume.drive;
        catchUps.emplace_back(drive, found->changes, [&resolve, drive](std::uint64_t id) { return resolve(drive, id); });
        reached.push_back(found->reached);
    }

    // First pass, over IDs alone. An entry's ID sits at a fixed place, so the entries nothing touched
    // cost one lookup each and their paths are never read. Reading and validating every path instead
    // took 0.8 s a pass on a 1,083,190-name snapshot (seek freshness design §5d).
    std::vector<std::size_t> candidates;
    for (std::size_t i = 0; i < layout->count; ++i) {
        if (dropped(bitmap, i)) continue; // an earlier catch-up already replaced it
        std::uint64_t id = number(base, layout->entries + i * entrySize + 32);
        if (std::none_of(catchUps.begin(), catchUps.end(), [&](const SeekCatchUp& catchUp) { return catchUp.touches(id); })) continue;
        auto entry = validatedEntry(base, i, *layout);
        if (!entry) return std::unexpected(entry.error());
        for (auto& catchUp : catchUps) catchUp.note(entry->path, entry->id);
        candidates.push_back(i);
    }
    for (const auto& name : added)
        for (auto& catchUp : catchUps) catchUp.note(name.path, name.id);
    for (auto& catchUp : catchUps) catchUp.seal();

    // What lies below a directory that moved, went or is to be walked is affected with no touched ID
    // of its own. Entries are in path order (validatedEntry refuses a snapshot where they are not),
    // so each such directory's contents are one run of entries, found by bisection.
    for (const auto& catchUp : catchUps)
        for (const std::string& directory : catchUp.reached()) {
            const std::string prefix = directory + "\\";
            std::size_t low = 0, high = layout->count;
            while (low < high) {
                std::size_t middle = low + (high - low) / 2;
                auto entry = validatedEntry(base, middle, *layout);
                if (!entry) return std::unexpected(entry.error());
                if (entry->path < prefix) low = middle + 1;
                else high = middle;
            }
            for (; low < layout->count; ++low) {
                auto entry = validatedEntry(base, low, *layout);
                if (!entry) return std::unexpected(entry.error());
                if (!entry->path.starts_with(prefix)) break;
                candidates.push_back(low);
            }
        }

    // Second pass, over those candidates: an affected snapshot entry is dropped, an affected added
    // name leaves the overlay; both are handed to their volume's catch-up, whose replacement joins
    // the added names. A candidate listed twice (touched, and below a moved directory) is dropped the
    // first time and skipped the second.
    std::vector<std::vector<SeekName>> affected(catchUps.size());
    auto affecting = [&](std::string_view path, std::uint64_t id) {
        for (std::size_t k = 0; k < catchUps.size(); ++k)
            if (catchUps[k].affects(path, id)) return k;
        return catchUps.size();
    };
    for (std::size_t i : candidates) {
        if (dropped(bitmap, i)) continue; // nothing left of it to replace
        auto entry = validatedEntry(base, i, *layout);
        if (!entry) return std::unexpected(entry.error());
        std::size_t k = affecting(entry->path, entry->id);
        if (k == catchUps.size()) continue;
        bitmap[i / 8] = static_cast<char>(static_cast<unsigned char>(bitmap[i / 8]) | (1u << (i % 8)));
        affected[k].push_back({ std::string(entry->path), entry->id });
    }
    std::vector<SeekName> next;
    for (auto& name : added) {
        std::size_t k = affecting(name.path, name.id);
        (k == catchUps.size() ? next : affected[k]).push_back(std::move(name));
    }
    for (std::size_t k = 0; k < catchUps.size(); ++k) {
        auto replaced = catchUps[k].replace(affected[k], walk);
        append(next, std::move(replaced));
    }

    auto snapshot = makeSeekIndex(next, reached, timestamp);
    if (!snapshot) return std::unexpected(snapshot.error());
    std::string bytes(overlayHeader, '\0');
    bytes.replace(0, overlayMagic.size(), overlayMagic);
    putNumber(bytes, 8, number(base, 8));
    putNumber(bytes, 16, base.size());
    putNumber(bytes, 24, layout->count);
    putNumber(bytes, 32, bitmap.size());
    return bytes + bitmap + *snapshot;
}

std::expected<std::vector<std::string>, std::string> searchSeekIndex(std::string_view bytes, std::string_view query,
                                                                     std::size_t limit, unsigned workers, std::string_view overlay)
{
    if (query.empty() || trim(query).empty() || limit == 0 || workers == 0 || workers > maxWorkers)
        return std::unexpected("seek requires a nonempty query, a positive limit and 1..64 workers");
    auto lower = folded(query);
    if (!lower) return std::unexpected(lower.error());
    auto layout = validateIndex(bytes);
    if (!layout) return std::unexpected(layout.error());
    Query wanted{ *lower, {}, lower->find('\\') != lower->npos };
    for (std::size_t at = 0; at < lower->size();) wanted.points.push_back(nextCodePoint(*lower, at));
    Overlay parts{};
    if (!overlay.empty()) {
        auto valid = validateOverlay(bytes, *layout, overlay);
        if (!valid) return std::unexpected(valid.error());
        parts = *valid;
    }
    auto merged = scanIndex(bytes, *layout, parts.dropped, wanted, limit, workers);
    if (!merged) return std::unexpected(merged.error());
    if (!overlay.empty()) {
        // The added names are a snapshot of their own; its best join the snapshot's and rank with them.
        auto added = scanIndex(parts.added, *validateIndex(parts.added), {}, wanted, limit, workers);
        if (!added) return std::unexpected(added.error());
        append(*merged, std::move(*added));
    }
    std::sort(merged->begin(), merged->end(), Better{});
    std::vector<std::string> paths;
    for (std::size_t i = 0; i < std::min(limit, merged->size()); ++i) paths.emplace_back((*merged)[i].path);
    return paths;
}

namespace {
#ifdef _WIN32
struct Options {
    bool index = false;
    bool limitSet = false;
    bool asIndexed = false;
    std::string database;
    unsigned workers = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
    unsigned limit = 20;
    std::vector<std::string> operands;
};

std::expected<Options, std::string> parseOptions(std::span<const std::string_view> args)
{
    Options options;
    bool literal = false;
    std::unordered_set<std::string_view> seen;
    for (std::size_t i = 0; i < args.size(); ++i) {
        auto arg = args[i];
        if (!literal && arg == "--") {
            literal = true;
            continue;
        }
        if (!literal && arg.starts_with('-')) {
            std::string_view option = arg == "-j" ? "--jobs" : arg; // -j and --jobs are one option
            if (!seen.insert(option).second) return std::unexpected("duplicate option " + std::string(arg));
            if (option == "--index") options.index = true;
            else if (option == "--as-indexed") options.asIndexed = true;
            else if (option == "--database" || option == "--jobs" || option == "--top") {
                if (++i == args.size() || args[i].empty()) return std::unexpected("missing value for " + std::string(arg));
                if (option == "--database") options.database = args[i];
                else {
                    unsigned value = 0;
                    auto [end, error] = std::from_chars(args[i].data(), args[i].data() + args[i].size(), value);
                    unsigned maximum = option == "--jobs" ? maxWorkers : 10000;
                    if (error != std::errc() || end != args[i].data() + args[i].size() || value == 0 || value > maximum)
                        return std::unexpected(std::string(arg) + " must be 1.." + std::to_string(maximum));
                    if (option == "--jobs") options.workers = value;
                    else {
                        options.limit = value;
                        options.limitSet = true;
                    }
                }
            } else if (auto retired = retiredOption("seek", arg)) return std::unexpected(*retired);
            else return std::unexpected("unknown option " + std::string(arg));
        } else options.operands.emplace_back(arg);
    }
    if (options.index) {
        if (options.limitSet) return std::unexpected("--top is only valid for searches");
        if (options.asIndexed) return std::unexpected("--as-indexed is only valid for searches");
        for (auto& drive : options.operands) {
            if ((drive.size() != 2 && drive.size() != 3) || !absolutePath(drive.substr(0, 2) + "\\") ||
                (drive.size() == 3 && drive[2] != '\\'))
                return std::unexpected("expected a drive such as C:, not " + drive);
            if (drive[0] >= 'a' && drive[0] <= 'z') drive[0] -= 'a' - 'A';
            drive.resize(2);
        }
        std::sort(options.operands.begin(), options.operands.end());
        options.operands.erase(std::unique(options.operands.begin(), options.operands.end()), options.operands.end());
    } else if (options.operands.size() != 1 || trim(options.operands[0]).empty())
        return std::unexpected("give one nonempty query; quote queries containing spaces (see --help)");
    return options;
}

std::string winError(std::string_view operation, DWORD code = GetLastError())
{
    return std::string(operation) + ": Windows error " + std::to_string(code);
}

std::wstring nativePath(std::string_view path)
{
    return L"\\\\?\\" + utf8ToUtf16(path);
}

struct Identity {
    Handle ordinary;
    std::string sid;

    // Whom to see files as. fromDesktopShell: take the desktop shell's token, which must be
    // unelevated and the same user's; that is the ordinary view when this process is elevated.
    // Otherwise this process's own token with its privileges disabled.
    static std::expected<Identity, std::string> get(bool fromDesktopShell)
    {
        Handle process;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &process.value))
            return std::unexpected(winError("open user token"));
        TOKEN_ELEVATION elevation{};
        DWORD needed = 0;
        if (!GetTokenInformation(process.value, TokenElevation, &elevation, sizeof(elevation), &needed))
            return std::unexpected(winError("query elevation"));
        Handle shellProcess;
        Handle shellToken;
        Handle fixtureToken;
        HANDLE source = process.value;
        if (fromDesktopShell) {
            DWORD pid = 0;
            HWND shell = GetShellWindow();
            if (!shell || !GetWindowThreadProcessId(shell, &pid) || !pid)
                return std::unexpected("indexing requires an unelevated desktop shell for the same user");
            shellProcess = Handle(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
            if (!shellProcess || !OpenProcessToken(shellProcess.value, TOKEN_QUERY | TOKEN_DUPLICATE, &shellToken.value))
                return std::unexpected(winError("open ordinary desktop shell token"));
            TOKEN_ELEVATION shellElevation{};
            if (!GetTokenInformation(shellToken.value, TokenElevation, &shellElevation, sizeof(shellElevation), &needed))
                return std::unexpected(winError("verify desktop shell elevation"));
            if (shellElevation.TokenIsElevated)
                return std::unexpected("desktop shell must be unelevated; refusing to index with administrative visibility");
            source = shellToken.value;
        } else {
            // Headless test hosts need no shell; disable backup/restore privileges for fixtures.
            if (!CreateRestrictedToken(process.value, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, &fixtureToken.value))
                return std::unexpected(winError("restrict fixture token"));
            source = fixtureToken.value;
        }
        Identity result;
        if (!DuplicateTokenEx(source, TOKEN_QUERY | TOKEN_IMPERSONATE, nullptr, SecurityImpersonation,
                              TokenImpersonation, &result.ordinary.value))
            return std::unexpected(winError("duplicate ordinary token"));
        auto userSid = [](HANDLE token) -> std::expected<std::string, std::string> {
            DWORD length = 0;
            GetTokenInformation(token, TokenUser, nullptr, 0, &length);
            if (!length) return std::unexpected(winError("size token user"));
            std::vector<char> bytes(length);
            if (!GetTokenInformation(token, TokenUser, bytes.data(), length, &length))
                return std::unexpected(winError("read token user"));
            LPWSTR text = nullptr;
            auto user = reinterpret_cast<const TOKEN_USER*>(bytes.data());
            if (!ConvertSidToStringSidW(user->User.Sid, &text))
                return std::unexpected(winError("format user SID"));
            std::string sid = utf16ToUtf8(text);
            LocalFree(text);
            return sid;
        };
        auto processSid = userSid(process.value);
        auto ordinarySid = userSid(result.ordinary.value);
        if (!processSid) return std::unexpected(processSid.error());
        if (!ordinarySid) return std::unexpected(ordinarySid.error());
        if (*processSid != *ordinarySid) return std::unexpected("desktop shell belongs to a different user; elevate as the same account");
        result.sid = *ordinarySid;
        return result;
    }
};

class Impersonation
{
    bool active = false;
    Handle previous;

public:
    Impersonation() = default;
    Impersonation(const Impersonation&) = delete;
    Impersonation& operator=(const Impersonation&) = delete;
    ~Impersonation()
    {
        if (active && !(previous ? SetThreadToken(nullptr, previous.value) : RevertToSelf())) {
            std::fputs("forge seek: fatal: cannot restore thread identity\n", stderr);
            std::terminate();
        }
    }
    std::expected<void, std::string> begin(HANDLE token)
    {
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_IMPERSONATE | TOKEN_QUERY, TRUE, &previous.value) &&
            GetLastError() != ERROR_NO_TOKEN)
            return std::unexpected(winError("save thread identity"));
        if (!ImpersonateLoggedOnUser(token)) return std::unexpected(winError("use unelevated identity"));
        active = true;
        return {};
    }
};

class PrivateSecurity
{
    PSECURITY_DESCRIPTOR descriptor = nullptr;

public:
    SECURITY_ATTRIBUTES attributes{ sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE };
    PrivateSecurity() = default;
    PrivateSecurity(const PrivateSecurity&) = delete;
    PrivateSecurity& operator=(const PrivateSecurity&) = delete;
    ~PrivateSecurity()
    {
        if (descriptor) LocalFree(descriptor);
    }
    std::expected<void, std::string> initialize(const std::string& sid)
    {
        std::string sddl = "O:" + sid + "D:P(A;;FA;;;SY)(A;;FA;;;" + sid + ")";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(utf8ToUtf16(sddl).c_str(), SDDL_REVISION_1,
                                                                  &descriptor, nullptr))
            return std::unexpected(winError("create private index permissions"));
        attributes.lpSecurityDescriptor = descriptor;
        return {};
    }
};

std::expected<std::string, std::string> databasePath(const Options& options, PrivateSecurity* security)
{
    std::string path = options.database;
    if (path.empty()) {
        DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
        if (!length) return std::unexpected("LOCALAPPDATA is not set; use --database");
        std::wstring base(length, L'\0');
        DWORD read = GetEnvironmentVariableW(L"LOCALAPPDATA", base.data(), length);
        if (!read || read >= length) return std::unexpected(winError("read LOCALAPPDATA"));
        base.resize(read);
        path = utf16ToUtf8(base) + "\\Forge\\seek\\index.bin";
    }
    if (auto valid = validateUtf8(path); !valid) return std::unexpected(valid.error());
    if (!printable(path) || path.find('\0') != path.npos)
        return std::unexpected("invalid database path");
    std::replace(path.begin(), path.end(), '/', '\\');
    auto input = utf8ToUtf16(path);
    DWORD length = GetFullPathNameW(input.c_str(), 0, nullptr, nullptr);
    if (!length) return std::unexpected(winError("resolve database path"));
    std::wstring full(length, L'\0');
    DWORD read = GetFullPathNameW(input.c_str(), length, full.data(), nullptr);
    if (!read || read >= length) return std::unexpected(winError("resolve database path"));
    full.resize(read);
    path = utf16ToUtf8(full);
    if (!absolutePath(path) || path.back() == '\\' || path.find(':', 2) != path.npos)
        return std::unexpected("database must be a local drive file, not a device, stream or directory");
    if (path[0] >= 'a' && path[0] <= 'z') path[0] -= 'a' - 'A';
    if (security) {
        for (std::size_t at = path.find('\\', 3); at != path.npos; at = path.find('\\', at + 1)) {
            auto directory = nativePath(path.substr(0, at));
            DWORD attributes = GetFileAttributesW(directory.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES && options.database.empty()) {
                if (!CreateDirectoryW(directory.c_str(), &security->attributes) && GetLastError() != ERROR_ALREADY_EXISTS)
                    return std::unexpected(winError("create seek cache directory"));
                attributes = GetFileAttributesW(directory.c_str());
            }
            if (attributes == INVALID_FILE_ATTRIBUTES)
                return std::unexpected(winError("database parent must exist"));
            if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                return std::unexpected("database parent must be a real directory, not a reparse point");
        }
        DWORD attributes = GetFileAttributesW(nativePath(path).c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
            return std::unexpected("database must be a regular file, not a reparse point");
    }
    return path;
}

std::expected<Handle, std::string> lockDatabase(std::string_view path, PrivateSecurity& security)
{
    Handle handle(CreateFileW(nativePath(std::string(path) + ".lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                              &security.attributes, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle) return std::unexpected(winError("lock database (another indexer may be running)"));
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle.value, &info))
        return std::unexpected(winError("inspect indexer lock"));
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
        return std::unexpected("indexer lock must be a regular file");
    return handle;
}

std::expected<void, std::string> publish(std::string_view path, std::string_view bytes, PrivateSecurity& security)
{
    static std::atomic<unsigned> sequence{ 0 };
    std::string temp = std::string(path) + "." + std::to_string(GetCurrentProcessId()) + "." +
                       std::to_string(sequence.fetch_add(1)) + ".tmp";
    Handle file(CreateFileW(nativePath(temp).c_str(), GENERIC_WRITE, 0, &security.attributes,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return std::unexpected(winError("create snapshot temporary file"));
    std::string error;
    for (std::size_t offset = 0; offset < bytes.size();) {
        DWORD written = 0;
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1u << 20));
        if (!WriteFile(file.value, bytes.data() + offset, chunk, &written, nullptr) || written == 0) {
            error = winError("write snapshot");
            break;
        }
        offset += written;
    }
    if (error.empty() && !FlushFileBuffers(file.value)) error = winError("flush snapshot");
    file.reset();
    if (error.empty() && !MoveFileExW(nativePath(temp).c_str(), nativePath(path).c_str(),
                                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        error = winError("publish snapshot");
    if (!error.empty()) {
        if (!DeleteFileW(nativePath(temp).c_str()))
            error += "; " + winError("remove unpublished temporary snapshot");
        return std::unexpected(error);
    }
    return {};
}

struct UsnRecord {
    std::uint64_t id;
    std::uint32_t reason;
    std::uint32_t attributes;
};

std::expected<std::string, std::string> wideName(std::string_view bytes)
{
    if (bytes.empty() || bytes.size() % 2) return std::unexpected("invalid UTF-16 name length");
    std::wstring name(bytes.size() / 2, L'\0');
    std::memcpy(name.data(), bytes.data(), bytes.size());
    auto result = utf16ToUtf8Strict(name);
    if (!result) return std::unexpected(winError("decode filesystem name"));
    if (!printable(*result) || result->find_first_of("\\/") != result->npos)
        return std::unexpected("filesystem name contains unsupported separators or control characters");
    return std::move(*result);
}

// The records in one buffer returned by a journal read: the next position (8 bytes), then V2
// records. Only the fields seek uses are kept. The unprivileged read returns records with no name
// (0 of 208,839 had one, seek freshness design §2), so a name is checked for bounds when present
// and never read.
std::expected<std::vector<UsnRecord>, std::string> parseUsn(std::string_view bytes)
{
    if (bytes.size() < 8) return std::unexpected("truncated USN buffer");
    std::vector<UsnRecord> records;
    for (std::size_t at = 8; at < bytes.size();) {
        if (bytes.size() - at < 60) return std::unexpected("truncated USN record");
        auto length = number(bytes, at, 4);
        if (length < 60 || length % 8 || length > bytes.size() - at)
            return std::unexpected("invalid USN record length");
        if (number(bytes, at + 4, 2) != 2)
            return std::unexpected("unsupported USN record version; this NTFS indexer requires V2 records");
        auto nameLength = number(bytes, at + 56, 2), nameOffset = number(bytes, at + 58, 2);
        if (nameLength != 0 && (nameOffset < 60 || nameOffset > length || nameLength % 2 || nameLength > length - nameOffset))
            return std::unexpected("invalid USN name bounds");
        records.push_back({ number(bytes, at + 8),
                            static_cast<std::uint32_t>(number(bytes, at + 40, 4)),
                            static_cast<std::uint32_t>(number(bytes, at + 52, 4)) });
        at += static_cast<std::size_t>(length);
    }
    return records;
}

struct Child {
    std::uint64_t id;
    DWORD attributes;
    std::string name;
};

bool supportedName(std::string_view bytes)
{
    for (std::size_t at = 0; at < bytes.size(); at += 2) {
        auto c = number(bytes, at, 2);
        if (c < 32 || c == 127 || c == '/' || c == '\\' || (c >= 0xdc00 && c <= 0xdfff)) return false;
        if (c >= 0xd800 && c <= 0xdbff) {
            at += 2;
            if (at == bytes.size()) return false;
            auto low = number(bytes, at, 2);
            if (low < 0xdc00 || low > 0xdfff) return false;
        }
    }
    return true;
}

std::expected<std::vector<Child>, std::string> parseDirectory(std::string_view bytes, std::size_t* unsupported = nullptr)
{
    constexpr std::size_t nameOffset = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
    std::vector<Child> entries;
    for (std::size_t at = 0;;) {
        if (bytes.size() - at < nameOffset) return std::unexpected("truncated directory record");
        auto next = number(bytes, at, 4);
        auto length = number(bytes, at + offsetof(FILE_ID_BOTH_DIR_INFO, FileNameLength), 4);
        std::size_t available = bytes.size() - at;
        if (next && (next < nameOffset || next > available || next % 8))
            return std::unexpected("invalid directory record offset");
        if (length == 0 || length % 2 || length > (next ? next : available) - nameOffset)
            return std::unexpected("invalid directory name bounds");
        auto rawName = bytes.substr(at + nameOffset, static_cast<std::size_t>(length));
        if (!supportedName(rawName)) {
            if (!unsupported) return std::unexpected("filename cannot be represented as a UTF-8 output line");
            ++*unsupported;
            if (!next) break;
            at += static_cast<std::size_t>(next);
            continue;
        }
        auto name = wideName(rawName);
        if (!name) return std::unexpected(name.error());
        if (*name != "." && *name != "..")
            entries.push_back({ number(bytes, at + offsetof(FILE_ID_BOTH_DIR_INFO, FileId)),
                                static_cast<DWORD>(number(bytes, at + offsetof(FILE_ID_BOTH_DIR_INFO, FileAttributes), 4)),
                                std::move(*name) });
        if (!next) break;
        at += static_cast<std::size_t>(next);
    }
    return entries;
}

struct Directory {
    std::vector<Child> children;
    bool blocked = false;
    std::size_t unsupported = 0;
};

std::string asciiLower(std::string_view text)
{
    std::string result(text);
    for (char& c : result)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
}

// Whether a file name in the database's directory is one seek writes itself: the snapshot, its
// overlay, the lock, or a temporary of the snapshot or overlay (<file>.<pid>.<sequence>.tmp). These
// are never index names; indexing them would make every write to the index a change to index.
bool ownedName(std::string_view fileName, std::string_view databaseName)
{
    std::string name = asciiLower(fileName);
    for (const std::string& base : { asciiLower(databaseName), asciiLower(databaseName) + ".overlay" }) {
        if (name == base) return true;
        std::string prefix = base + ".";
        if (!name.starts_with(prefix) || !name.ends_with(".tmp")) continue;
        std::string_view middle = std::string_view(name).substr(prefix.size(), name.size() - prefix.size() - 4);
        auto dot = middle.find('.');
        if (dot == middle.npos || dot == 0 || dot + 1 == middle.size()) continue;
        if (std::all_of(middle.begin(), middle.end(), [](char c) { return c == '.' || (c >= '0' && c <= '9'); }) &&
            middle.find('.', dot + 1) == middle.npos)
            return true;
    }
    return name == asciiLower(databaseName) + ".lock";
}

// The same for a full path, given the database's full path.
bool ownedPath(std::string_view path, std::string_view database)
{
    auto slash = path.find_last_of('\\'), databaseSlash = database.find_last_of('\\');
    if (slash == path.npos || databaseSlash == database.npos) return false;
    return asciiLower(path.substr(0, slash)) == asciiLower(database.substr(0, databaseSlash)) &&
           ownedName(path.substr(slash + 1), database.substr(databaseSlash + 1));
}

std::uint64_t fileId(const BY_HANDLE_FILE_INFORMATION& info)
{
    return (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
}

bool expectedExclusion(DWORD error)
{
    return error == ERROR_ACCESS_DENIED || error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ||
           error == ERROR_DELETE_PENDING;
}

std::expected<Directory, std::string> listDirectory(std::string_view path, std::uint64_t id, HANDLE ordinary)
{
    Impersonation impersonation;
    if (auto status = impersonation.begin(ordinary); !status) return std::unexpected(status.error());
    Handle directory(CreateFileW(nativePath(path).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    Directory result;
    if (!directory) {
        DWORD error = GetLastError();
        if (expectedExclusion(error)) {
            result.blocked = true;
            return result;
        }
        return std::unexpected(winError("open directory " + std::string(path), error));
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(directory.value, &info))
        return std::unexpected(winError("identify directory " + std::string(path)));
    if (fileId(info) != id || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        result.blocked = true;
        return result;
    }
    std::array<char, 65536> buffer{};
    for (;;) {
        if (!GetFileInformationByHandleEx(directory.value, FileIdBothDirectoryInfo, buffer.data(),
                                          static_cast<DWORD>(buffer.size()))) {
            DWORD error = GetLastError();
            if (error == ERROR_NO_MORE_FILES) return result;
            if (expectedExclusion(error)) {
                result.children.clear();
                result.blocked = true;
                return result;
            }
            return std::unexpected(winError("list directory " + std::string(path), error));
        }
        auto entries = parseDirectory(std::string_view(buffer.data(), buffer.size()), &result.unsupported);
        if (!entries) return std::unexpected(std::string(path) + ": " + entries.error());
        append(result.children, std::move(*entries));
    }
}

constexpr DWORD metadataReasons =
    USN_REASON_FILE_CREATE | USN_REASON_FILE_DELETE | USN_REASON_RENAME_OLD_NAME | USN_REASON_RENAME_NEW_NAME |
    USN_REASON_BASIC_INFO_CHANGE | USN_REASON_SECURITY_CHANGE | USN_REASON_REPARSE_POINT_CHANGE | USN_REASON_HARD_LINK_CHANGE;

// The journal's state on an open volume. where: the volume's name, for the error. seek reads a
// journal that exists and never creates one.
std::expected<USN_JOURNAL_DATA_V0, std::string> queryJournal(HANDLE volume, const std::string& where)
{
    USN_JOURNAL_DATA_V0 journal{};
    DWORD returned = 0;
    if (!DeviceIoControl(volume, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &journal, sizeof(journal), &returned, nullptr))
        return std::unexpected(winError("read the NTFS journal on " + where + " (seek never creates one)"));
    if (returned < sizeof(journal)) return std::unexpected("truncated USN journal metadata");
    return journal;
}

// Whether reading can continue from cursor: the same journal, and a position it still holds.
bool journalHolds(std::uint64_t id, USN cursor, const USN_JOURNAL_DATA_V0& journal)
{
    return journal.UsnJournalID == id && cursor >= journal.FirstUsn && cursor >= journal.LowestValidUsn && cursor <= journal.NextUsn;
}

// Reads one volume's journal from `from` until `until` is reached or passed, handing `record` every
// record with a reason seek acts on. The read is FSCTL_READ_UNPRIVILEGED_USN_JOURNAL, which an
// ordinary user may make and which gives file IDs and reasons, no names. volume: a handle from
// openJournal. journalId: the journal the positions belong to. where: the volume's name, for errors.
// Returns the position reached, from which the next read continues.
std::expected<USN, std::string> readJournal(HANDLE volume, std::uint64_t journalId, USN from, USN until, const std::string& where,
                                            const std::function<void(const UsnRecord&)>& record)
{
    std::vector<char> buffer(1u << 20);
    USN cursor = from;
    while (cursor < until) {
        READ_USN_JOURNAL_DATA_V0 request{};
        request.StartUsn = cursor;
        request.ReasonMask = metadataReasons;
        request.UsnJournalID = journalId;
        DWORD returned = 0;
        if (!DeviceIoControl(volume, FSCTL_READ_UNPRIVILEGED_USN_JOURNAL, &request, sizeof(request), buffer.data(), static_cast<DWORD>(buffer.size()), &returned, nullptr))
            return std::unexpected(winError("read the NTFS journal on " + where + "; rebuild with --index if it was reset"));
        std::string_view bytes(buffer.data(), returned);
        auto records = parseUsn(bytes);
        if (!records) return std::unexpected(records.error());
        USN next = static_cast<USN>(number(bytes, 0));
        if (next <= cursor) return std::unexpected("the NTFS journal on " + where + " made no progress; rebuild with --index");
        for (const auto& found : *records)
            if (found.reason & metadataReasons) record(found);
        cursor = next;
    }
    return cursor;
}

// The journal state of a volume now, read as an ordinary user, with the volume handle it was read
// through. SYNCHRONIZE | FILE_TRAVERSE is the access an unelevated process is granted on a volume
// and that the journal query accepts; GENERIC_READ is refused (seek freshness design §2).
struct OpenJournal {
    Handle volume;
    USN_JOURNAL_DATA_V0 data{};
};

std::expected<OpenJournal, std::string> openJournal(char drive)
{
    std::string name = std::string(1, drive) + ":";
    OpenJournal journal;
    journal.volume = Handle(CreateFileW(utf8ToUtf16("\\\\.\\" + name).c_str(), SYNCHRONIZE | FILE_TRAVERSE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!journal.volume) return std::unexpected(winError("open volume " + name));
    auto queried = queryJournal(journal.volume.value, name);
    if (!queried) return std::unexpected(queried.error());
    journal.data = *queried;
    return journal;
}

// What the journal reports on one volume from a held checkpoint to now, read as an ordinary user:
// the touched file IDs, each once, and the position reached. The records carry no names. A directory
// whose permissions or reparse state changed asks for a walk, since what is listable below it may
// have changed with no record of its own.
// Nothing, rather than an error, when the journal cannot continue from the checkpoint (it has
// dropped that history, or is a different journal): that is a state to act on, by building a new
// snapshot, where a failed read is not.
std::expected<std::optional<SeekVolumeChanges>, std::string> journalChanges(const SeekVolume& held)
{
    auto journal = openJournal(held.drive);
    if (!journal) return std::unexpected(journal.error());
    std::string name = std::string(1, held.drive) + ":";
    if (!journalHolds(held.journal, held.checkpoint, journal->data)) return std::nullopt;
    std::unordered_map<std::uint64_t, bool> touched;
    auto reached = readJournal(journal->volume.value, held.journal, held.checkpoint, journal->data.NextUsn,
                               name, [&](const UsnRecord& record) {
                                   bool walk = (record.attributes & FILE_ATTRIBUTE_DIRECTORY) &&
                                               (record.reason & (USN_REASON_SECURITY_CHANGE | USN_REASON_REPARSE_POINT_CHANGE));
                                   touched[record.id] = touched[record.id] || walk;
                               });
    if (!reached) return std::unexpected(reached.error());
    SeekVolumeChanges changes{ { held.drive, held.journal, *reached }, {} };
    for (const auto& [id, walk] : touched) changes.changes.push_back({ id, walk });
    return changes;
}

// A UTF-16 path as UTF-8, or nothing when it has an unpaired surrogate or a control character: such
// a name cannot be an output line, and the indexer leaves it out for the same reason.
std::optional<std::string> utf8Path(std::wstring_view wide)
{
    if (wide.empty()) return std::nullopt;
    auto result = utf16ToUtf8Strict(wide);
    if (!result || !printable(*result)) return std::nullopt;
    return result;
}

// One volume's files as the ordinary user sees them now, for a catch-up: what a file ID is called,
// and what is below a directory. "Sees" means what a walk from the root would list, so a name counts
// only when every directory above it can be listed: a file in a directory the user may not list
// still opens by ID and reports its path (seek freshness design §5c), and taking that as visible
// would add names no fresh index would hold.
class VolumeFiles
{
    std::string root; // "C:\"
    Handle rootHandle;
    HANDLE ordinary;
    std::string database;
    std::unordered_map<std::string, bool> listable;

    bool canList(const std::string& directory)
    {
        auto known = listable.find(directory);
        if (known != listable.end()) return known->second;
        Handle handle(CreateFileW(nativePath(directory).c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        // A reparse point is listed by name and never entered, by the indexer and so here.
        bool ok = handle && GetFileInformationByHandle(handle.value, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
        listable.emplace(directory, ok);
        return ok;
    }

    bool visible(const std::string& path)
    {
        for (std::size_t at = path.find('\\', root.size()); at != path.npos; at = path.find('\\', at + 1))
            if (!canList(path.substr(0, at))) return false;
        return canList(root);
    }

public:
    std::string error; // the first failure that was not a file being gone or out of sight
    // What the walks so far left out, so a caller can say so: directories that could not be listed
    // or had gone, and names that cannot be UTF-8 output lines.
    std::size_t unlistable = 0;
    std::size_t unsupported = 0;

    // drive: the volume's letter. ordinary: the token to act as. database: the snapshot's full path,
    // whose own files are never names.
    VolumeFiles(char drive, HANDLE ordinary, std::string database)
        : root(std::string(1, drive) + ":\\"), ordinary(ordinary), database(std::move(database))
    {
        rootHandle = Handle(CreateFileW(nativePath(root).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        if (!rootHandle) error = winError("open volume root " + root);
    }

    std::optional<SeekResolved> resolve(std::uint64_t id)
    {
        if (!rootHandle) return std::nullopt;
        Impersonation impersonation;
        if (auto status = impersonation.begin(ordinary); !status) {
            if (error.empty()) error = status.error();
            return std::nullopt;
        }
        FILE_ID_DESCRIPTOR descriptor{};
        descriptor.dwSize = sizeof(descriptor);
        descriptor.Type = FileIdType;
        descriptor.FileId.QuadPart = static_cast<LONGLONG>(id);
        Handle file(OpenFileById(rootHandle.value, &descriptor, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT));
        BY_HANDLE_FILE_INFORMATION info{};
        if (!file || !GetFileInformationByHandle(file.value, &info) || fileId(info) != id) return std::nullopt;
        std::wstring full(32768, L'\0');
        DWORD length = GetFinalPathNameByHandleW(file.value, full.data(), static_cast<DWORD>(full.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        const std::wstring_view prefix = L"\\\\?\\";
        if (!length || length >= full.size() || !std::wstring_view(full).starts_with(prefix)) return std::nullopt;
        full.resize(length);
        SeekResolved resolved{ {}, (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 };
        std::vector<std::wstring> names;
        if (!resolved.directory && info.nNumberOfLinks > 1) {
            // Every hard-link name, each relative to the volume ("\dir\name").
            std::wstring link(32768, L'\0');
            DWORD size = static_cast<DWORD>(link.size());
            HANDLE find = FindFirstFileNameW(full.c_str(), 0, &size, link.data());
            if (find != INVALID_HANDLE_VALUE) {
                do {
                    names.push_back(utf8ToUtf16(root.substr(0, 2)) + std::wstring(link.c_str()));
                    size = static_cast<DWORD>(link.size());
                } while (FindNextFileNameW(find, &size, link.data()));
                FindClose(find);
            }
        }
        if (names.empty()) names.push_back(full.substr(prefix.size()));
        for (const auto& wide : names) {
            auto path = utf8Path(wide);
            if (path && absolutePath(*path) && !ownedPath(*path, database) && visible(*path)) resolved.paths.push_back(std::move(*path));
        }
        if (resolved.paths.empty()) return std::nullopt;
        return resolved;
    }

    std::vector<SeekName> walk(std::string_view directory)
    {
        std::vector<SeekName> names;
        // With the trailing backslash: "C:" alone names the volume, "C:\" its root directory.
        Handle top(CreateFileW(nativePath(std::string(directory) + "\\").c_str(), FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        if (!top || !GetFileInformationByHandle(top.value, &info)) return names; // gone since it was resolved
        struct Pending {
            std::uint64_t id;
            std::string path; // with a trailing backslash
        };
        std::vector<Pending> pending{ { fileId(info), std::string(directory) + "\\" } };
        while (!pending.empty()) {
            Pending item = std::move(pending.back());
            pending.pop_back();
            auto listing = listDirectory(item.path, item.id, ordinary);
            if (!listing) {
                if (error.empty()) error = listing.error();
                return names;
            }
            unsupported += listing->unsupported;
            if (listing->blocked) {
                ++unlistable;
                continue;
            }
            for (const Child& child : listing->children) {
                std::string path = item.path + child.name;
                if (ownedPath(path, database)) continue;
                names.push_back({ path, child.id });
                if ((child.attributes & FILE_ATTRIBUTE_DIRECTORY) && !(child.attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                    pending.push_back({ child.id, path + "\\" });
            }
        }
        return names;
    }
};

std::expected<std::vector<std::string>, std::string> findVolumes(const Options& options, Sink err)
{
    std::vector<std::string> roots;
    bool automatic = options.operands.empty();
    DWORD drives = GetLogicalDrives();
    if (!drives) return std::unexpected(winError("enumerate local drives"));
    for (unsigned letter = 0; letter < 26; ++letter) {
        std::string root = std::string(1, static_cast<char>('A' + letter)) + ":\\";
        if (automatic) {
            if (!(drives & (1u << letter)) || GetDriveTypeW(utf8ToUtf16(root).c_str()) != DRIVE_FIXED) continue;
        } else if (std::find(options.operands.begin(), options.operands.end(), root.substr(0, 2)) == options.operands.end())
            continue;
        wchar_t fileSystem[64]{};
        if (!GetVolumeInformationW(utf8ToUtf16(root).c_str(), nullptr, 0, nullptr, nullptr, nullptr, fileSystem, 64))
            return std::unexpected(winError("read volume information on " + root));
        if (std::wstring_view(fileSystem) != L"NTFS") {
            if (!automatic) return std::unexpected(root + " is not NTFS");
            say(err, "forge seek: excluding non-NTFS drive " + root + "\n");
            continue;
        }
        if (GetDriveTypeW(utf8ToUtf16(root).c_str()) == DRIVE_REMOTE)
            return std::unexpected("network drives are not supported: " + root);
        roots.push_back(root);
    }
    if (roots.empty()) return std::unexpected("no supported local NTFS drives selected");
    return roots;
}

std::uint64_t nowSeconds()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

// The result of bringing a snapshot up to date: the overlay to search with, how many file IDs the
// journal reported, and why an existing overlay was set aside, if it was.
struct CaughtUp {
    std::string overlay;
    std::size_t touched = 0;
    std::string discarded;
    // Not empty: why no catch-up was possible. The journal no longer holds the snapshot's position,
    // or is another journal; only a new snapshot helps, and overlay is then empty.
    std::string unreachable;
};

// Reads each of the snapshot's volumes' journals from where snapshot and overlay stand, and applies
// what they report. base: the snapshot. overlay: the bytes saved by the last catch-up, or empty.
// ordinary: the token to see files as. database: the snapshot's full path, whose own files are never
// names. An overlay that does not belong to this snapshot (the snapshot was rebuilt since) is set
// aside and the catch-up starts from the snapshot's own checkpoints.
std::expected<CaughtUp, std::string> catchUpSnapshot(std::string_view base, std::string overlay, HANDLE ordinary, const std::string& database)
{
    auto layout = validateIndex(base);
    if (!layout) return std::unexpected(layout.error());
    CaughtUp result;
    std::vector<SeekVolume> held = volumesOf(base, *layout);
    if (!overlay.empty()) {
        auto parts = validateOverlay(base, *layout, overlay);
        if (parts) held = volumesOf(parts->added, *validateIndex(parts->added));
        else {
            result.discarded = parts.error();
            overlay.clear();
        }
    }
    std::vector<SeekVolumeChanges> changes;
    std::vector<std::unique_ptr<VolumeFiles>> files;
    bool advanced = false;
    for (const auto& volume : held) {
        auto read = journalChanges(volume);
        if (!read) return std::unexpected(read.error());
        if (!*read) {
            result.unreachable = std::string("the snapshot is older than the NTFS journal on ") + volume.drive +
                                 ": still holds, or that journal was replaced";
            return result;
        }
        SeekVolumeChanges& reported = **read;
        advanced = advanced || reported.reached.checkpoint != volume.checkpoint;
        result.touched += reported.changes.size();
        changes.push_back(std::move(reported));
        files.push_back(std::make_unique<VolumeFiles>(volume.drive, ordinary, database));
    }
    if (!advanced) {
        result.overlay = std::move(overlay);
        return result;
    }
    auto onDrive = [&](char drive) -> VolumeFiles* {
        for (std::size_t i = 0; i < held.size(); ++i)
            if (driveBit(held[i].drive) == driveBit(drive)) return files[i].get();
        return nullptr;
    };
    auto next = advanceSeekOverlay(
        base, overlay, changes,
        [&](char drive, std::uint64_t id) -> std::optional<SeekResolved> {
            VolumeFiles* volume = onDrive(drive);
            return volume ? volume->resolve(id) : std::nullopt;
        },
        [&](std::string_view directory) {
            VolumeFiles* volume = directory.empty() ? nullptr : onDrive(directory[0]);
            return volume ? volume->walk(directory) : std::vector<SeekName>{};
        },
        nowSeconds());
    for (const auto& volume : files)
        if (!volume->error.empty()) return std::unexpected(volume->error);
    if (!next) return std::unexpected(next.error());
    result.overlay = std::move(*next);
    return result;
}

// A snapshot made by walking as an ordinary user, with no elevation and no MFT read (a walk of all of
// C: took 20 to 81 s on the dev machine, seek freshness design §2). directories: what to walk, each
// "C:" for a whole volume or a directory path without a trailing backslash. ordinary: the token to
// see files as. database: the snapshot's full path, whose own files are never names. err: progress.
// Each volume's journal position is taken before its first walk, so a change made during a walk is
// at a later position and the next catch-up replays it.
std::expected<std::string, std::string> walkSnapshot(std::span<const std::string> directories, HANDLE ordinary, const std::string& database,
                                                     Sink err)
{
    std::vector<SeekVolume> volumes;
    std::vector<SeekName> names;
    for (const auto& directory : directories) {
        if (directory.size() < 2)
            return std::unexpected("cannot list " + directory + ": expected a drive such as C: or a path on one");
        auto bit = driveBit(directory[0]);
        if (!bit || directory[1] != ':')
            return std::unexpected("cannot list " + directory + ": expected a drive such as C: or a path on one");
        char drive = static_cast<char>('A' + *bit);
        if (std::none_of(volumes.begin(), volumes.end(), [&](const SeekVolume& volume) { return volume.drive == drive; })) {
            auto journal = openJournal(drive);
            if (!journal) return std::unexpected(journal.error());
            volumes.push_back({ drive, journal->data.UsnJournalID, journal->data.NextUsn });
        }
        say(err, "forge seek: listing " + directory + " as an ordinary user\n");
        VolumeFiles files(drive, ordinary, database);
        auto listed = files.walk(directory);
        if (!files.error.empty()) return std::unexpected(files.error);
        say(err, "forge seek: " + directory + ": " + std::to_string(listed.size()) + " names; " + std::to_string(files.unlistable) +
                     " inaccessible/vanished directories or reparse points not entered and " + std::to_string(files.unsupported) +
                     " non-UTF-8/control-character entries or subtrees excluded\n");
        append(names, std::move(listed));
    }
    say(err, "forge seek: building snapshot of " + std::to_string(names.size()) + " names\n");
    return makeSeekIndex(names, volumes, nowSeconds());
}

// Replaces the snapshot at path with what rebuild returns, under the indexer lock, creating the
// default cache directory if it is missing, and removes the overlay that belonged to the old
// snapshot. identity: whose files, and whose private ACL the snapshot gets. rebuild: given the
// token to see files as, the new snapshot's bytes.
std::expected<void, std::string> replaceSnapshot(const Options& options, const std::string& path, const Identity& identity,
                                                 const std::function<std::expected<std::string, std::string>(HANDLE)>& rebuild)
{
    PrivateSecurity security;
    if (auto secured = security.initialize(identity.sid); !secured) return std::unexpected(secured.error());
    if (auto prepared = databasePath(options, &security); !prepared) return std::unexpected(prepared.error());
    auto lock = lockDatabase(path, security);
    if (!lock) return std::unexpected(lock.error());
    auto snapshot = rebuild(identity.ordinary.value);
    if (!snapshot) return std::unexpected(snapshot.error());
    if (auto written = publish(path, *snapshot, security); !written) return std::unexpected(written.error());
    if (!DeleteFileW(nativePath(path + ".overlay").c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
        return std::unexpected(winError("remove the old snapshot's overlay"));
    return {};
}

// Answers one query from the snapshot at path. identify: whom to see files as while bringing the
// snapshot up to date or building one; it is not asked for --as-indexed. rebuild: makes a new
// snapshot (see replaceSnapshot) when there is none to search, it cannot be read, or the journal no
// longer reaches it.
int querySnapshot(const Options& options, const std::string& path, const std::function<std::expected<Identity, std::string>()>& identify,
                  const std::function<std::expected<std::string, std::string>(HANDLE)>& rebuild, Sink out, Sink err)
{
    const std::string overlayPath = path + ".overlay";
    std::optional<MappedFile> mapping;
    // Maps the snapshot and checks it is one, or says why it cannot be searched.
    auto open = [&]() -> std::expected<void, std::string> {
        mapping.reset();
        auto mapped = mapFile(utf16ToUtf8(nativePath(path)));
        if (!mapped) return std::unexpected(mapped.error() + "; build the snapshot with --index");
        if (auto valid = validateIndex(mapped->bytes()); !valid) return std::unexpected(valid.error());
        mapping.emplace(std::move(*mapped));
        return {};
    };
    auto opened = open();
    std::string overlay;
    std::string state = "as indexed, not brought up to date";
    if (options.asIndexed) {
        if (!opened) {
            say(err, "forge seek: " + opened.error() + "\n");
            return 2;
        }
    } else {
        auto identity = identify();
        if (!identity) {
            // With nobody to see files as, nothing can be listed. A snapshot that can be read can
            // still be searched as it stands; one that cannot is reported as that.
            say(err, "forge seek: " + (opened ? "cannot bring the snapshot up to date: " + identity.error() +
                                                    " (--as-indexed searches it as it stands)"
                                              : opened.error()) + "\n");
            return 2;
        }
        // Why a new snapshot is needed, if one is: nothing to search, or nothing the journal reaches.
        std::string rebuildFor = opened ? std::string() : opened.error();
        if (opened) {
            // Bring it up to date from the NTFS journal. The changes go into an overlay beside the
            // snapshot, so the next query reads the journal only from where this one stopped.
            std::string saved;
            if (GetFileAttributesW(nativePath(overlayPath).c_str()) != INVALID_FILE_ATTRIBUTES) {
                auto read = readFile(overlayPath);
                if (!read) {
                    say(err, "forge seek: " + read.error() + "\n");
                    return 2;
                }
                saved = std::move(*read);
            }
            auto caught = catchUpSnapshot(mapping->bytes(), saved, identity->ordinary.value, path);
            if (!caught) {
                say(err, "forge seek: cannot bring the snapshot up to date: " + caught.error() +
                             " (--as-indexed searches it as it stands)\n");
                return 2;
            }
            if (!caught->unreachable.empty()) rebuildFor = caught->unreachable;
            else {
                if (!caught->discarded.empty())
                    say(err, "forge seek: starting again from the snapshot; saved changes set aside: " + caught->discarded + "\n");
                overlay = std::move(caught->overlay);
                if (overlay != saved) {
                    PrivateSecurity security;
                    auto secured = security.initialize(identity->sid);
                    auto written = secured ? publish(overlayPath, overlay, security) : secured;
                    // The results below are still right; only the next query repeats this one's catch-up.
                    if (!written) say(err, "forge seek: could not save the changes for the next query: " + written.error() + "\n");
                }
                state = "brought up to date, " + std::to_string(caught->touched) + " file IDs changed since the last query";
            }
        }
        if (!rebuildFor.empty()) {
            // Slow once and correct, instead of an answer from names that may be days old.
            say(err, "forge seek: " + rebuildFor + "; building a new snapshot by listing the files, which can take a minute\n");
            mapping.reset();
            auto replaced = replaceSnapshot(options, path, *identity, rebuild);
            if (replaced) replaced = open();
            if (!replaced) {
                say(err, "forge seek: " + replaced.error() + "\n");
                return 2;
            }
            state = "built just now";
        }
    }
    auto matches = searchSeekIndex(mapping->bytes(), options.operands[0], options.limit, options.workers, overlay);
    if (!matches) {
        say(err, "forge seek: " + matches.error() + "\n");
        return 2;
    }
    auto timestamp = number(mapping->bytes(), 8);
    auto now = nowSeconds();
    say(err, "forge seek: snapshot " + std::to_string(timestamp) + " (" +
                 (timestamp <= now ? std::to_string(now - timestamp) + " seconds old" : "timestamp is in the future") +
                 "), " + std::to_string(number(mapping->bytes(), 16)) + " names, " + state + "; " +
                 std::to_string(matches->size()) + " matches (up to limit).\n");
    for (const auto& match : *matches) say(out, match + "\n");
    return matches->empty() ? 1 : 0;
}

#endif
} // namespace

int seekCommand(std::span<const std::string_view> args, Sink out, Sink err)
try {
    for (auto arg : args) {
        if (arg == "--") break;
        if (arg == "--help" || arg == "-h") {
            sayHelp(out, seekHelp);
            return 0;
        }
    }
#ifndef _WIN32
    (void)args;
    say(err, "forge seek: only Windows is supported\n");
    return 2;
#else
    auto options = parseOptions(args);
    if (!options) {
        say(err, "forge seek: " + options.error() + "\n");
        return 2;
    }
    auto elevated = []() -> std::expected<bool, std::string> {
        Handle process;
        TOKEN_ELEVATION elevation{};
        DWORD needed = 0;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &process.value) ||
            !GetTokenInformation(process.value, TokenElevation, &elevation, sizeof(elevation), &needed))
            return std::unexpected(winError("query elevation"));
        return elevation.TokenIsElevated != 0;
    };
    auto isElevated = elevated();
    if (!isElevated) {
        say(err, "forge seek: " + isElevated.error() + "\n");
        return 2;
    }
    auto path = databasePath(*options, nullptr);
    if (!path) {
        say(err, "forge seek: " + path.error() + "\n");
        return 2;
    }
    // Files are seen as the ordinary user sees them. An elevated terminal sees more, so there the
    // desktop shell's unelevated token is used, as the elevated --index does, and without one
    // nothing is listed rather than listed with administrative visibility; otherwise this
    // process's own token.
    auto identify = [&] { return Identity::get(*isElevated); };
    // A new snapshot by walking whole volumes: the drives named with --index, else the ones the
    // current snapshot covers, else every fixed NTFS drive.
    auto rebuild = [&](HANDLE ordinary) -> std::expected<std::string, std::string> {
        Options drives = *options;
        if (!options->index) {
            drives.operands.clear();
            if (auto current = mapFile(utf16ToUtf8(nativePath(*path))))
                if (auto layout = validateIndex(current->bytes()))
                    for (const auto& volume : volumesOf(current->bytes(), *layout)) drives.operands.push_back(std::string(1, volume.drive) + ":");
        }
        auto roots = findVolumes(drives, err);
        if (!roots) return std::unexpected(roots.error());
        std::vector<std::string> directories;
        for (const auto& root : *roots) directories.push_back(root.substr(0, 2));
        if (directories.empty()) return std::unexpected("no NTFS drives to list");
        return walkSnapshot(directories, ordinary, *path, err);
    };
    if (options->index) {
        auto identity = identify();
        auto replaced = identity ? replaceSnapshot(*options, *path, *identity, rebuild) : std::expected<void, std::string>(std::unexpected(identity.error()));
        if (!replaced) {
            say(err, "forge seek: " + replaced.error() + "\n");
            return 2;
        }
        say(err, "forge seek: snapshot published: " + *path + "\n");
        return 0;
    }
    return querySnapshot(*options, *path, identify, rebuild, out, err);
#endif
} catch (const std::system_error& error) {
    say(err, "forge seek: cannot start native workers: " + std::string(error.what()) + "\n");
    return 2;
} catch (const std::bad_alloc&) {
    say(err, "forge seek: insufficient memory for the index or search\n");
    return 2;
}

#if defined(FORGE_TESTS) && defined(_WIN32)
namespace {
// A Sink's write function that appends to the std::string behind context.
void collectText(void* context, std::string_view text)
{
    static_cast<std::string*>(context)->append(text);
}

// Catch-up against the real thing: a scratch tree on the temporary directory's volume, changed with
// ordinary file calls, and that volume's live journal. The names below the tree after catching up
// must be the ones written out here by hand, and the ones a fresh walk of the tree lists.
int seekCatchUpTests(Sink err)
{
    int failures = 0;
    auto expect = [&](bool ok, std::string_view message) {
        if (!ok) {
            ++failures;
            say(err, "seek catch-up test failed: " + std::string(message) + "\n");
        }
    };
    auto identity = Identity::get(false);
    wchar_t temporary[MAX_PATH]{};
    DWORD length = GetTempPathW(MAX_PATH, temporary);
    expect(identity.has_value() && length && length < MAX_PATH, "identity and temporary directory available");
    if (!identity || !length || length >= MAX_PATH) return failures;
    // The long form, as the journal's lookups report it: a short 8.3 name here would never match.
    std::wstring longForm(32768, L'\0');
    DWORD longLength = GetLongPathNameW(temporary, longForm.data(), static_cast<DWORD>(longForm.size()));
    expect(longLength && longLength < longForm.size(), "temporary directory has a long path");
    if (!longLength || longLength >= longForm.size()) return failures;
    longForm.resize(longLength);
    std::string tree = utf16ToUtf8(longForm) + "forge-seek-catchup-" + std::to_string(GetCurrentProcessId());
    std::string root = tree + "\\";
    std::string database = root + "index.bin";
    auto directory = [&](const std::string& name) { return CreateDirectoryW(nativePath(root + name).c_str(), nullptr) != 0; };
    auto file = [&](const std::string& name) {
        Handle created(CreateFileW(nativePath(root + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        return static_cast<bool>(created);
    };
    auto move = [&](const std::string& from, const std::string& to) {
        return MoveFileW(nativePath(root + from).c_str(), nativePath(root + to).c_str()) != 0;
    };
    // What a fresh walk of the tree lists, sorted, with paths relative to it.
    auto listed = [&](std::vector<SeekName>* withIds = nullptr) {
        VolumeFiles fresh(root[0], identity->ordinary.value, database);
        auto names = fresh.walk(tree);
        std::sort(names.begin(), names.end(), [](const SeekName& a, const SeekName& b) { return a.path < b.path; });
        if (withIds) *withIds = names;
        std::vector<std::string> relative;
        for (const auto& name : names) relative.push_back(name.path.substr(root.size()));
        return relative;
    };
    // The same from a snapshot and overlay, keeping only what is below the tree: the journal reports
    // the whole volume, and other programs' files change while the test runs.
    auto held = [&](std::string_view snapshot, std::string_view overlay) {
        std::vector<std::string> relative;
        auto read = readSeekIndex(snapshot, overlay);
        if (!read) return relative;
        for (const auto& name : read->names)
            if (name.path.starts_with(root)) relative.push_back(name.path.substr(root.size()));
        return relative;
    };

    expect(CreateDirectoryW(nativePath(tree).c_str(), nullptr) != 0, "scratch tree created");
    // Puts the unlistable directory's permissions back, then removes everything, deepest first.
    auto removeTree = [&] {
        PSECURITY_DESCRIPTOR allowed = nullptr;
        std::string allowSddl = "O:" + identity->sid + "D:P(A;;FA;;;" + identity->sid + ")";
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(utf8ToUtf16(allowSddl).c_str(), SDDL_REVISION_1, &allowed, nullptr)) {
            SetFileSecurityW(nativePath(root + "secret").c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, allowed);
            LocalFree(allowed);
        }
        for (auto name : { "index.bin", "index.bin.overlay", "index.bin.lock" }) DeleteFileW(nativePath(root + name).c_str());
        std::vector<SeekName> remaining;
        listed(&remaining);
        for (auto name = remaining.rbegin(); name != remaining.rend(); ++name)
            if (!DeleteFileW(nativePath(name->path).c_str())) RemoveDirectoryW(nativePath(name->path).c_str());
        return RemoveDirectoryW(nativePath(tree).c_str()) != 0;
    };
    // An early return below must not leave the tree in the temporary directory.
    struct Removal {
        std::function<bool()> remove;
        bool done = false;
        ~Removal()
        {
            if (!done) remove();
        }
    } removal{ removeTree };
    expect(directory("work") && file("work\\a.txt") && file("work\\b.txt") && directory("work\\sub") && file("work\\sub\\deep.txt") &&
               directory("other") && file("other\\c.txt") && directory("secret") && file("secret\\hidden.txt"),
           "scratch files created");
    std::vector<SeekName> before;
    expect(listed(&before) == std::vector<std::string>({ "other", "other\\c.txt", "secret", "secret\\hidden.txt", "work", "work\\a.txt",
                                                         "work\\b.txt", "work\\sub", "work\\sub\\deep.txt" }),
           "fresh walk lists the scratch tree");
    auto journal = openJournal(root[0]);
    expect(journal.has_value(), "the temporary directory's volume has an NTFS journal an ordinary user can read");
    if (!journal) {
        say(err, journal.error() + "\n");
        return failures;
    }
    const SeekVolume start{ root[0], journal->data.UsnJournalID, journal->data.NextUsn };
    auto snapshot = makeSeekIndex(before, std::vector<SeekVolume>{ start }, 1);
    expect(snapshot.has_value(), "snapshot of the scratch tree");
    if (!snapshot) return failures;

    // One of each kind of change, with only ordinary file calls.
    PSECURITY_DESCRIPTOR denied = nullptr;
    std::string denySddl = "O:" + identity->sid + "D:P(D;;0x1;;;" + identity->sid + ")(A;;FA;;;" + identity->sid + ")";
    bool deniedReady = ConvertStringSecurityDescriptorToSecurityDescriptorW(utf8ToUtf16(denySddl).c_str(), SDDL_REVISION_1, &denied, nullptr) != 0;
    expect(file("work\\new.txt") && move("work\\a.txt", "other\\z.txt") && DeleteFileW(nativePath(root + "work\\b.txt").c_str()) != 0 &&
               CreateHardLinkW(nativePath(root + "work\\alias.txt").c_str(), nativePath(root + "other\\c.txt").c_str(), nullptr) != 0 &&
               move("work\\sub", "other\\sub") && directory("made") && file("made\\one.txt") && file("index.bin") &&
               file("index.bin.overlay") && file("secret\\later.txt") && deniedReady &&
               SetFileSecurityW(nativePath(root + "secret").c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, denied) != 0,
           "scratch changes made");
    if (denied) LocalFree(denied);
    const std::vector<std::string> after{ "made",        "made\\one.txt", "other",          "other\\c.txt", "other\\sub", "other\\sub\\deep.txt",
                                          "other\\z.txt", "secret",        "work",           "work\\alias.txt", "work\\new.txt" };
    expect(listed() == after, "fresh walk lists the changed tree: seek's own files and the unlistable directory's contents left out");

    auto first = catchUpSnapshot(*snapshot, {}, identity->ordinary.value, database);
    expect(first.has_value(), "catch-up from the live journal");
    if (!first) say(err, first.error() + "\n");
    else {
        expect(first->touched >= 9, "the journal reported the scratch changes");
        expect(held(*snapshot, first->overlay) == after, "caught-up names below the tree are the changed tree's");
        expect(held(*snapshot, {}).size() == 9, "the snapshot itself still holds the old names");
        auto found = searchSeekIndex(*snapshot, "deep.txt", 10000, 2, first->overlay);
        expect(found && std::count(found->begin(), found->end(), root + "other\\sub\\deep.txt") == 1 &&
                   std::count(found->begin(), found->end(), root + "work\\sub\\deep.txt") == 0,
               "search finds a file under its moved directory and not where it was");

        // The next catch-up starts from the first one's overlay and reads only what came after.
        // secret has been unlistable since the first catch-up, so the file made in it now has no
        // permission change beside it: only the check of the directories above keeps it out.
        expect(DeleteFileW(nativePath(root + "other\\z.txt").c_str()) != 0 && move("made", "kept") && file("secret\\after.txt"),
               "second scratch changes made");
        auto second = catchUpSnapshot(*snapshot, first->overlay, identity->ordinary.value, database);
        expect(second.has_value(), "second catch-up, from the overlay");
        if (second) {
            const std::vector<std::string> later{ "kept",   "kept\\one.txt", "other", "other\\c.txt",    "other\\sub",
                                                  "other\\sub\\deep.txt", "secret", "work",  "work\\alias.txt", "work\\new.txt" };
            expect(held(*snapshot, second->overlay) == later && listed() == later, "second catch-up agrees with a fresh walk");
            auto idle = catchUpSnapshot(*snapshot, second->overlay, identity->ordinary.value, database);
            expect(idle && held(*snapshot, idle->overlay) == later, "a catch-up with nothing new below the tree changes nothing there");
        }
        // An overlay for some other snapshot is set aside, and the catch-up starts from the snapshot.
        auto other = makeSeekIndex(before, std::vector<SeekVolume>{ start }, 2);
        auto restarted = other ? catchUpSnapshot(*other, first->overlay, identity->ordinary.value, database)
                               : std::expected<CaughtUp, std::string>(std::unexpected("no snapshot"));
        expect(restarted && !restarted->discarded.empty() && !held(*other, restarted->overlay).empty(), "foreign overlay set aside, not applied");

        // The command itself, with the snapshot where --database points: the first query brings it up
        // to date and saves the changes; the second starts from what the first saved.
        PrivateSecurity security;
        bool published = security.initialize(identity->sid).has_value() && publish(database, *snapshot, security).has_value();
        expect(published, "snapshot published for the command");
        auto query = [&](std::string_view text) {
            std::string out, errors;
            // The query as the command runs it, seeing files as the test does. The command's own choice
            // of whom to see as is not exercised here: on a host that is elevated with an elevated
            // desktop shell, as CI's is, it refuses, which the command-line test covers.
            Options options;
            options.database = database;
            options.limit = 10000;
            options.operands = { std::string(text) };
            int code = querySnapshot(
                options, database, [] { return Identity::get(false); },
                [](HANDLE) -> std::expected<std::string, std::string> { return std::unexpected("this snapshot needs no rebuild"); },
                Sink{ &out, collectText }, Sink{ &errors, collectText });
            if (code == 2) say(err, errors);
            return std::pair<int, std::string>{ code, "\n" + out };
        };
        if (published) {
            auto [code, out] = query("new.txt");
            expect(code == 0 && out.find("\n" + root + "work\\new.txt\n") != out.npos, "the command finds a file made after the snapshot");
            WIN32_FILE_ATTRIBUTE_DATA saved{};
            expect(GetFileAttributesExW(nativePath(database + ".overlay").c_str(), GetFileExInfoStandard, &saved) && saved.nFileSizeLow > 0,
                   "the command saved the changes beside the snapshot");
            expect(DeleteFileW(nativePath(root + "work\\new.txt").c_str()) != 0, "third scratch change made");
            auto [again, later] = query("new.txt");
            expect(again != 2 && later.find(root + "work\\new.txt") == later.npos, "the next query no longer finds it once deleted");
            auto [moved, where] = query("deep.txt");
            expect(moved == 0 && where.find("\n" + root + "other\\sub\\deep.txt\n") != where.npos, "and still finds what the first query learned");
        }
    }

    // A checkpoint the journal cannot continue from is refused by name, not answered from stale names.
    for (const SeekVolume& lost : { SeekVolume{ start.drive, start.journal + 1, start.checkpoint },
                                    SeekVolume{ start.drive, start.journal, journal->data.NextUsn + (1ll << 40) },
                                    SeekVolume{ start.drive, start.journal, journal->data.FirstUsn - 1 } }) {
        if (lost.checkpoint < 0) continue; // a journal whose first record is at 0 has nothing before it
        auto unrepairable = makeSeekIndex(before, std::vector<SeekVolume>{ lost }, 1);
        auto refused = unrepairable ? catchUpSnapshot(*unrepairable, {}, identity->ordinary.value, database)
                                    : std::expected<CaughtUp, std::string>(std::unexpected("no snapshot"));
        expect(refused && !refused->unreachable.empty() && refused->overlay.empty(), "journal that cannot continue is reported as that");
    }

    // A snapshot made by walking holds what a fresh walk lists, at a journal position taken before
    // the walk began: a file made afterwards is then found by catching up from it.
    std::string progress;
    const std::vector<std::string> onlyTree{ tree };
    auto walked = walkSnapshot(onlyTree, identity->ordinary.value, database, Sink{ &progress, collectText });
    expect(walked.has_value(), "snapshot by walking");
    if (walked) {
        auto read = readSeekIndex(*walked);
        expect(read && held(*walked, {}) == listed() && read->names.size() == listed().size(), "a walked snapshot holds a fresh walk's names");
        auto now = openJournal(root[0]);
        expect(read && now && read->volumes.size() == 1 && read->volumes[0].drive == start.drive && read->volumes[0].journal == start.journal &&
                   read->volumes[0].checkpoint >= start.checkpoint && read->volumes[0].checkpoint <= now->data.NextUsn,
               "its checkpoint is a position on the volume's journal");
        expect(progress.find("listing") != progress.npos, "walking says what it is doing");
        expect(file("after-walk.txt"), "file made after the walk");
        auto caught = catchUpSnapshot(*walked, {}, identity->ordinary.value, database);
        expect(caught && caught->unreachable.empty() && held(*walked, caught->overlay) == listed(), "catch-up from a walked snapshot");
    }

    // The query when there is no snapshot to search: none at all, one that cannot be read, one the
    // journal cannot continue from. Each is rebuilt and then answered; --as-indexed never rebuilds.
    // The rebuild handed in here walks only the tree, where the command's walks whole volumes.
    PrivateSecurity security;
    expect(security.initialize(identity->sid).has_value(), "private ACL for the snapshot");
    unsigned rebuilds = 0;
    auto ask = [&](std::string_view text, bool asIndexed) {
        Options options;
        options.database = database;
        options.limit = 10000;
        options.asIndexed = asIndexed;
        options.operands = { std::string(text) };
        std::string out, errors;
        int code = querySnapshot(
            options, database, [] { return Identity::get(false); },
            [&](HANDLE ordinary) {
                ++rebuilds;
                return walkSnapshot(onlyTree, ordinary, database, Sink{ &errors, collectText });
            },
            Sink{ &out, collectText }, Sink{ &errors, collectText });
        return std::tuple<int, std::string, std::string>{ code, "\n" + out, errors };
    };
    const std::string deep = "\n" + root + "other\\sub\\deep.txt\n";
    auto overlayExists = [&] { return GetFileAttributesW(nativePath(database + ".overlay").c_str()) != INVALID_FILE_ATTRIBUTES; };
    for (auto name : { "index.bin", "index.bin.overlay" }) DeleteFileW(nativePath(root + name).c_str());
    {
        auto [code, out, errors] = ask("deep.txt", true);
        expect(code == 2 && rebuilds == 0 && errors.find("--index") != errors.npos, "no snapshot, as indexed: refused, nothing built");
    }
    {
        auto [code, out, errors] = ask("deep.txt", false);
        auto built = mapFile(utf16ToUtf8(nativePath(database)));
        expect(code == 0 && rebuilds == 1 && out.find(deep) != out.npos && built && readSeekIndex(built->bytes()), "no snapshot: built, then answered");
        expect(errors.find("building a new snapshot") != errors.npos, "the query says it is building one");
    }
    {
        auto [code, out, errors] = ask("deep.txt", false);
        expect(code == 0 && rebuilds == 1 && out.find(deep) != out.npos, "the next query uses the snapshot just built");
    }
    expect(publish(database, "not a snapshot", security).has_value(), "unreadable snapshot written");
    {
        auto [code, out, errors] = ask("deep.txt", true);
        expect(code == 2 && rebuilds == 1 && errors.find("invalid seek snapshot") != errors.npos, "unreadable, as indexed: refused, nothing built");
    }
    {
        auto [code, out, errors] = ask("deep.txt", false);
        expect(code == 0 && rebuilds == 2 && out.find(deep) != out.npos, "unreadable snapshot: rebuilt, then answered");
    }
    std::vector<SeekName> current;
    listed(&current);
    auto elsewhere = makeSeekIndex(current, std::vector<SeekVolume>{ { start.drive, start.journal + 1, start.checkpoint } }, 1);
    expect(elsewhere && publish(database, *elsewhere, security).has_value() && publish(database + ".overlay", "left over", security).has_value(),
           "snapshot on a journal that is gone, with an overlay left beside it");
    {
        auto [code, out, errors] = ask("deep.txt", true);
        expect(code == 0 && rebuilds == 2 && out.find(deep) != out.npos, "unreachable journal, as indexed: searched as it stands");
    }
    {
        auto [code, out, errors] = ask("deep.txt", false);
        expect(code == 0 && rebuilds == 3 && out.find(deep) != out.npos && errors.find("journal") != errors.npos,
               "unreachable journal: rebuilt, then answered, and the reason given");
        expect(!overlayExists(), "the old snapshot's overlay does not outlive it");
    }

    removal.done = true;
    expect(removeTree(), "scratch tree removed");
    return failures;
}
} // namespace

int seekNativeTests(Sink err)
{
    int failures = 0;
    auto expect = [&](bool ok, std::string_view message) {
        if (!ok) {
            ++failures;
            say(err, "seek test failed: " + std::string(message) + "\n");
        }
    };
    std::string usn(80, '\0');
    putNumber(usn, 0, 77);
    putNumber(usn, 8, 72, 4);
    putNumber(usn, 12, 2, 2);
    putNumber(usn, 16, 123);
    putNumber(usn, 24, 456);
    putNumber(usn, 48, USN_REASON_FILE_CREATE, 4);
    putNumber(usn, 64, 8, 2);
    putNumber(usn, 66, 60, 2);
    std::memcpy(usn.data() + 68, L"file", 8);
    auto parsed = parseUsn(usn);
    expect(parsed && parsed->size() == 1 && (*parsed)[0].id == 123 && (*parsed)[0].reason == USN_REASON_FILE_CREATE, "USN V2 decoding");
    expect(!parseUsn(std::string_view(usn).substr(0, 7)), "truncated USN header");
    expect(!parseUsn(std::string_view(usn).substr(0, 79)), "truncated USN record");
    std::string bad = usn;
    putNumber(bad, 12, 3, 2);
    expect(!parseUsn(bad), "unsupported USN version");
    bad = usn;
    putNumber(bad, 64, 65534, 2);
    expect(!parseUsn(bad), "USN name outside record");
    bad = usn;
    putNumber(bad, 8, 0, 4);
    expect(!parseUsn(bad), "zero-length USN record");
    // What the unprivileged read returns: no name at all, its length and offset both zero.
    bad = usn;
    putNumber(bad, 64, 0, 2);
    putNumber(bad, 66, 0, 2);
    auto nameless = parseUsn(bad);
    expect(nameless && nameless->size() == 1 && nameless->front().id == 123, "USN record without a name");

    constexpr std::size_t offset = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
    std::string directoryBytes(offset + 8, '\0');
    putNumber(directoryBytes, offsetof(FILE_ID_BOTH_DIR_INFO, FileId), 789);
    putNumber(directoryBytes, offsetof(FILE_ID_BOTH_DIR_INFO, FileNameLength), 8, 4);
    std::memcpy(directoryBytes.data() + offset, L"name", 8);
    auto children = parseDirectory(directoryBytes);
    expect(children && children->size() == 1 && children->front().id == 789 && children->front().name == "name",
           "directory entry decoding");
    putNumber(directoryBytes, 0, 8, 4);
    expect(!parseDirectory(directoryBytes), "directory offset bounds");
    putNumber(directoryBytes, 0, 0, 4);
    putNumber(directoryBytes, offsetof(FILE_ID_BOTH_DIR_INFO, FileNameLength), 9, 4);
    expect(!parseDirectory(directoryBytes), "directory UTF-16 length bounds");
    putNumber(directoryBytes, offsetof(FILE_ID_BOTH_DIR_INFO, FileNameLength), 2, 4);
    putNumber(directoryBytes, offset, 0xd800, 2);
    std::size_t unsupported = 0;
    auto excluded = parseDirectory(directoryBytes, &unsupported);
    expect(excluded && excluded->empty() && unsupported == 1, "unrepresentable directory names are excluded and counted");
    expect(!parseDirectory(directoryBytes), "unrepresentable names cannot silently disappear without a counter");

    // A position on journal 7, which holds positions 10 to 30.
    USN_JOURNAL_DATA_V0 journal{};
    journal.UsnJournalID = 7;
    journal.FirstUsn = 10;
    journal.LowestValidUsn = 10;
    journal.NextUsn = 30;
    expect(journalHolds(7, 20, journal), "continuous journal accepted");
    expect(!journalHolds(8, 20, journal), "another journal rejected");
    journal.FirstUsn = 21;
    expect(!journalHolds(7, 20, journal), "journal retention gap rejected");
    journal.FirstUsn = 10;
    journal.LowestValidUsn = 21;
    expect(!journalHolds(7, 20, journal), "journal lowest valid USN gap rejected");
    journal.LowestValidUsn = 10;
    journal.NextUsn = 19;
    expect(!journalHolds(7, 20, journal), "future checkpoint rejected");

    const std::string home = "C:\\cache\\index.bin";
    expect(ownedPath("C:\\cache\\index.bin", home) && ownedPath("C:\\cache\\index.bin.lock", home) &&
               ownedPath("C:\\cache\\index.bin.123.4.tmp", home) && ownedPath("C:\\cache\\index.bin.overlay", home) &&
               ownedPath("C:\\cache\\Index.BIN.overlay.9.10.tmp", home),
           "seek's own snapshot, lock, overlay and temporaries are not names");
    expect(!ownedPath("C:\\other\\index.bin", home) && !ownedPath("C:\\cache\\index.bin.notes.tmp", home) &&
               !ownedPath("C:\\cache\\index.bin.overlay.lock", home) && !ownedPath("C:\\cache\\index.bin.1.tmp", home),
           "only those: the same names elsewhere, and other files beside them, are names");

    auto identity = Identity::get(false);
    expect(identity.has_value(), "restricted fixture identity available");
    if (!identity) {
        say(err, identity.error() + "\n");
        return failures;
    }
    PrivateSecurity security;
    auto secured = security.initialize(identity->sid);
    expect(secured.has_value(), "private ACL constructed");
    if (!secured) return failures;
    wchar_t temporary[MAX_PATH]{};
    DWORD length = GetTempPathW(MAX_PATH, temporary);
    expect(length && length < MAX_PATH, "temporary directory available");
    if (!length || length >= MAX_PATH) return failures;
    static std::atomic<unsigned> testSequence{ 0 };
    std::string root = utf16ToUtf8(std::wstring_view(temporary, length)) + "forge-seek-test-" +
                       std::to_string(GetCurrentProcessId()) + "-" + std::to_string(testSequence.fetch_add(1)) + "\\";
    expect(CreateDirectoryW(nativePath(root).c_str(), &security.attributes) != 0, "fixture directory created");
    auto write = [&](const std::string& path, std::string_view bytes) {
        Handle file(CreateFileW(nativePath(path).c_str(), GENERIC_WRITE, 0, &security.attributes,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        DWORD written = 0;
        bool ok = file && WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                  written == bytes.size();
        expect(ok, "fixture file written");
    };
    write(root + "forge.cpp", "contents");
    write(root + "\xc3\x89tude.txt", "unicode");
    expect(CreateHardLinkW(nativePath(root + "alias.cpp").c_str(), nativePath(root + "forge.cpp").c_str(), nullptr) != 0,
           "hard-link fixture created");
    expect(CreateDirectoryW(nativePath(root + "child").c_str(), &security.attributes) != 0, "child directory created");
    write(root + "child\\nested.txt", "nested");
    std::string longDirectory(180, 'l');
    std::string longFile(100, 'f');
    expect(CreateDirectoryW(nativePath(root + longDirectory).c_str(), &security.attributes) != 0,
           "long-path directory created");
    write(root + longDirectory + "\\" + longFile, "long path");
    expect(CreateDirectoryW(nativePath(root + "private").c_str(), &security.attributes) != 0, "private directory created");
    write(root + "private\\secret.txt", "secret");
    PSECURITY_DESCRIPTOR denied = nullptr;
    std::string denySddl = "O:" + identity->sid + "D:P(D;;0x1;;;" + identity->sid + ")(A;;FA;;;" + identity->sid + ")";
    bool deniedReady = ConvertStringSecurityDescriptorToSecurityDescriptorW(utf8ToUtf16(denySddl).c_str(),
                                                                            SDDL_REVISION_1, &denied, nullptr) != 0;
    expect(deniedReady, "deny-list ACL constructed");
    if (deniedReady) {
        expect(SetFileSecurityW(nativePath(root + "private").c_str(),
                                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, denied) != 0,
               "deny-list ACL applied");
        LocalFree(denied);
    }
    // What a walk of the fixture lists. Changes after a walk are seekCatchUpTests' subject.
    {
        VolumeFiles files(root[0], identity->ordinary.value, root + "index.bin");
        auto names = files.walk(root.substr(0, root.size() - 1));
        expect(files.error.empty(), "fixture walked");
        if (!files.error.empty()) say(err, files.error + "\n");
        auto has = [&](std::string_view name) {
            return std::any_of(names.begin(), names.end(), [&](const SeekName& entry) { return entry.path == root + std::string(name); });
        };
        expect(has("forge.cpp") && has("alias.cpp") && has("child") && has("child\\nested.txt") && has("\xc3\x89tude.txt"),
               "walk lists hard links, Unicode names, directories and what is in them");
        expect(has(longDirectory + "\\" + longFile), "walk lists paths exceeding MAX_PATH");
        expect(has("private") && !has("private\\secret.txt") && files.unlistable == 1,
               "a directory that cannot be listed is named, counted, and not entered");
    }
    const std::vector<SeekVolume> fixtureVolume{ { static_cast<char>(std::toupper(static_cast<unsigned char>(root[0]))), 1, 0 } };
    auto first = makeSeekIndex(std::vector<SeekName>{ { root + "alias.cpp", 1 } }, fixtureVolume, 1);
    auto second = makeSeekIndex(std::vector<SeekName>{ { root + "\xc3\x89tude.txt", 2 } }, fixtureVolume, 2);
    std::string index = root + "index.bin";
    auto lock = lockDatabase(index, security);
    expect(lock.has_value(), "first indexer owns exclusive lock");
    expect(!lockDatabase(index, security), "second indexer cannot acquire lock");
    if (first && second) {
        expect(publish(index, *first, security).has_value(), "private snapshot published");
        auto before = mapFile(index);
        expect(before.has_value(), "snapshot mapped");
        expect(publish(index, *second, security).has_value(), "snapshot replaced while reader maps old version");
        auto after = mapFile(index);
        expect(before && before->bytes() == *first && after && after->bytes() == *second,
               "readers see complete old or new immutable snapshots");
        auto result = after ? searchSeekIndex(after->bytes(), "\xc3\xa9tude", 20, 4) : std::expected<std::vector<std::string>, std::string>(std::unexpected("no mapping"));
        expect(result && *result == std::vector<std::string>{ root + "\xc3\x89tude.txt" }, "real mapped Unicode query");
        Handle held(CreateFileW(nativePath(index).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        expect(held && !publish(index, *first, security), "failed replacement reported while reader denies deletion");
        expect(after && after->bytes() == *second, "failed publish preserves last snapshot");
        held.reset();
    }
    expect(SetFileSecurityW(nativePath(root + "private").c_str(),
                            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                            security.attributes.lpSecurityDescriptor) != 0,
           "restore private directory ACL");
    if (lock) lock->reset();
    for (auto name : { "forge.cpp", "alias.cpp", "\xc3\x89tude.txt", "child\\nested.txt",
                       "private\\secret.txt", "index.bin", "index.bin.lock" }) {
        if (!DeleteFileW(nativePath(root + name).c_str()))
            expect(GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND, "fixture file cleanup");
    }
    for (auto name : { "child", "private" })
        if (!RemoveDirectoryW(nativePath(root + name).c_str()))
            expect(GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND, "fixture directory cleanup");
    expect(DeleteFileW(nativePath(root + longDirectory + "\\" + longFile).c_str()) != 0, "long-path file cleanup");
    expect(RemoveDirectoryW(nativePath(root + longDirectory).c_str()) != 0, "long-path directory cleanup");
    expect(RemoveDirectoryW(nativePath(root).c_str()) != 0, "fixture root cleanup, without leftover temporary snapshots");
    return failures + seekCatchUpTests(err);
}
#endif
