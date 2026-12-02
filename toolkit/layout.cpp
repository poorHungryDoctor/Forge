// forge layout: analyze C/C++ struct and class memory layouts, compute safer field reorderings that
// shrink size by removing padding, and flag reorder hazards using pinned libclang.
#include "forge.h"

#include <clang-c/Index.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// --- CLI options & help ---

struct LayoutOptions {
    CompileTargets targets;
    std::uint64_t minSave = 1;
    std::uint64_t cacheLineBytes = 64;
    bool help = false;
    bool explicitMinSave = false;
    bool includeAll = false;
    bool allStructs = false;
    bool crossAccess = false;
    bool text = false;
};

std::string layoutHelp()
{
    return "usage: forge layout [--changed | --base <rev> | --all | <path>...]\n"
           "                    [--min-save <bytes>] [--include-all] [--all-structs]\n"
           "                    [--cross-access] [--cache-line <bytes>] [--text]\n"
           "\n"
           "Analyze C/C++ struct and class layouts with libclang " +
           std::string(clangFormatVersion) +
           " and suggest\n"
           "field reorderings that reduce padding, while flagging reorder hazards.\n"
           "\n"
           "  --changed             Select units changed from HEAD plus untracked units (default).\n"
           "  --base <rev>          Select units changed between the merge base and HEAD.\n"
           "  --all                 Select all units in compile_commands.json.\n"
           "  <path>...             Select specific source files, relative to the working directory.\n"
           "  --min-save <bytes>    Minimum bytes saved to include a struct (default: 1).\n"
           "  --include-all         Include all non-system headers (default: only files under repo root).\n"
           "  --all-structs         Report every analyzed struct, including 0 bytes saved.\n"
           "  --cross-access        Allow suggested order to cross public/protected/private sections.\n"
           "  --cache-line <bytes>  Cache-line size in bytes (default: 64; power of two, 16-512).\n"
           "  --text                Show human-readable layout tables instead of compact JSON.\n"
           "  -h, --help            Show this help.\n"
           "\n"
           "Needs compile_commands.json at the repository root (or working directory outside Git)\n"
           "and libclang " +
           std::string(clangFormatVersion) +
           " in the toolchain cache (bash toolkit/fetchLlvm.sh).\n"
           "Read-only: reports byte offsets, padding, cache lines, and hazards (packed, extern \"C\",\n"
           "explicit alignas, static_assert/offsetof, positional aggregate init, structured bindings,\n"
           "and constructor member-initializer order dependencies).\n"
           "Header hazard coverage is marked partial when not all database units are analyzed.\n"
           "Example: forge layout --all --min-save 8 --text\n"
           "Exit 0 when analysis completes, 2 for invalid input or an incomplete check.\n";
}

bool isPowerOfTwo(std::uint64_t v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

std::expected<LayoutOptions, std::string> parseLayoutArgs(std::span<const std::string_view> args)
{
    LayoutOptions opts;
    for (std::string_view arg : args) {
        if (arg == "--help" || arg == "-h") {
            opts.help = true;
            return opts;
        }
    }

    auto parseUintArg = [](std::string_view flag, std::string_view value) -> std::expected<std::uint64_t, std::string> {
        auto parsed = parseUnsignedInt64(value);
        if (!parsed)
            return std::unexpected(std::string(flag) + " requires a non-negative integer, got '" + std::string(value) + "'");
        return *parsed;
    };

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--changed") {
            opts.targets.changed = true;
        } else if (arg == "--all") {
            opts.targets.all = true;
        } else if (arg == "--include-all") {
            opts.includeAll = true;
        } else if (arg == "--all-structs") {
            opts.allStructs = true;
        } else if (arg == "--cross-access") {
            opts.crossAccess = true;
        } else if (arg == "--text") {
            opts.text = true;
        } else if (arg == "--base") {
            if (opts.targets.base || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--base requires exactly one local revision");
            opts.targets.base = args[++i];
        } else if (arg == "--min-save") {
            if (i + 1 >= args.size() || args[i + 1].empty())
                return std::unexpected("--min-save requires a byte count");
            auto val = parseUintArg("--min-save", args[++i]);
            if (!val)
                return std::unexpected(val.error());
            opts.minSave = *val;
            opts.explicitMinSave = true;
        } else if (arg.starts_with("--min-save=")) {
            auto val = parseUintArg("--min-save", arg.substr(11));
            if (!val)
                return std::unexpected(val.error());
            opts.minSave = *val;
            opts.explicitMinSave = true;
        } else if (arg == "--cache-line") {
            if (i + 1 >= args.size() || args[i + 1].empty())
                return std::unexpected("--cache-line requires a power-of-two byte size");
            auto val = parseUintArg("--cache-line", args[++i]);
            if (!val)
                return std::unexpected(val.error());
            if (!isPowerOfTwo(*val) || *val < 16 || *val > 512)
                return std::unexpected("--cache-line must be a power of two between 16 and 512");
            opts.cacheLineBytes = *val;
        } else if (arg.starts_with("--cache-line=")) {
            auto val = parseUintArg("--cache-line", arg.substr(13));
            if (!val)
                return std::unexpected(val.error());
            if (!isPowerOfTwo(*val) || *val < 16 || *val > 512)
                return std::unexpected("--cache-line must be a power of two between 16 and 512");
            opts.cacheLineBytes = *val;
        } else if (arg.starts_with('-')) {
            return std::unexpected("unknown option " + std::string(arg));
        } else {
            opts.targets.paths.emplace_back(arg);
        }
    }

    if (opts.targets.conflicting())
        return std::unexpected("give --changed, --base, --all, or file paths, not a mix");
    if (opts.allStructs && !opts.explicitMinSave)
        opts.minSave = 0;

    return opts;
}

// --- Pure layout model and optimization engine ---

struct LayoutField {
    std::string name;
    std::string type;
    std::string access = "public"; // "public", "protected", "private"
    std::uint64_t offsetBits = 0;
    std::uint64_t sizeBytes = 0;
    std::uint64_t alignBytes = 1;
    std::uint64_t explicitAlignBytes = 0;
    int bitWidth = 0;
    bool isBitField = false;
    bool zeroSizedOverlap = false; // [[no_unique_address]] empty member sharing offset with next
};

struct LayoutHazard {
    std::string kind; // packed, extern-c, explicit-alignas, static-assert, offsetof, positional-init, structured-binding, ctor-init-order
    std::string file;
    unsigned line = 0;
    unsigned column = 0;
    std::string detail;
    // Optional metadata for ctor-init-order hazards so we can check whether reordering inverts
    // them.
    std::string ctorTargetField;
    std::string ctorDepField;

    bool operator==(const LayoutHazard& other) const
    {
        return std::tie(kind, file, line, column, detail) ==
               std::tie(other.kind, other.file, other.line, other.column, other.detail);
    }
    bool operator<(const LayoutHazard& other) const
    {
        return std::tie(kind, file, line, column, detail) <
               std::tie(other.kind, other.file, other.line, other.column, other.detail);
    }
};

struct PlacedItem {
    std::string name;
    std::string type;
    std::string access;
    std::uint64_t offsetBytes = 0;
    std::uint64_t sizeBytes = 0;
    std::uint64_t alignBytes = 1;
    std::uint64_t paddingBefore = 0;
    bool bitfield = false;
    std::vector<std::string> memberNames; // all field names in this item (1 for plain field, >=1 for bitfield group)
};

struct LayoutSimulation {
    std::uint64_t sizeBytes = 0;
    std::uint64_t internalPaddingBytes = 0;
    std::uint64_t tailPaddingBytes = 0;
    std::uint64_t totalPaddingBytes = 0;
    std::vector<PlacedItem> items;
};

struct LayoutRecord {
    std::string usr;
    std::string name;
    std::string kind = "struct"; // "struct" or "class"
    std::string file;
    unsigned line = 0;
    unsigned column = 0;
    std::uint64_t sizeBytes = 0;
    std::uint64_t alignBytes = 1;
    std::uint64_t prefixBytes = 0;
    bool isPacked = false;
    bool isExternC = false;
    bool hasVirtualBases = false;
    bool hasExplicitAlign = false;
    bool definedInHeader = false;
    std::vector<LayoutField> fields;
    std::vector<LayoutHazard> hazards;

    // Computed analysis results:
    std::uint64_t internalPaddingBytes = 0;
    std::uint64_t tailPaddingBytes = 0;
    std::uint64_t totalPaddingBytes = 0;
    std::vector<PlacedItem> currentItems;

    LayoutSimulation optimal;
    std::uint64_t savedBytes = 0;
    std::uint64_t cacheLines = 0;
    std::uint64_t optimalCacheLines = 0;
    std::uint64_t savedCacheLines = 0;

    std::uint64_t crossAccessSizeBytes = 0;
    std::uint64_t crossAccessSavedBytes = 0;
};

std::uint64_t alignUp(std::uint64_t offset, std::uint64_t align)
{
    if (align <= 1)
        return offset;
    std::uint64_t rem = offset % align;
    return rem == 0 ? offset : offset + (align - rem);
}

std::uint64_t cacheLineCount(std::uint64_t sizeBytes, std::uint64_t cacheLineBytes)
{
    if (sizeBytes == 0 || cacheLineBytes == 0)
        return 0;
    return (sizeBytes + cacheLineBytes - 1) / cacheLineBytes;
}

// Atomic unit of reordering: either one regular field or a contiguous bitfield run within one
// access section, preserving ABI-specific bitfield storage-unit packing intact.
struct ReorderAtom {
    std::size_t originalIndex = 0;
    std::size_t accessBlock = 0;
    std::string name;
    std::string type;
    std::string access;
    std::uint64_t currentOffsetBytes = 0;
    std::uint64_t sizeBytes = 0;
    std::uint64_t alignBytes = 1;
    bool bitfield = false;
    std::vector<std::string> memberNames;
};

// Groups raw fields into ReorderAtoms and measures exact current internal/tail padding from the
// real ABI offsets reported by libclang.
std::vector<ReorderAtom> buildAtoms(const LayoutRecord& rec, std::uint64_t& outInternalPad, std::uint64_t& outTailPad)
{
    std::vector<ReorderAtom> atoms;
    outInternalPad = 0;
    outTailPad = 0;
    if (rec.fields.empty()) {
        outTailPad = rec.sizeBytes > rec.prefixBytes ? rec.sizeBytes - rec.prefixBytes : 0;
        return atoms;
    }

    std::size_t blockIndex = 0;
    std::string prevAccess = rec.fields[0].access;
    std::size_t i = 0;
    while (i < rec.fields.size()) {
        if (rec.fields[i].access != prevAccess) {
            ++blockIndex;
            prevAccess = rec.fields[i].access;
        }
        if (rec.fields[i].isBitField) {
            std::size_t start = i;
            std::uint64_t firstBit = rec.fields[i].offsetBits;
            std::uint64_t maxEndBit = firstBit + static_cast<std::uint64_t>(std::max(0, rec.fields[i].bitWidth));
            std::uint64_t maxAlign = std::max<std::uint64_t>(1, rec.fields[i].alignBytes);
            std::uint64_t lastStorageAlign = std::max<std::uint64_t>(1, rec.fields[i].alignBytes);
            std::vector<std::string> names;
            std::string label;
            while (i < rec.fields.size() && rec.fields[i].isBitField && rec.fields[i].access == prevAccess) {
                const LayoutField& bf = rec.fields[i];
                std::uint64_t endBit = bf.offsetBits + static_cast<std::uint64_t>(std::max(0, bf.bitWidth));
                if (endBit > maxEndBit)
                    maxEndBit = endBit;
                maxAlign = std::max(maxAlign, std::max<std::uint64_t>(1, bf.alignBytes));
                lastStorageAlign = std::max<std::uint64_t>(1, bf.alignBytes);
                if (!label.empty())
                    label += ", ";
                std::string fieldLabel = bf.name.empty() ? "<unnamed>" : bf.name;
                label += fieldLabel + ":" + std::to_string(bf.bitWidth);
                if (!bf.name.empty())
                    names.push_back(bf.name);
                ++i;
            }
            std::uint64_t runStartByte = firstBit / 8;
            std::uint64_t rawEndByte = (maxEndBit + 7) / 8;
            std::uint64_t storageEndByte = runStartByte + alignUp(rawEndByte - runStartByte, lastStorageAlign);
            if (i < rec.fields.size()) {
                std::uint64_t nextStart = rec.fields[i].offsetBits / 8;
                if (nextStart < storageEndByte)
                    storageEndByte = std::max(rawEndByte, nextStart);
            } else if (rec.sizeBytes > runStartByte && rec.sizeBytes < storageEndByte) {
                storageEndByte = std::max(rawEndByte, rec.sizeBytes);
            }
            std::uint64_t spanBytes = storageEndByte > runStartByte ? storageEndByte - runStartByte : 0;

            ReorderAtom atom;
            atom.originalIndex = atoms.size();
            atom.accessBlock = blockIndex;
            atom.name = "bitfields{" + label + "}";
            atom.type = i - start == 1 ? rec.fields[start].type : "bitfield-group";
            atom.access = prevAccess;
            atom.currentOffsetBytes = runStartByte;
            atom.sizeBytes = spanBytes;
            atom.alignBytes = maxAlign;
            atom.bitfield = true;
            atom.memberNames = std::move(names);
            atoms.push_back(std::move(atom));
        } else {
            const LayoutField& f = rec.fields[i];
            std::uint64_t offBytes = f.offsetBits / 8;
            std::uint64_t effectiveSize = f.zeroSizedOverlap ? 0 : f.sizeBytes;
            ReorderAtom atom;
            atom.originalIndex = atoms.size();
            atom.accessBlock = blockIndex;
            atom.name = f.name.empty() ? "<anonymous>" : f.name;
            atom.type = f.type;
            atom.access = f.access;
            atom.currentOffsetBytes = offBytes;
            atom.sizeBytes = effectiveSize;
            atom.alignBytes = std::max<std::uint64_t>(1, f.alignBytes);
            atom.bitfield = false;
            if (!f.name.empty())
                atom.memberNames.push_back(f.name);
            atoms.push_back(std::move(atom));
            ++i;
        }
    }

    // Measure current internal and tail padding from the real offsets.
    std::uint64_t cursor = rec.prefixBytes;
    for (const ReorderAtom& atom : atoms) {
        if (atom.currentOffsetBytes > cursor)
            outInternalPad += atom.currentOffsetBytes - cursor;
        std::uint64_t endByte = atom.currentOffsetBytes + atom.sizeBytes;
        if (endByte > cursor)
            cursor = endByte;
    }
    if (rec.sizeBytes > cursor)
        outTailPad = rec.sizeBytes - cursor;
    return atoms;
}

std::vector<PlacedItem> buildCurrentPlaced(const LayoutRecord& rec, const std::vector<ReorderAtom>& atoms)
{
    std::vector<PlacedItem> placed;
    placed.reserve(atoms.size());
    std::uint64_t cursor = rec.prefixBytes;
    for (const ReorderAtom& atom : atoms) {
        std::uint64_t padBefore = atom.currentOffsetBytes > cursor ? atom.currentOffsetBytes - cursor : 0;
        placed.push_back(PlacedItem{
            atom.name,
            atom.type,
            atom.access,
            atom.currentOffsetBytes,
            atom.sizeBytes,
            atom.alignBytes,
            padBefore,
            atom.bitfield,
            atom.memberNames,
        });
        std::uint64_t endByte = atom.currentOffsetBytes + atom.sizeBytes;
        if (endByte > cursor)
            cursor = endByte;
    }
    return placed;
}

// Simulates laying out an ordered sequence of atoms after prefixBytes with recordAlign.
LayoutSimulation simulateOrder(std::span<const ReorderAtom* const> order, std::uint64_t prefixBytes, std::uint64_t recordAlign)
{
    LayoutSimulation sim;
    sim.items.reserve(order.size());
    std::uint64_t cursor = prefixBytes;
    std::uint64_t effRecordAlign = std::max<std::uint64_t>(1, recordAlign);
    for (const ReorderAtom* atom : order) {
        std::uint64_t align = std::max<std::uint64_t>(1, atom->alignBytes);
        effRecordAlign = std::max(effRecordAlign, align);
        std::uint64_t placedAt = atom->sizeBytes == 0 ? cursor : alignUp(cursor, align);
        std::uint64_t padBefore = placedAt > cursor ? placedAt - cursor : 0;
        sim.internalPaddingBytes += padBefore;
        sim.items.push_back(PlacedItem{
            atom->name,
            atom->type,
            atom->access,
            placedAt,
            atom->sizeBytes,
            align,
            padBefore,
            atom->bitfield,
            atom->memberNames,
        });
        cursor = placedAt + atom->sizeBytes;
    }
    std::uint64_t finalSize = cursor == 0 ? 1 : alignUp(cursor, effRecordAlign);
    sim.tailPaddingBytes = finalSize > cursor ? finalSize - cursor : 0;
    sim.totalPaddingBytes = sim.internalPaddingBytes + sim.tailPaddingBytes;
    sim.sizeBytes = finalSize;
    return sim;
}

// Hole-filling greedy ordering over a group of atoms starting at startOffset:
// At each offset, prefer the highest-alignment remaining atom that fits with zero padding
// (backfilling post-prefix and odd-sized-member holes automatically); otherwise pick the atom
// requiring the least padding, breaking ties by higher alignment, larger size, and original order.
std::vector<const ReorderAtom*> greedyOrderBlock(std::span<const ReorderAtom* const> block, std::uint64_t startOffset)
{
    std::vector<const ReorderAtom*> remaining(block.begin(), block.end());
    std::vector<const ReorderAtom*> chosen;
    chosen.reserve(remaining.size());
    std::uint64_t cursor = startOffset;

    while (!remaining.empty()) {
        std::size_t bestIdx = 0;
        auto scoreOf = [&](const ReorderAtom* a) {
            std::uint64_t align = std::max<std::uint64_t>(1, a->alignBytes);
            std::uint64_t placed = a->sizeBytes == 0 ? cursor : alignUp(cursor, align);
            std::uint64_t pad = placed - cursor;
            return std::tuple<std::uint64_t, bool, std::uint64_t, std::uint64_t, std::size_t>(
                pad,
                a->sizeBytes == 0, // place zero-sized [[no_unique_address]] after real fields unless alone
                std::numeric_limits<std::uint64_t>::max() - align,
                std::numeric_limits<std::uint64_t>::max() - a->sizeBytes,
                a->originalIndex);
        };
        auto bestScore = scoreOf(remaining[0]);
        for (std::size_t j = 1; j < remaining.size(); ++j) {
            auto sc = scoreOf(remaining[j]);
            if (sc < bestScore) {
                bestScore = sc;
                bestIdx = j;
            }
        }
        const ReorderAtom* pick = remaining[bestIdx];
        chosen.push_back(pick);
        if (pick->sizeBytes > 0)
            cursor = alignUp(cursor, std::max<std::uint64_t>(1, pick->alignBytes)) + pick->sizeBytes;
        remaining.erase(remaining.begin() + static_cast<std::ptrdiff_t>(bestIdx));
    }
    return chosen;
}

// Evaluates both descending-alignment sort and hole-filling greedy ordering, picking the strictly
// smaller result (ties prefer fewer total padding bytes, then fewer moved fields).
LayoutSimulation computeOptimalSimulation(const std::vector<ReorderAtom>& atoms, std::uint64_t prefixBytes,
                                          std::uint64_t recordAlign, bool crossAccess)
{
    auto buildForBlocks = [&](bool useGreedy) -> LayoutSimulation {
        std::vector<const ReorderAtom*> ordered;
        ordered.reserve(atoms.size());
        if (crossAccess) {
            std::vector<const ReorderAtom*> all;
            all.reserve(atoms.size());
            for (const ReorderAtom& a : atoms)
                all.push_back(&a);
            if (useGreedy) {
                ordered = greedyOrderBlock(all, prefixBytes);
            } else {
                std::stable_sort(all.begin(), all.end(), [](const ReorderAtom* a, const ReorderAtom* b) {
                    if (a->alignBytes != b->alignBytes)
                        return a->alignBytes > b->alignBytes;
                    return a->sizeBytes > b->sizeBytes;
                });
                ordered = std::move(all);
            }
        } else {
            std::uint64_t blockCursor = prefixBytes;
            std::size_t idx = 0;
            while (idx < atoms.size()) {
                std::size_t blk = atoms[idx].accessBlock;
                std::vector<const ReorderAtom*> group;
                while (idx < atoms.size() && atoms[idx].accessBlock == blk)
                    group.push_back(&atoms[idx++]);
                std::vector<const ReorderAtom*> part;
                if (useGreedy) {
                    part = greedyOrderBlock(group, blockCursor);
                } else {
                    part = group;
                    std::stable_sort(part.begin(), part.end(), [](const ReorderAtom* a, const ReorderAtom* b) {
                        if (a->alignBytes != b->alignBytes)
                            return a->alignBytes > b->alignBytes;
                        return a->sizeBytes > b->sizeBytes;
                    });
                }
                for (const ReorderAtom* a : part) {
                    if (a->sizeBytes > 0)
                        blockCursor = alignUp(blockCursor, std::max<std::uint64_t>(1, a->alignBytes)) + a->sizeBytes;
                    ordered.push_back(a);
                }
            }
        }
        return simulateOrder(ordered, prefixBytes, recordAlign);
    };

    LayoutSimulation greedy = buildForBlocks(true);
    LayoutSimulation sorted = buildForBlocks(false);
    if (sorted.sizeBytes < greedy.sizeBytes ||
        (sorted.sizeBytes == greedy.sizeBytes && sorted.totalPaddingBytes < greedy.totalPaddingBytes))
        return sorted;
    return greedy;
}

void finalizeRecordAnalysis(LayoutRecord& rec, bool crossAccess, std::uint64_t cacheLineBytes)
{
    std::vector<ReorderAtom> atoms = buildAtoms(rec, rec.internalPaddingBytes, rec.tailPaddingBytes);
    rec.totalPaddingBytes = rec.internalPaddingBytes + rec.tailPaddingBytes;
    rec.currentItems = buildCurrentPlaced(rec, atoms);
    rec.cacheLines = cacheLineCount(rec.sizeBytes, cacheLineBytes);

    if (rec.isPacked || atoms.size() <= 1) {
        rec.optimal.sizeBytes = rec.sizeBytes;
        rec.optimal.internalPaddingBytes = rec.internalPaddingBytes;
        rec.optimal.tailPaddingBytes = rec.tailPaddingBytes;
        rec.optimal.totalPaddingBytes = rec.totalPaddingBytes;
        rec.optimal.items = rec.currentItems;
        rec.savedBytes = 0;
        rec.optimalCacheLines = rec.cacheLines;
        rec.savedCacheLines = 0;
        rec.crossAccessSizeBytes = rec.sizeBytes;
        rec.crossAccessSavedBytes = 0;
        return;
    }

    LayoutSimulation withinSim = computeOptimalSimulation(atoms, rec.prefixBytes, rec.alignBytes, false);
    LayoutSimulation crossSim = computeOptimalSimulation(atoms, rec.prefixBytes, rec.alignBytes, true);

    const LayoutSimulation& chosen = crossAccess ? crossSim : withinSim;
    if (chosen.sizeBytes < rec.sizeBytes) {
        rec.optimal = chosen;
        rec.savedBytes = rec.sizeBytes - chosen.sizeBytes;
    } else {
        rec.optimal.sizeBytes = rec.sizeBytes;
        rec.optimal.internalPaddingBytes = rec.internalPaddingBytes;
        rec.optimal.tailPaddingBytes = rec.tailPaddingBytes;
        rec.optimal.totalPaddingBytes = rec.totalPaddingBytes;
        rec.optimal.items = rec.currentItems;
        rec.savedBytes = 0;
    }

    rec.optimalCacheLines = cacheLineCount(rec.optimal.sizeBytes, cacheLineBytes);
    rec.savedCacheLines = rec.cacheLines > rec.optimalCacheLines ? rec.cacheLines - rec.optimalCacheLines : 0;

    if (crossSim.sizeBytes < rec.sizeBytes) {
        rec.crossAccessSizeBytes = crossSim.sizeBytes;
        rec.crossAccessSavedBytes = rec.sizeBytes - crossSim.sizeBytes;
    } else {
        rec.crossAccessSizeBytes = rec.sizeBytes;
        rec.crossAccessSavedBytes = 0;
    }

    // Annotate constructor member-initializer hazards when the suggested order inverts a
    // dependency.
    if (rec.savedBytes > 0) {
        std::unordered_map<std::string, std::size_t> newPos;
        for (std::size_t i = 0; i < rec.optimal.items.size(); ++i) {
            for (const std::string& m : rec.optimal.items[i].memberNames)
                newPos[m] = i;
        }
        for (LayoutHazard& h : rec.hazards) {
            if (h.kind != "ctor-init-order" || h.ctorTargetField.empty() || h.ctorDepField.empty())
                continue;
            auto itTarget = newPos.find(h.ctorTargetField);
            auto itDep = newPos.find(h.ctorDepField);
            if (itTarget != newPos.end() && itDep != newPos.end() && itDep->second > itTarget->second) {
                if (h.detail.find("reordering breaks init order") == std::string::npos)
                    h.detail += " (reordering breaks init order)";
            }
        }
    }

    std::sort(rec.hazards.begin(), rec.hazards.end());
    rec.hazards.erase(std::unique(rec.hazards.begin(), rec.hazards.end()), rec.hazards.end());
}

// --- Runtime libclang loader (self-contained so keys.cpp and forge.h stay decoupled) ---

#define FORGE_LAYOUT_LIBCLANG_FUNCTIONS(X) \
    X(clang_getClangVersion)               \
    X(clang_getCString)                    \
    X(clang_disposeString)                 \
    X(clang_createIndex)                   \
    X(clang_disposeIndex)                  \
    X(clang_parseTranslationUnit2)         \
    X(clang_disposeTranslationUnit)        \
    X(clang_getNumDiagnostics)             \
    X(clang_getDiagnostic)                 \
    X(clang_disposeDiagnostic)             \
    X(clang_getDiagnosticSeverity)         \
    X(clang_getDiagnosticLocation)         \
    X(clang_getDiagnosticSpelling)         \
    X(clang_getSpellingLocation)           \
    X(clang_getExpansionLocation)          \
    X(clang_getFileName)                   \
    X(clang_File_tryGetRealPathName)       \
    X(clang_Location_isFromMainFile)       \
    X(clang_Location_isInSystemHeader)     \
    X(clang_getTranslationUnitCursor)      \
    X(clang_visitChildren)                 \
    X(clang_getCursorKind)                 \
    X(clang_getCursorSpelling)             \
    X(clang_getCursorUSR)                  \
    X(clang_getCursorLocation)             \
    X(clang_getCursorExtent)               \
    X(clang_getCursorReferenced)           \
    X(clang_getCursorSemanticParent)       \
    X(clang_getCursorType)                 \
    X(clang_getCanonicalCursor)            \
    X(clang_isCursorDefinition)            \
    X(clang_getCursorLanguage)             \
    X(clang_getCXXAccessSpecifier)         \
    X(clang_Cursor_isNull)                 \
    X(clang_equalCursors)                  \
    X(clang_Cursor_isBitField)             \
    X(clang_getFieldDeclBitWidth)          \
    X(clang_Cursor_getOffsetOfField)       \
    X(clang_Cursor_isAnonymous)            \
    X(clang_Cursor_isAnonymousRecordDecl)  \
    X(clang_CXXMethod_isVirtual)           \
    X(clang_isVirtualBase)                 \
    X(clang_getTypeSpelling)               \
    X(clang_getCanonicalType)              \
    X(clang_getPointeeType)                \
    X(clang_getTypeDeclaration)            \
    X(clang_Type_getSizeOf)                \
    X(clang_Type_getAlignOf)               \
    X(clang_tokenize)                      \
    X(clang_getTokenKind)                  \
    X(clang_getTokenSpelling)              \
    X(clang_disposeTokens)

struct LayoutLibClang {
    LibClangModuleHandle module;
    std::string resourceDirectory;
#define FORGE_LAYOUT_LC_MEMBER(name) decltype(&name) name = nullptr;
    FORGE_LAYOUT_LIBCLANG_FUNCTIONS(FORGE_LAYOUT_LC_MEMBER)
#undef FORGE_LAYOUT_LC_MEMBER
};

std::string takeCxString(const LayoutLibClang& lib, CXString str)
{
    const char* p = lib.clang_getCString(str);
    std::string copy = p != nullptr ? p : "";
    lib.clang_disposeString(str);
    return copy;
}

std::string cxFileName(const LayoutLibClang& lib, CXFile file)
{
    if (file == nullptr)
        return {};
    std::string real = takeCxString(lib, lib.clang_File_tryGetRealPathName(file));
    return real.empty() ? takeCxString(lib, lib.clang_getFileName(file)) : real;
}

std::expected<std::unique_ptr<LayoutLibClang>, std::string> loadLayoutLibClang(std::string_view path, std::string_view version)
{
    auto lib = std::make_unique<LayoutLibClang>();
    std::vector<LibClangSymbolSlot> slots;
#define FORGE_LAYOUT_LC_SLOT(fn) slots.push_back({ #fn, reinterpret_cast<void**>(&lib->fn) });
    FORGE_LAYOUT_LIBCLANG_FUNCTIONS(FORGE_LAYOUT_LC_SLOT)
#undef FORGE_LAYOUT_LC_SLOT
    auto opened = openLibClangModule(path, version, slots);
    if (!opened)
        return std::unexpected(opened.error());
    lib->resourceDirectory = std::string(libClangResourceDirectory(**opened));
    lib->module = std::move(*opened);
    return lib;
}

std::vector<std::string> layoutParseArguments(const LayoutLibClang& lib, const CompileCommand& command)
{
    std::vector<std::string> args = libClangArguments(command);
    args.erase(std::remove(args.begin(), args.end(), std::string("-DFORGE_KEYS")), args.end());
    args.push_back("-resource-dir=" + lib.resourceDirectory);
    return args;
}

struct LayoutLocation {
    std::string file;
    unsigned line = 0;
    unsigned column = 0;
};

LayoutLocation expansionLocation(const LayoutLibClang& lib, CXSourceLocation loc, std::string_view root)
{
    CXFile file = nullptr;
    unsigned line = 0, col = 0;
    lib.clang_getExpansionLocation(loc, &file, &line, &col, nullptr);
    std::string path = cxFileName(lib, file);
    if (!path.empty()) {
        if (auto rel = compilePathUnderRoot(path, root))
            path = *rel;
        else
            path = slashes(path);
    }
    return { std::move(path), line, col };
}

std::vector<std::string> cursorTokens(const LayoutLibClang& lib, CXTranslationUnit tu, CXCursor cursor)
{
    std::vector<std::string> out;
    CXToken* tokens = nullptr;
    unsigned count = 0;
    lib.clang_tokenize(tu, lib.clang_getCursorExtent(cursor), &tokens, &count);
    out.reserve(count);
    for (unsigned i = 0; i < count; ++i)
        out.push_back(takeCxString(lib, lib.clang_getTokenSpelling(tu, tokens[i])));
    if (tokens != nullptr)
        lib.clang_disposeTokens(tu, tokens, count);
    return out;
}

// Extracts an explicit integer power-of-two alignment from alignas(N), __declspec(align(N)), or
// __attribute__((aligned(N))) tokens when written as a literal. Returns 0 if not a simple literal.
std::uint64_t parseExplicitAlignFromTokens(std::span<const std::string> tokens)
{
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i] == "alignas" || tokens[i] == "align" || tokens[i] == "aligned" || tokens[i] == "__aligned__") {
            std::size_t j = i + 1;
            while (j < tokens.size() && tokens[j] == "(")
                ++j;
            if (j < tokens.size()) {
                auto val = parseUnsignedInt64(tokens[j]);
                if (val && isPowerOfTwo(*val))
                    return *val;
            }
        }
    }
    return 0;
}

// Checks whether an InitListExpr token sequence represents positional (non-designated) aggregate
// initialization. Returns the count of top-level elements if any element is positional, else 0.
std::size_t countPositionalInitElements(std::span<const std::string> tokens)
{
    std::size_t open = 0;
    while (open < tokens.size() && tokens[open] != "{")
        ++open;
    if (open >= tokens.size())
        return 0;

    int braceDepth = 0;
    int parenDepth = 0;
    int bracketDepth = 0;
    std::vector<std::vector<std::string_view>> elements;
    std::vector<std::string_view> current;

    for (std::size_t i = open; i < tokens.size(); ++i) {
        std::string_view tok = tokens[i];
        if (tok == "{") {
            ++braceDepth;
            if (braceDepth == 1)
                continue;
            current.push_back(tok);
        } else if (tok == "}") {
            --braceDepth;
            if (braceDepth == 0) {
                if (!current.empty())
                    elements.push_back(std::move(current));
                break;
            }
            current.push_back(tok);
        } else if (braceDepth == 1 && parenDepth == 0 && bracketDepth == 0 && tok == ",") {
            if (!current.empty()) {
                elements.push_back(std::move(current));
                current.clear();
            }
        } else {
            if (tok == "(")
                ++parenDepth;
            else if (tok == ")" && parenDepth > 0)
                --parenDepth;
            else if (tok == "[")
                ++bracketDepth;
            else if (tok == "]" && bracketDepth > 0)
                --bracketDepth;
            if (braceDepth >= 1)
                current.push_back(tok);
        }
    }

    if (elements.empty())
        return 0; // empty `{}` value-initialization is order-independent

    bool hasPositional = false;
    for (const auto& elem : elements) {
        bool designated = elem.size() >= 3 && elem[0] == "." && !elem[1].empty() &&
                          (std::isalpha(static_cast<unsigned char>(elem[1][0])) || elem[1][0] == '_') &&
                          (elem[2] == "=" || elem[2] == "{");
        if (!designated) {
            hasPositional = true;
            break;
        }
    }
    return hasPositional ? elements.size() : 0;
}

// Checks whether a declaration's tokens begin a C++17 structured binding (`auto [a, b] = ...`).
bool isStructuredBindingTokens(std::span<const std::string> tokens)
{
    bool sawAuto = false;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        std::string_view tok = tokens[i];
        if (tok == "=")
            return false;
        if (!sawAuto) {
            if (tok == "auto")
                sawAuto = true;
            continue;
        }
        if (tok == "const" || tok == "volatile" || tok == "&" || tok == "&&")
            continue;
        if (tok == "[") {
            // Confirm there is a matching ']' before '=' or end.
            for (std::size_t j = i + 1; j < tokens.size(); ++j) {
                if (tokens[j] == "]")
                    return true;
                if (tokens[j] == "=")
                    return false;
            }
            return false;
        }
        return false;
    }
    return false;
}

template <class Visitor>
void visitLayoutChildren(const LayoutLibClang& lib, CXCursor parent, Visitor&& visitor)
{
    auto trampoline = [](CXCursor cursor, CXCursor, CXClientData data) -> CXChildVisitResult {
        return (*static_cast<std::remove_reference_t<Visitor>*>(data))(cursor);
    };
    lib.clang_visitChildren(parent, trampoline, &visitor);
}

std::string qualifiedRecordName(const LayoutLibClang& lib, CXCursor cursor)
{
    std::string leaf = takeCxString(lib, lib.clang_getCursorSpelling(cursor));
    if (leaf.empty()) {
        std::string ts = takeCxString(lib, lib.clang_getTypeSpelling(lib.clang_getCursorType(cursor)));
        if (ts.find("(unnamed") != std::string::npos || ts.find("(anonymous") != std::string::npos)
            return {};
        if (ts.starts_with("struct "))
            ts.erase(0, 7);
        else if (ts.starts_with("class "))
            ts.erase(0, 6);
        return ts;
    }

    std::vector<std::string> parts;
    parts.push_back(std::move(leaf));
    for (CXCursor parent = lib.clang_getCursorSemanticParent(cursor);
         !lib.clang_Cursor_isNull(parent);
         parent = lib.clang_getCursorSemanticParent(parent)) {
        CXCursorKind pk = lib.clang_getCursorKind(parent);
        if (pk == CXCursor_TranslationUnit || pk == CXCursor_LinkageSpec)
            break;
        std::string pname = takeCxString(lib, lib.clang_getCursorSpelling(parent));
        if (!pname.empty())
            parts.push_back(std::move(pname));
    }
    std::reverse(parts.begin(), parts.end());
    std::string full;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0)
            full += "::";
        full += parts[i];
    }
    return full;
}

std::string accessName(CX_CXXAccessSpecifier spec, bool isClass)
{
    switch (spec) {
    case CX_CXXPublic:    return "public";
    case CX_CXXProtected: return "protected";
    case CX_CXXPrivate:   return "private";
    default:              return isClass ? "private" : "public";
    }
}

struct UnitLayoutData {
    std::map<std::string, LayoutRecord> records;
    std::map<std::string, std::vector<LayoutHazard>> hazardsByUsr;
};

class UnitLayoutAnalyzer
{
public:
    UnitLayoutAnalyzer(const LayoutLibClang& lib, CXTranslationUnit tu, std::string_view root, bool includeAll)
        : lib_(lib), tu_(tu), root_(root), includeAll_(includeAll)
    {
    }

    UnitLayoutData run()
    {
        CXCursor rootCursor = lib_.clang_getTranslationUnitCursor(tu_);
        // Pass 1: collect all concrete in-scope struct/class definitions and their direct ABI
        // layouts.
        collectRecords(rootCursor, false);
        // Pass 2: collect cross-TU reorder hazards (positional init, structured bindings, ctor init
        // order dependencies, static_assert(sizeof/offsetof), and offsetof).
        collectHazards(rootCursor);
        return std::move(data_);
    }

private:
    const LayoutLibClang& lib_;
    CXTranslationUnit tu_;
    std::string root_;
    bool includeAll_;
    UnitLayoutData data_;
    // Set of all record USRs defined in this TU (including out-of-scope records we don't report) is
    // not needed — we only attach hazards to records in data_.records (or track all non-system USRs
    // so hazards in a .cpp can attach to a repo header struct discovered in another TU).
    std::unordered_set<std::string> knownRecordUsrs_;
    std::unordered_map<std::string, std::string> sourceFileCache_;

    bool isExpandedInSystemHeader(CXSourceLocation loc) const
    {
        if (lib_.clang_Location_isInSystemHeader(loc) == 0)
            return false;
        CXFile spellFile = nullptr;
        CXFile expFile = nullptr;
        unsigned line = 0, col = 0;
        lib_.clang_getSpellingLocation(loc, &spellFile, &line, &col, nullptr);
        lib_.clang_getExpansionLocation(loc, &expFile, &line, &col, nullptr);
        if (expFile == nullptr || spellFile == expFile)
            return true;
        std::string expPath = cxFileName(lib_, expFile);
        if (expPath.empty())
            return true;
        if (compilePathUnderRoot(expPath, root_).has_value())
            return false;
        return !includeAll_;
    }

    // Checks whether the expansion site of a macro-expanded UnexposedExpr begins with `offsetof` or
    // `__builtin_offsetof` (libclang returns 0 tokens for extents inside system-header macros).
    bool isOffsetOfAtExpansion(CXSourceLocation loc)
    {
        CXFile expFile = nullptr;
        unsigned line = 0, col = 0;
        lib_.clang_getExpansionLocation(loc, &expFile, &line, &col, nullptr);
        if (expFile == nullptr || line == 0 || col == 0)
            return false;
        std::string rawPath = cxFileName(lib_, expFile);
        if (rawPath.empty())
            return false;
        auto it = sourceFileCache_.find(rawPath);
        if (it == sourceFileCache_.end()) {
            auto text = readFile(rawPath);
            it = sourceFileCache_.emplace(rawPath, text ? std::move(*text) : std::string()).first;
        }
        const std::string& content = it->second;
        if (content.empty())
            return false;
        std::size_t pos = 0;
        unsigned curLine = 1;
        while (curLine < line && pos < content.size()) {
            if (content[pos++] == '\n')
                ++curLine;
        }
        if (curLine != line)
            return false;
        pos = std::min(content.size(), pos + static_cast<std::size_t>(col - 1));
        std::string_view tail = std::string_view(content).substr(pos);
        auto matchesIdent = [](std::string_view sv, std::string_view word) {
            if (!sv.starts_with(word))
                return false;
            if (sv.size() == word.size())
                return true;
            unsigned char next = static_cast<unsigned char>(sv[word.size()]);
            return !std::isalnum(next) && next != '_';
        };
        return matchesIdent(tail, "offsetof") || matchesIdent(tail, "__builtin_offsetof");
    }

    bool inScopeFile(CXSourceLocation loc, std::string& displayPath) const
    {
        if (lib_.clang_Location_isInSystemHeader(loc) != 0)
            return false;
        CXFile file = nullptr;
        unsigned line = 0, col = 0;
        lib_.clang_getExpansionLocation(loc, &file, &line, &col, nullptr);
        std::string raw = cxFileName(lib_, file);
        if (raw.empty())
            return false;
        if (auto rel = compilePathUnderRoot(raw, root_)) {
            displayPath = *rel;
            return true;
        }
        if (includeAll_) {
            displayPath = slashes(raw);
            return true;
        }
        return false;
    }

    std::string canonicalRecordUsr(CXType type) const
    {
        CXType canon = lib_.clang_getCanonicalType(type);
        while (canon.kind == CXType_LValueReference || canon.kind == CXType_RValueReference)
            canon = lib_.clang_getCanonicalType(lib_.clang_getPointeeType(canon));
        if (canon.kind != CXType_Record)
            return {};
        CXCursor decl = lib_.clang_getCanonicalCursor(lib_.clang_getTypeDeclaration(canon));
        if (lib_.clang_Cursor_isNull(decl))
            return {};
        return takeCxString(lib_, lib_.clang_getCursorUSR(decl));
    }

    bool recordHasVirtualMethods(CXCursor recordDecl) const
    {
        bool hasVirtual = false;
        visitLayoutChildren(lib_, recordDecl, [&](CXCursor child) {
            CXCursorKind ck = lib_.clang_getCursorKind(child);
            if ((ck == CXCursor_CXXMethod || ck == CXCursor_Destructor) && lib_.clang_CXXMethod_isVirtual(child) != 0) {
                hasVirtual = true;
                return CXChildVisit_Break;
            }
            return CXChildVisit_Continue;
        });
        return hasVirtual;
    }

    void inspectRecord(CXCursor cursor, bool inExternC)
    {
        if (lib_.clang_isCursorDefinition(cursor) == 0)
            return;
        if (lib_.clang_Cursor_isAnonymousRecordDecl(cursor) != 0)
            return;

        CXSourceLocation loc = lib_.clang_getCursorLocation(cursor);
        std::string displayPath;
        if (!inScopeFile(loc, displayPath))
            return;

        CXType recType = lib_.clang_getCursorType(cursor);
        long long sizeVal = lib_.clang_Type_getSizeOf(recType);
        long long alignVal = lib_.clang_Type_getAlignOf(recType);
        if (sizeVal <= 0 || alignVal <= 0)
            return;

        std::string name = qualifiedRecordName(lib_, cursor);
        if (name.empty())
            return;

        CXCursor canonCursor = lib_.clang_getCanonicalCursor(cursor);
        std::string usr = takeCxString(lib_, lib_.clang_getCursorUSR(canonCursor));
        if (usr.empty())
            return;
        knownRecordUsrs_.insert(usr);
        if (data_.records.contains(usr))
            return;

        CXFile file = nullptr;
        unsigned line = 0, col = 0;
        lib_.clang_getExpansionLocation(loc, &file, &line, &col, nullptr);

        LayoutRecord rec;
        rec.usr = usr;
        rec.name = std::move(name);
        rec.kind = lib_.clang_getCursorKind(cursor) == CXCursor_ClassDecl ? "class" : "struct";
        rec.file = displayPath;
        rec.line = line;
        rec.column = col;
        rec.sizeBytes = static_cast<std::uint64_t>(sizeVal);
        rec.alignBytes = static_cast<std::uint64_t>(alignVal);
        rec.isExternC = inExternC || (lib_.clang_getCursorLanguage(cursor) == CXLanguage_C);
        rec.definedInHeader = lib_.clang_Location_isFromMainFile(loc) == 0;

        bool recordPackedAttr = false;
        bool recordAlignedAttr = false;
        bool hasVirtualMethod = false;
        std::vector<CXCursor> baseSpecs;
        bool hasVirtualBase = false;
        bool anyFieldOffsetInvalid = false;

        visitLayoutChildren(lib_, cursor, [&](CXCursor child) {
            CXCursorKind ck = lib_.clang_getCursorKind(child);
            if (ck == CXCursor_PackedAttr) {
                recordPackedAttr = true;
            } else if (ck == CXCursor_AlignedAttr) {
                recordAlignedAttr = true;
            } else if (ck == CXCursor_CXXBaseSpecifier) {
                baseSpecs.push_back(child);
                if (lib_.clang_isVirtualBase(child) != 0)
                    hasVirtualBase = true;
            } else if ((ck == CXCursor_CXXMethod || ck == CXCursor_Destructor) && lib_.clang_CXXMethod_isVirtual(child) != 0) {
                hasVirtualMethod = true;
            } else if (ck == CXCursor_FieldDecl) {
                long long offBits = lib_.clang_Cursor_getOffsetOfField(child);
                if (offBits < 0) {
                    anyFieldOffsetInvalid = true;
                    return CXChildVisit_Break;
                }
                CXType ft = lib_.clang_getCursorType(child);
                long long fSize = lib_.clang_Type_getSizeOf(ft);
                long long fAlign = lib_.clang_Type_getAlignOf(ft);
                if (fSize < 0 || fAlign <= 0) {
                    anyFieldOffsetInvalid = true;
                    return CXChildVisit_Break;
                }

                LayoutField lf;
                lf.name = takeCxString(lib_, lib_.clang_getCursorSpelling(child));
                lf.type = takeCxString(lib_, lib_.clang_getTypeSpelling(ft));
                lf.access = accessName(lib_.clang_getCXXAccessSpecifier(child), rec.kind == "class");
                lf.offsetBits = static_cast<std::uint64_t>(offBits);
                lf.sizeBytes = static_cast<std::uint64_t>(fSize);
                lf.alignBytes = static_cast<std::uint64_t>(fAlign);
                lf.isBitField = lib_.clang_Cursor_isBitField(child) != 0;
                if (lf.isBitField)
                    lf.bitWidth = lib_.clang_getFieldDeclBitWidth(child);

                // Detect explicit alignas / __declspec(align) / __attribute__((aligned)) on field.
                bool fieldHasAlignedAttr = false;
                visitLayoutChildren(lib_, child, [&](CXCursor attr) {
                    if (lib_.clang_getCursorKind(attr) == CXCursor_AlignedAttr)
                        fieldHasAlignedAttr = true;
                    return CXChildVisit_Continue;
                });
                if (fieldHasAlignedAttr) {
                    auto toks = cursorTokens(lib_, tu_, child);
                    std::uint64_t explicitAlign = parseExplicitAlignFromTokens(toks);
                    if (explicitAlign > 0) {
                        lf.explicitAlignBytes = explicitAlign;
                        lf.alignBytes = std::max(lf.alignBytes, explicitAlign);
                    } else {
                        // Non-literal alignas expression (e.g. alignas(kCacheLine)): stay
                        // conservative.
                        std::uint64_t inferred = rec.alignBytes;
                        if (lf.offsetBits > 0 && ((lf.offsetBits / 8) % rec.alignBytes) != 0)
                            inferred = lf.alignBytes;
                        lf.explicitAlignBytes = std::max(lf.alignBytes, inferred);
                        lf.alignBytes = lf.explicitAlignBytes;
                    }
                    rec.hasExplicitAlign = true;
                    LayoutLocation floc = expansionLocation(lib_, lib_.clang_getCursorLocation(child), root_);
                    rec.hazards.push_back(LayoutHazard{
                        "explicit-alignas",
                        floc.file,
                        floc.line,
                        floc.column,
                        "explicit alignment (" + std::to_string(lf.explicitAlignBytes) + "B) on '" +
                            (lf.name.empty() ? std::string("<anonymous>") : lf.name) + "' (possible false-sharing or SIMD guard)",
                        {},
                        {},
                    });
                }

                // Detect #pragma pack when a non-bitfield field sits at an offset unaligned to its
                // natural align.
                if (!lf.isBitField && lf.alignBytes > 1 && ((lf.offsetBits / 8) % lf.alignBytes) != 0)
                    recordPackedAttr = true;

                rec.fields.push_back(std::move(lf));
            }
            return CXChildVisit_Continue;
        });

        if (anyFieldOffsetInvalid || rec.fields.empty())
            return;

        // Detect [[no_unique_address]] empty fields sharing the exact offset of the next field.
        for (std::size_t i = 0; i + 1 < rec.fields.size(); ++i) {
            if (!rec.fields[i].isBitField && rec.fields[i].offsetBits == rec.fields[i + 1].offsetBits)
                rec.fields[i].zeroSizedOverlap = true;
        }

        // Compute true fixed prefixBytes before the first field (vptr / base objects).
        std::uint64_t firstOffBytes = rec.fields[0].offsetBits / 8;
        if (baseSpecs.empty()) {
            if (!hasVirtualMethod) {
                rec.prefixBytes = 0;
            } else {
                // Single vptr at offset 0; pointer size equals alignof(void*) on target ABI (<=
                // alignBytes).
                std::uint64_t ptrBytes = sizeof(void*);
                rec.prefixBytes = std::min(firstOffBytes, ptrBytes);
            }
        } else if (baseSpecs.size() == 1 && !hasVirtualBase) {
            CXType baseType = lib_.clang_getCursorType(baseSpecs[0]);
            long long baseSize = lib_.clang_Type_getSizeOf(baseType);
            CXCursor baseDecl = lib_.clang_getTypeDeclaration(lib_.clang_getCanonicalType(baseType));
            bool baseHasVirtual = !lib_.clang_Cursor_isNull(baseDecl) && recordHasVirtualMethods(baseDecl);
            if (baseSize > 0 && (!hasVirtualMethod || baseHasVirtual))
                rec.prefixBytes = std::min(firstOffBytes, static_cast<std::uint64_t>(baseSize));
            else
                rec.prefixBytes = firstOffBytes;
        } else {
            rec.prefixBytes = firstOffBytes;
        }

        rec.isPacked = recordPackedAttr;
        rec.hasVirtualBases = hasVirtualBase;

        if (rec.isPacked) {
            rec.hazards.push_back(LayoutHazard{
                "packed",
                rec.file,
                rec.line,
                rec.column,
                "packed layout (#pragma pack or packed attribute); reordering suppressed",
                {},
                {},
            });
        }
        if (rec.isExternC) {
            rec.hazards.push_back(LayoutHazard{
                "extern-c",
                rec.file,
                rec.line,
                rec.column,
                "declared with C linkage (ABI boundary)",
                {},
                {},
            });
        }
        if (recordAlignedAttr) {
            rec.hasExplicitAlign = true;
            rec.hazards.push_back(LayoutHazard{
                "explicit-alignas",
                rec.file,
                rec.line,
                rec.column,
                "explicit alignment (" + std::to_string(rec.alignBytes) + "B) on record",
                {},
                {},
            });
        }

        data_.records.emplace(rec.usr, std::move(rec));
    }

    void collectRecords(CXCursor parent, bool inExternC)
    {
        visitLayoutChildren(lib_, parent, [&](CXCursor cursor) {
            CXCursorKind kind = lib_.clang_getCursorKind(cursor);
            if (kind == CXCursor_LinkageSpec) {
                auto toks = cursorTokens(lib_, tu_, cursor);
                bool isC = false;
                for (std::size_t i = 0; i + 1 < toks.size(); ++i) {
                    if (toks[i] == "extern" && toks[i + 1] == "\"C\"") {
                        isC = true;
                        break;
                    }
                }
                collectRecords(cursor, inExternC || isC);
                return CXChildVisit_Continue;
            }
            if (kind == CXCursor_StructDecl || kind == CXCursor_ClassDecl) {
                inspectRecord(cursor, inExternC);
                // Recurse to find nested structs/classes.
                collectRecords(cursor, inExternC);
                return CXChildVisit_Continue;
            }
            if (kind == CXCursor_Namespace || kind == CXCursor_UnionDecl) {
                collectRecords(cursor, inExternC);
                return CXChildVisit_Continue;
            }
            return CXChildVisit_Continue;
        });
    }

    void collectRecordTypeRefs(CXCursor root, std::set<std::string>& outUsrs) const
    {
        auto check = [&](CXCursor c) {
            CXCursorKind ck = lib_.clang_getCursorKind(c);
            if (ck == CXCursor_TypeRef) {
                CXCursor ref = lib_.clang_getCanonicalCursor(lib_.clang_getCursorReferenced(c));
                if (!lib_.clang_Cursor_isNull(ref)) {
                    CXCursorKind rk = lib_.clang_getCursorKind(ref);
                    if (rk == CXCursor_StructDecl || rk == CXCursor_ClassDecl) {
                        std::string usr = takeCxString(lib_, lib_.clang_getCursorUSR(ref));
                        if (!usr.empty())
                            outUsrs.insert(std::move(usr));
                    }
                }
            } else {
                std::string usr = canonicalRecordUsr(lib_.clang_getCursorType(c));
                if (!usr.empty())
                    outUsrs.insert(std::move(usr));
            }
        };
        check(root);
        visitLayoutChildren(lib_, root, [&](CXCursor child) {
            collectRecordTypeRefs(child, outUsrs);
            return CXChildVisit_Continue;
        });
    }

    void inspectConstructor(CXCursor ctor)
    {
        CXSourceLocation loc = lib_.clang_getCursorLocation(ctor);
        if (lib_.clang_Location_isInSystemHeader(loc) != 0)
            return;

        CXCursor owner = lib_.clang_getCanonicalCursor(lib_.clang_getCursorSemanticParent(ctor));
        if (lib_.clang_Cursor_isNull(owner))
            return;
        std::string ownerUsr = takeCxString(lib_, lib_.clang_getCursorUSR(owner));
        if (ownerUsr.empty())
            return;

        std::vector<CXCursor> children;
        visitLayoutChildren(lib_, ctor, [&](CXCursor child) {
            children.push_back(child);
            return CXChildVisit_Continue;
        });

        for (std::size_t i = 0; i < children.size(); ++i) {
            if (lib_.clang_getCursorKind(children[i]) != CXCursor_MemberRef)
                continue;
            CXCursor targetField = lib_.clang_getCursorReferenced(children[i]);
            if (lib_.clang_Cursor_isNull(targetField) || lib_.clang_getCursorKind(targetField) != CXCursor_FieldDecl)
                continue;
            CXCursor targetOwner = lib_.clang_getCanonicalCursor(lib_.clang_getCursorSemanticParent(targetField));
            if (takeCxString(lib_, lib_.clang_getCursorUSR(targetOwner)) != ownerUsr)
                continue;
            if (i + 1 >= children.size())
                continue;
            CXCursor initExpr = children[i + 1];
            CXCursorKind initKind = lib_.clang_getCursorKind(initExpr);
            if (initKind == CXCursor_MemberRef || initKind == CXCursor_CompoundStmt)
                continue;

            std::string targetName = takeCxString(lib_, lib_.clang_getCursorSpelling(targetField));
            std::set<std::string> depNames;
            auto walkInit = [&](auto& self, CXCursor node) -> void {
                CXCursorKind nk = lib_.clang_getCursorKind(node);
                if (nk == CXCursor_MemberRefExpr || nk == CXCursor_DeclRefExpr) {
                    CXCursor ref = lib_.clang_getCursorReferenced(node);
                    if (!lib_.clang_Cursor_isNull(ref) && lib_.clang_getCursorKind(ref) == CXCursor_FieldDecl &&
                        lib_.clang_equalCursors(ref, targetField) == 0) {
                        CXCursor refOwner = lib_.clang_getCanonicalCursor(lib_.clang_getCursorSemanticParent(ref));
                        if (takeCxString(lib_, lib_.clang_getCursorUSR(refOwner)) == ownerUsr) {
                            std::string dep = takeCxString(lib_, lib_.clang_getCursorSpelling(ref));
                            if (!dep.empty())
                                depNames.insert(std::move(dep));
                        }
                    }
                }
                visitLayoutChildren(lib_, node, [&](CXCursor sub) {
                    self(self, sub);
                    return CXChildVisit_Continue;
                });
            };
            walkInit(walkInit, initExpr);

            for (const std::string& dep : depNames) {
                LayoutLocation mloc = expansionLocation(lib_, lib_.clang_getCursorLocation(children[i]), root_);
                data_.hazardsByUsr[ownerUsr].push_back(LayoutHazard{
                    "ctor-init-order",
                    mloc.file,
                    mloc.line,
                    mloc.column,
                    "constructor initializes '" + targetName + "' using member '" + dep + "'",
                    targetName,
                    dep,
                });
            }
        }
    }

    void collectHazards(CXCursor parent)
    {
        visitLayoutChildren(lib_, parent, [&](CXCursor cursor) {
            CXSourceLocation loc = lib_.clang_getCursorLocation(cursor);
            if (isExpandedInSystemHeader(loc))
                return CXChildVisit_Continue;

            CXCursorKind kind = lib_.clang_getCursorKind(cursor);

            if (kind == CXCursor_Constructor) {
                inspectConstructor(cursor);
            } else if (kind == CXCursor_InitListExpr) {
                std::string usr = canonicalRecordUsr(lib_.clang_getCursorType(cursor));
                if (!usr.empty()) {
                    auto toks = cursorTokens(lib_, tu_, cursor);
                    std::size_t positionalCount = countPositionalInitElements(toks);
                    if (positionalCount > 0) {
                        LayoutLocation iloc = expansionLocation(lib_, loc, root_);
                        data_.hazardsByUsr[usr].push_back(LayoutHazard{
                            "positional-init",
                            iloc.file,
                            iloc.line,
                            iloc.column,
                            "positional aggregate initialization (" + std::to_string(positionalCount) +
                                (positionalCount == 1 ? " element)" : " elements)"),
                            {},
                            {},
                        });
                    }
                }
            } else if (kind == CXCursor_UnexposedDecl || kind == CXCursor_VarDecl) {
                std::string usr = canonicalRecordUsr(lib_.clang_getCursorType(cursor));
                if (!usr.empty()) {
                    auto toks = cursorTokens(lib_, tu_, cursor);
                    if (isStructuredBindingTokens(toks)) {
                        LayoutLocation sloc = expansionLocation(lib_, loc, root_);
                        data_.hazardsByUsr[usr].push_back(LayoutHazard{
                            "structured-binding",
                            sloc.file,
                            sloc.line,
                            sloc.column,
                            "structured binding unpacks fields in declaration order",
                            {},
                            {},
                        });
                    }
                }
            } else if (kind == CXCursor_StaticAssert) {
                auto toks = cursorTokens(lib_, tu_, cursor);
                bool mentionsLayout = false;
                for (const std::string& t : toks) {
                    if (t == "sizeof" || t == "offsetof" || t == "__builtin_offsetof") {
                        mentionsLayout = true;
                        break;
                    }
                }
                if (mentionsLayout) {
                    std::set<std::string> usrs;
                    collectRecordTypeRefs(cursor, usrs);
                    LayoutLocation aloc = expansionLocation(lib_, loc, root_);
                    for (const std::string& usr : usrs) {
                        data_.hazardsByUsr[usr].push_back(LayoutHazard{
                            "static-assert",
                            aloc.file,
                            aloc.line,
                            aloc.column,
                            "static_assert checks sizeof or offsetof",
                            {},
                            {},
                        });
                    }
                }
            } else if (kind == CXCursor_UnexposedExpr || kind == CXCursor_UnaryExpr || kind == CXCursor_CallExpr) {
                auto toks = cursorTokens(lib_, tu_, cursor);
                bool hasOffsetOf = false;
                for (const std::string& t : toks) {
                    if (t == "offsetof" || t == "__builtin_offsetof") {
                        hasOffsetOf = true;
                        break;
                    }
                }
                if (!hasOffsetOf && toks.empty() && kind == CXCursor_UnexposedExpr)
                    hasOffsetOf = isOffsetOfAtExpansion(loc);
                if (hasOffsetOf) {
                    std::set<std::string> usrs;
                    collectRecordTypeRefs(cursor, usrs);
                    if (!usrs.empty()) {
                        LayoutLocation oloc = expansionLocation(lib_, loc, root_);
                        for (const std::string& usr : usrs) {
                            data_.hazardsByUsr[usr].push_back(LayoutHazard{
                                "offsetof",
                                oloc.file,
                                oloc.line,
                                oloc.column,
                                "offsetof depends on member layout",
                                {},
                                {},
                            });
                        }
                    }
                }
            }

            collectHazards(cursor);
            return CXChildVisit_Continue;
        });
    }
};

std::expected<UnitLayoutData, std::string> analyzeTranslationUnit(const LayoutLibClang& lib, const CompileCommand& command,
                                                                  std::string_view root, bool includeAll)
{
    std::vector<std::string> args = layoutParseArguments(lib, command);
    std::string source = isAbsolutePath(command.file) ? command.file : joinPath(command.directory, command.file);
    CXIndex index = lib.clang_createIndex(0, 0);
    CXTranslationUnit tu = nullptr;
    struct Guard {
        const LayoutLibClang* lib;
        CXIndex* idx;
        CXTranslationUnit* unit;
        ~Guard()
        {
            if (*unit != nullptr)
                lib->clang_disposeTranslationUnit(*unit);
            if (*idx != nullptr)
                lib->clang_disposeIndex(*idx);
        }
    } guard{ &lib, &index, &tu };

    void* rawTu = nullptr;
    auto ok = parseLibClangTu(*lib.module, index, source, args, rawTu);
    tu = static_cast<CXTranslationUnit>(rawTu);
    if (!ok)
        return std::unexpected(ok.error());

    return UnitLayoutAnalyzer(lib, tu, root, includeAll).run();
}

// --- Reporting (JSON and --text) ---

void writePlacedItemsJson(JsonWriter& json, std::span<const PlacedItem> items)
{
    json.beginArray();
    for (const PlacedItem& item : items) {
        json.beginObject()
            .key("name")
            .string(item.name)
            .key("type")
            .string(item.type)
            .key("access")
            .string(item.access)
            .key("offsetBytes")
            .integer(item.offsetBytes)
            .key("sizeBytes")
            .integer(item.sizeBytes)
            .key("alignBytes")
            .integer(item.alignBytes)
            .key("paddingBefore")
            .integer(item.paddingBefore)
            .key("bitfield")
            .boolean(item.bitfield)
            .endObject();
    }
    json.endArray();
}

void writeFieldTableText(std::string& out, std::span<const PlacedItem> items, std::uint64_t prefixBytes, std::uint64_t tailPad)
{
    if (prefixBytes > 0)
        out += "     +0  <bases/vptr> (" + std::to_string(prefixBytes) + "B)\n";
    for (const PlacedItem& item : items) {
        if (item.paddingBefore > 0)
            out += "         [" + std::to_string(item.paddingBefore) + "B padding]\n";
        std::ostringstream row;
        row << "  +" << std::setw(4) << item.offsetBytes << "  " << item.type << " " << item.name << " ("
            << item.sizeBytes << "B, align " << item.alignBytes << ", " << item.access << ")\n";
        out += row.str();
    }
    if (tailPad > 0)
        out += "         [" + std::to_string(tailPad) + "B tail padding]\n";
}

void emitLayoutReport(const LayoutOptions& opts, std::size_t unitCount, std::size_t analyzedCount,
                      std::size_t shrinkableCount, std::span<const LayoutRecord> reported,
                      bool partialCoverage, Sink out, Sink err)
{
    std::uint64_t totalSaved = 0;
    std::uint64_t totalLinesSaved = 0;
    for (const LayoutRecord& r : reported) {
        totalSaved += r.savedBytes;
        totalLinesSaved += r.savedCacheLines;
    }

    if (opts.text) {
        std::string text;
        for (const LayoutRecord& r : reported) {
            text += r.file + ":" + std::to_string(r.line) + ":" + std::to_string(r.column) + ": " + r.kind + " " + r.name + "  " +
                    std::to_string(r.sizeBytes) + "B -> " + std::to_string(r.optimal.sizeBytes) + "B (-" +
                    std::to_string(r.savedBytes) + "B, align " + std::to_string(r.alignBytes) + ", padding " +
                    std::to_string(r.totalPaddingBytes) + "B -> " + std::to_string(r.optimal.totalPaddingBytes) + "B";
            if (r.savedCacheLines > 0) {
                text += ", cache lines " + std::to_string(r.cacheLines) + " -> " + std::to_string(r.optimalCacheLines);
            }
            text += ")\n";
            if (!opts.crossAccess && r.crossAccessSavedBytes > r.savedBytes) {
                text += "  note: cross-access reordering would shrink to " + std::to_string(r.crossAccessSizeBytes) +
                        "B (-" + std::to_string(r.crossAccessSavedBytes) + "B; pass --cross-access)\n";
            }
            if (partialCoverage && r.definedInHeader)
                text += "  note: partial hazard coverage; unscanned units may use this header (pass --all)\n";
            for (const LayoutHazard& h : r.hazards) {
                text += "  hazard [" + h.kind + "] ";
                if (!h.file.empty())
                    text += h.file + ":" + std::to_string(h.line) + ":" + std::to_string(h.column) + ": ";
                text += h.detail + "\n";
            }
            text += "  current:\n";
            writeFieldTableText(text, r.currentItems, r.prefixBytes, r.tailPaddingBytes);
            if (r.savedBytes > 0) {
                text += "  suggested:\n";
                writeFieldTableText(text, r.optimal.items, r.prefixBytes, r.optimal.tailPaddingBytes);
            }
        }
        if (!text.empty())
            say(out, text);
    } else {
        JsonWriter json;
        json.beginObject()
            .key("units")
            .integer(unitCount)
            .key("cacheLineBytes")
            .integer(opts.cacheLineBytes)
            .key("crossAccess")
            .boolean(opts.crossAccess)
            .key("analyzed")
            .integer(analyzedCount)
            .key("shrinkable")
            .integer(shrinkableCount)
            .key("totalBytesSaved")
            .integer(totalSaved)
            .key("totalCacheLinesSaved")
            .integer(totalLinesSaved)
            .key("structs")
            .beginArray();
        for (const LayoutRecord& r : reported) {
            json.beginObject()
                .key("name")
                .string(r.name)
                .key("kind")
                .string(r.kind)
                .key("file")
                .string(r.file)
                .key("line")
                .integer(r.line)
                .key("column")
                .integer(r.column)
                .key("sizeBytes")
                .integer(r.sizeBytes)
                .key("alignBytes")
                .integer(r.alignBytes)
                .key("prefixBytes")
                .integer(r.prefixBytes)
                .key("paddingBytes")
                .integer(r.totalPaddingBytes)
                .key("internalPaddingBytes")
                .integer(r.internalPaddingBytes)
                .key("tailPaddingBytes")
                .integer(r.tailPaddingBytes)
                .key("cacheLines")
                .integer(r.cacheLines)
                .key("optimalSizeBytes")
                .integer(r.optimal.sizeBytes)
                .key("optimalPaddingBytes")
                .integer(r.optimal.totalPaddingBytes)
                .key("optimalCacheLines")
                .integer(r.optimalCacheLines)
                .key("savedBytes")
                .integer(r.savedBytes)
                .key("savedCacheLines")
                .integer(r.savedCacheLines)
                .key("crossAccessSizeBytes")
                .integer(r.crossAccessSizeBytes)
                .key("crossAccessSavedBytes")
                .integer(r.crossAccessSavedBytes);
            if (partialCoverage && r.definedInHeader)
                json.key("hazardCoverage").string("partial");
            json.key("currentFields");
            writePlacedItemsJson(json, r.currentItems);
            json.key("suggestedOrder");
            writePlacedItemsJson(json, r.optimal.items);
            json.key("hazards").beginArray();
            for (const LayoutHazard& h : r.hazards) {
                json.beginObject()
                    .key("kind")
                    .string(h.kind)
                    .key("file")
                    .string(h.file)
                    .key("line")
                    .integer(h.line)
                    .key("column")
                    .integer(h.column)
                    .key("detail")
                    .string(h.detail)
                    .endObject();
            }
            json.endArray().endObject();
        }
        json.endArray().endObject();
        say(out, json.text() + "\n");
    }

    say(err, "forge layout: analyzed " + std::to_string(analyzedCount) + " struct" + (analyzedCount == 1 ? "" : "s") +
                 " in " + std::to_string(unitCount) + " unit" + (unitCount == 1 ? "" : "s") + ", " +
                 std::to_string(shrinkableCount) + " shrinkable (" + std::to_string(totalSaved) + "B saved, " +
                 std::to_string(totalLinesSaved) + " cache line" + (totalLinesSaved == 1 ? "" : "s") + " saved)\n");
}

bool layoutCoverageIsPartial(std::span<const DatabaseUnit> database, std::size_t selectedCount, bool all)
{
    if (all || selectedCount == database.size())
        return false;
    std::unordered_set<std::string> files;
    for (const DatabaseUnit& unit : database) {
#ifdef _WIN32
        files.insert(lowered(unit.file));
#else
        files.insert(unit.file);
#endif
    }
    return selectedCount < files.size();
}

} // namespace

int layoutCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    const auto fail = [&](std::string_view message) {
        say(err, "forge layout: " + std::string(message) + "\n");
        return 2;
    };

    auto parsedOpts = parseLayoutArgs(args);
    if (!parsedOpts)
        return fail(parsedOpts.error());
    const LayoutOptions& opts = *parsedOpts;
    if (opts.help) {
        sayHelp(out, layoutHelp());
        return 0;
    }

    auto position = compileTargetPosition(opts.targets);
    if (!position)
        return fail(position.error());
    const std::string& root = position->root;

    auto database = readDatabaseUnits(root);
    if (!database)
        return fail(database.error());
    auto selected = selectCompileUnits(*database, *position, opts.targets, "forge layout", err);
    if (!selected)
        return fail(selected.error());

    if (selected->empty()) {
        emitLayoutReport(opts, 0, 0, 0, {}, false, out, err);
        return 0;
    }

    std::string lcPath = libClangPath(toolchainCacheRoot());
    if (lcPath.empty())
        return fail("toolchain cache environment variable is unset; bash toolkit/fetchLlvm.sh puts LLVM " +
                    std::string(clangFormatVersion) + " in the toolchain cache");
    auto lib = loadLayoutLibClang(lcPath, clangFormatVersion);
    if (!lib)
        return fail(lib.error());

    std::map<std::string, LayoutRecord> mergedRecords;
    std::map<std::string, std::vector<LayoutHazard>> mergedHazards;
    const std::size_t totalUnits = selected->size();

    for (std::size_t i = 0; i < totalUnits; ++i) {
        const DatabaseUnit& unit = *(*selected)[i];
        say(err, "forge layout: [" + std::to_string(i + 1) + "/" + std::to_string(totalUnits) + "] " + unit.file + "\n");
        auto unitData = analyzeTranslationUnit(**lib, unit.command, root, opts.includeAll);
        if (!unitData)
            return fail(unitData.error());
        for (auto& [usr, rec] : unitData->records) {
            auto it = mergedRecords.find(usr);
            if (it == mergedRecords.end()) {
                mergedRecords.emplace(usr, std::move(rec));
            } else {
                it->second.definedInHeader &= rec.definedInHeader;
                for (LayoutHazard& h : rec.hazards)
                    it->second.hazards.push_back(std::move(h));
            }
        }
        for (auto& [usr, hazards] : unitData->hazardsByUsr) {
            auto& dst = mergedHazards[usr];
            for (LayoutHazard& h : hazards)
                dst.push_back(std::move(h));
        }
    }

    std::vector<LayoutRecord> all;
    all.reserve(mergedRecords.size());
    std::size_t shrinkableCount = 0;
    for (auto& [usr, rec] : mergedRecords) {
        if (auto it = mergedHazards.find(usr); it != mergedHazards.end()) {
            for (LayoutHazard& h : it->second)
                rec.hazards.push_back(std::move(h));
        }
        finalizeRecordAnalysis(rec, opts.crossAccess, opts.cacheLineBytes);
        if (rec.savedBytes > 0)
            ++shrinkableCount;
        all.push_back(std::move(rec));
    }

    std::vector<LayoutRecord> reported;
    for (LayoutRecord& rec : all) {
        if (rec.savedBytes >= opts.minSave)
            reported.push_back(std::move(rec));
    }

    std::sort(reported.begin(), reported.end(), [](const LayoutRecord& a, const LayoutRecord& b) {
        if (a.savedCacheLines != b.savedCacheLines)
            return a.savedCacheLines > b.savedCacheLines;
        if (a.savedBytes != b.savedBytes)
            return a.savedBytes > b.savedBytes;
        if (a.sizeBytes != b.sizeBytes)
            return a.sizeBytes > b.sizeBytes;
        return std::tie(a.file, a.line, a.column, a.name) < std::tie(b.file, b.line, b.column, b.name);
    });

    emitLayoutReport(opts, totalUnits, all.size(), shrinkableCount, reported,
                     layoutCoverageIsPartial(*database, totalUnits, opts.targets.all), out, err);
    return 0;
}

#ifdef FORGE_TESTS
namespace {

int layoutTestFailures = 0;

void layoutCheck(bool ok, const char* expr, int line)
{
    if (!ok) {
        std::fprintf(stderr, "layout.cpp:%d: check failed: %s\n", line, expr);
        ++layoutTestFailures;
    }
}

#define CHECK(expr) layoutCheck(static_cast<bool>(expr), #expr, __LINE__)

void testParseLayoutOptions()
{
    {
        auto opts = parseLayoutArgs({});
        CHECK(opts.has_value());
        if (opts) {
            CHECK(opts->minSave == 1);
            CHECK(!opts->includeAll);
            CHECK(!opts->allStructs);
            CHECK(!opts->crossAccess);
            CHECK(opts->cacheLineBytes == 64);
            CHECK(!opts->text);
        }
    }
    {
        std::array<std::string_view, 7> args{ "--all", "--min-save", "8", "--cross-access", "--cache-line=128", "--include-all", "--text" };
        auto opts = parseLayoutArgs(args);
        CHECK(opts.has_value());
        if (opts) {
            CHECK(opts->targets.all);
            CHECK(opts->minSave == 8);
            CHECK(opts->crossAccess);
            CHECK(opts->cacheLineBytes == 128);
            CHECK(opts->includeAll);
            CHECK(opts->text);
        }
    }
    {
        std::array<std::string_view, 1> args{ "--all-structs" };
        auto opts = parseLayoutArgs(args);
        CHECK(opts.has_value() && opts->allStructs && opts->minSave == 0);
    }
    {
        std::array<std::string_view, 2> args{ "--all", "--changed" };
        CHECK(!parseLayoutArgs(args).has_value());
    }
    {
        std::array<std::string_view, 2> args{ "--cache-line", "48" };
        CHECK(!parseLayoutArgs(args).has_value());
    }
    {
        std::array<std::string_view, 1> args{ "--unknown" };
        CHECK(!parseLayoutArgs(args).has_value());
    }
}

void testPartialHazardCoverage()
{
    std::array<DatabaseUnit, 3> database{};
    database[0].file = database[1].file = "main.cpp";
    database[2].file = "other.cpp";
    CHECK(layoutCoverageIsPartial(database, 1, false));
    CHECK(!layoutCoverageIsPartial(database, 2, false));

    std::array<LayoutRecord, 2> records{};
    records[0].file = "shared.inc";
    records[0].definedInHeader = true;
    records[1].file = "main.cpp";
    std::string output, progress;
    auto append = [](void* to, std::string_view text) { static_cast<std::string*>(to)->append(text); };
    Sink out{ &output, append }, err{ &progress, append };
    emitLayoutReport({}, 1, records.size(), 0, records, true, out, err);
    auto doc = parseJson(output);
    const auto* structs = doc ? doc->get("structs") : nullptr;
    CHECK(structs && structs->arrVal.size() == 2);
    if (structs && structs->arrVal.size() == 2) {
        const auto* coverage = structs->arrVal[0].get("hazardCoverage");
        CHECK(coverage && coverage->strVal == "partial");
        CHECK(!structs->arrVal[1].get("hazardCoverage"));
    }

    output.clear();
    LayoutOptions opts;
    opts.text = true;
    emitLayoutReport(opts, 1, records.size(), 0, records, true, out, err);
    auto note = output.find("partial hazard coverage");
    CHECK(note != std::string::npos && note < output.find("main.cpp"));
    CHECK(output.rfind("partial hazard coverage") == note);

    output.clear();
    emitLayoutReport(opts, 2, records.size(), 0, records, false, out, err);
    CHECK(output.find("partial hazard coverage") == std::string::npos);
}

void testPureLayoutOptimization()
{
    auto mkField = [](std::string name, std::string type, std::string access, std::uint64_t offBits,
                      std::uint64_t sizeBytes, std::uint64_t alignBytes) {
        LayoutField f;
        f.name = std::move(name);
        f.type = std::move(type);
        f.access = std::move(access);
        f.offsetBits = offBits;
        f.sizeBytes = sizeBytes;
        f.alignBytes = alignBytes;
        return f;
    };

    // Classic char / double / char: 24B -> 16B (8B saved).
    {
        LayoutRecord rec;
        rec.name = "Basic";
        rec.sizeBytes = 24;
        rec.alignBytes = 8;
        rec.fields = {
            mkField("a", "char", "public", 0, 1, 1),
            mkField("b", "double", "public", 64, 8, 8),
            mkField("c", "char", "public", 128, 1, 1),
        };
        finalizeRecordAnalysis(rec, false, 64);
        CHECK(rec.internalPaddingBytes == 7);
        CHECK(rec.tailPaddingBytes == 7);
        CHECK(rec.totalPaddingBytes == 14);
        CHECK(rec.optimal.sizeBytes == 16);
        CHECK(rec.savedBytes == 8);
        CHECK(rec.optimal.items.size() == 3);
        if (rec.optimal.items.size() == 3) {
            CHECK(rec.optimal.items[0].name == "b");
            CHECK(rec.optimal.items[0].offsetBytes == 0);
            CHECK(rec.optimal.items[1].offsetBytes == 8);
            CHECK(rec.optimal.items[2].offsetBytes == 9);
        }
    }

    // Hole-filling after base prefix: prefix=12B, fields { double b (at 16), int c (at 24) } = 32B.
    // Putting c at +12 fills the hole before b at +16 -> 24B (beats naive descending sort!).
    {
        LayoutRecord rec;
        rec.name = "DerivedHole";
        rec.sizeBytes = 32;
        rec.alignBytes = 8;
        rec.prefixBytes = 12;
        rec.fields = {
            mkField("b", "double", "public", 128, 8, 8),
            mkField("c", "int", "public", 192, 4, 4),
        };
        finalizeRecordAnalysis(rec, false, 64);
        CHECK(rec.optimal.sizeBytes == 24);
        CHECK(rec.savedBytes == 8);
        CHECK(rec.optimal.items.size() == 2 && rec.optimal.items[0].name == "c" && rec.optimal.items[0].offsetBytes == 12);
    }

    // Access-specifier isolation vs --cross-access:
    // public: { char a; }, private: { double b; }, public: { char c; } => within-access cannot
    // merge a and c, staying 24B, while --cross-access merges them to 16B.
    {
        LayoutRecord rec;
        rec.name = "SplitAccess";
        rec.sizeBytes = 24;
        rec.alignBytes = 8;
        rec.fields = {
            mkField("a", "char", "public", 0, 1, 1),
            mkField("b", "double", "private", 64, 8, 8),
            mkField("c", "char", "public", 128, 1, 1),
        };
        LayoutRecord within = rec;
        finalizeRecordAnalysis(within, false, 64);
        CHECK(within.savedBytes == 0);
        CHECK(within.crossAccessSizeBytes == 16);
        CHECK(within.crossAccessSavedBytes == 8);

        LayoutRecord across = rec;
        finalizeRecordAnalysis(across, true, 64);
        CHECK(across.optimal.sizeBytes == 16);
        CHECK(across.savedBytes == 8);
    }

    // Packed struct never suggests reordering.
    {
        LayoutRecord rec;
        rec.name = "WirePacket";
        rec.sizeBytes = 10;
        rec.alignBytes = 1;
        rec.isPacked = true;
        rec.fields = {
            mkField("a", "char", "public", 0, 1, 1),
            mkField("b", "double", "public", 8, 8, 8),
            mkField("c", "char", "public", 72, 1, 1),
        };
        finalizeRecordAnalysis(rec, false, 64);
        CHECK(rec.savedBytes == 0);
    }

    // Cache-line crossing: 72B -> 64B saves 1 cache line.
    {
        LayoutRecord rec;
        rec.name = "CacheLine";
        rec.sizeBytes = 72;
        rec.alignBytes = 8;
        rec.fields = {
            mkField("a", "char", "public", 0, 1, 1),
            mkField("buf", "uint64_t[7]", "public", 64, 56, 8),
            mkField("b", "char", "public", 512, 1, 1),
        };
        finalizeRecordAnalysis(rec, false, 64);
        CHECK(rec.cacheLines == 2);
        CHECK(rec.optimal.sizeBytes == 64);
        CHECK(rec.optimalCacheLines == 1);
        CHECK(rec.savedCacheLines == 1);
    }

    // Token helpers for positional init and structured bindings.
    {
        std::vector<std::string> pos{ "{", "1", ",", "2", "}" };
        CHECK(countPositionalInitElements(pos) == 2);
        std::vector<std::string> des{ "{", ".", "a", "=", "1", ",", ".", "b", "=", "2", "}" };
        CHECK(countPositionalInitElements(des) == 0);
        std::vector<std::string> empty{ "{", "}" };
        CHECK(countPositionalInitElements(empty) == 0);

        std::vector<std::string> sb{ "const", "auto", "&", "[", "x", ",", "y", "]", "=", "s" };
        CHECK(isStructuredBindingTokens(sb));
        std::vector<std::string> arr{ "S", "arr", "[", "2", "]", "=", "{", "}" };
        CHECK(!isStructuredBindingTokens(arr));
        std::vector<std::string> lam{ "auto", "fn", "=", "[", "&", "]", "(", ")", "{", "}" };
        CHECK(!isStructuredBindingTokens(lam));
    }
}

#undef CHECK

} // namespace

int runLayoutTests()
{
    layoutTestFailures = 0;
    testParseLayoutOptions();
    testPartialHazardCoverage();
    testPureLayoutOptimization();
    return layoutTestFailures;
}
#endif
