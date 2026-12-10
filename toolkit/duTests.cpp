// Tests of du.cpp, run by tests.cpp.
#include "tests.h"

namespace {
using DuFakeDirs = std::map<std::string, DuListing>;

DuEntry duDir(std::string name)
{
    DuEntry entry;
    entry.name = std::move(name);
    entry.isDir = true;
    return entry;
}

// id 0 is "unknown", so the entry can never be a duplicate.
DuEntry duFile(std::string name, std::uint64_t logical, std::uint64_t allocated, std::int64_t mtime = 0, std::uint64_t id = 0)
{
    DuEntry entry;
    entry.name = std::move(name);
    entry.logicalBytes = logical;
    entry.allocatedBytes = allocated;
    entry.mtime = mtime;
    entry.id.lo = id;
    return entry;
}

DuEntry duLink(std::string name)
{
    DuEntry entry;
    entry.name = std::move(name);
    entry.isDir = true;
    entry.isLink = true;
    entry.reparseTag = 0xA0000003;
    return entry;
}

// A directory listing of entries, status Ok.
DuListing duListing(std::vector<DuEntry> entries)
{
    DuListing listing;
    listing.entries = std::move(entries);
    return listing;
}

DuListing duDenied()
{
    DuListing listing;
    listing.status = DuListing::Status::Denied;
    listing.message = "denied";
    return listing;
}

// A source over dirs, keyed by path ("r", "r/a"). Roots resolve to themselves on the volume that
// volumes names (default 7); a path not in dirs fails to open.
DuSource duFakeSource(const DuFakeDirs& dirs, std::map<std::string, std::uint64_t> volumes = {})
{
    DuSource source;
    source.list = [&dirs](const std::string& path) {
        auto found = dirs.find(path);
        if (found != dirs.end())
            return found->second;
        DuListing gone;
        gone.status = DuListing::Status::Failed;
        gone.message = "gone";
        return gone;
    };
    source.openRoot = [&dirs, volumes](const std::string& typed) -> std::expected<DuRoot, std::string> {
        if (!dirs.contains(typed))
            return std::unexpected("no such directory");
        auto volume = volumes.find(typed);
        return DuRoot{ typed, volume == volumes.end() ? 7 : volume->second };
    };
    return source;
}

// Runs forge du on source at time 3,000,000 s, capturing its output.
Result runDu(std::vector<std::string_view> args, const DuSource& source)
{
    Result result;
    result.code = runDuWithSource(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString }, source, 3000000);
    return result;
}

// The parsed stdout of a run, or null (and a failed check) when it is not one JSON document.
std::optional<JsonValue> duJson(const Result& result)
{
    std::optional<JsonValue> value = parseJson(result.out);
    CHECK(value.has_value());
    return value;
}

// The integer member name of value, -1 when missing.
std::int64_t duInt(const JsonValue* value, std::string_view name)
{
    const JsonValue* member = value != nullptr ? value->get(name) : nullptr;
    return member != nullptr && member->intVal ? *member->intVal : -1;
}

// The i-th child of a parsed node, or null.
const JsonValue* duChild(const JsonValue& node, std::size_t i)
{
    const JsonValue* children = node.get("children");
    return children != nullptr && i < children->arrVal.size() ? &children->arrVal[i] : nullptr;
}

std::string duPath(const JsonValue* node)
{
    const JsonValue* path = node != nullptr ? node->get("path") : nullptr;
    return path != nullptr ? std::string(path->strOr()) : std::string("<missing>");
}

// r: a (2 files), b/c (1 file), 1 file, 1 junction.
DuFakeDirs duSampleTree()
{
    return {
        { "r", duListing({ duDir("a"), duDir("b"), duFile("r1", 10, 4096), duLink("l") }) },
        { "r/a", duListing({ duFile("a1", 100, 4096), duFile("a2", 50, 4096) }) },
        { "r/b", duListing({ duDir("c") }) },
        { "r/b/c", duListing({ duFile("c1", 1000, 4096) }) },
    };
}

void duSizeAndCutoffParsing()
{
    CHECK(formatDuSize(0) == "0 B");
    CHECK(formatDuSize(1023) == "1023 B");
    CHECK(formatDuSize(1024) == "1.0 KiB");
    CHECK(formatDuSize(1536) == "1.5 KiB");
    CHECK(formatDuSize(1048575) == "1023.9 KiB");
    CHECK(formatDuSize(std::uint64_t{ 3 } << 30) == "3.0 GiB");
    CHECK(formatDuSize(std::numeric_limits<std::uint64_t>::max()) == "15.9 EiB");

    CHECK(parseDuCutoff("30d", 10000000) == 10000000 - 30 * 86400);
    CHECK(parseDuCutoff("12h", 100000) == 100000 - 12 * 3600);
    CHECK(parseDuCutoff("90m", 100000) == 100000 - 90 * 60);
    CHECK(parseDuCutoff("2w", 2000000) == 2000000 - 14 * 86400);
    CHECK(parseDuCutoff("45s", 1000) == 955);
    CHECK(parseDuCutoff("0d", 1000) == 1000);
    CHECK(parseDuCutoff("1970-01-02", 5) == 86400);
    CHECK(parseDuCutoff("2024-02-29", 5) == 1709164800);
    CHECK(parseDuCutoff("2000-03-01", 5) == 951868800);
    for (std::string_view bad : { "", "d", "30", "30x", "-5d", "5.5d", "2023-02-29", "1900-02-29", "2024-13-01", "2024-00-10", "2024-01-00", "2024-1-01",
                                  "0000-01-01", "99999999999999999999d", "9223372036854775807w" }) {
        auto cutoff = parseDuCutoff(bad, 1000000);
        CHECK(!cutoff.has_value());
        CHECK(!cutoff.has_value() || cutoff.error().starts_with("forge du: invalid --older-than value"));
    }
    CHECK(!parseDuCutoff("2024-02-30", 5));
    CHECK(parseDuCutoff("2100-02-28", 5).has_value());
    CHECK(!parseDuCutoff("2100-02-29", 5));
}

void duCliValidation()
{
    DuFakeDirs dirs = duSampleTree();
    DuSource source = duFakeSource(dirs);
    for (auto args : std::vector<std::pair<std::vector<std::string_view>, std::string_view>>{
             { { "--bogus" }, "forge du: unknown option '--bogus'" },
             { { "--depth" }, "forge du: --depth needs a value" },
             { { "--depth", "x" }, "forge du: invalid --depth value 'x'" },
             { { "--depth", "-1" }, "forge du: invalid --depth value '-1'" },
             { { "--depth", "33" }, "forge du: --depth must be at most 32" },
             { { "--top", "0" }, "forge du: --top must be at least 1" },
             { { "--largest-files", "1.5" }, "forge du: invalid --largest-files value '1.5'" },
             { { "--jobs", "0" }, "forge du: --jobs must be 1..64" },
             { { "-j", "65" }, "forge du: -j must be 1..64" },
             { { "--ext", "a/b" }, "forge du: invalid --ext entry" },
             { { "--ext", "c,,h" }, "forge du: invalid --ext entry" },
             { { "--ext", "." }, "forge du: invalid --ext entry" },
             { { "--sort", "size" }, "forge du: invalid --sort value 'size'" },
             { { "--older-than", "soon" }, "forge du: invalid --older-than value 'soon'" },
             { { "--text", "--pretty" }, "forge du: --text and --pretty cannot be combined" },
             { { "r", "r/a" }, "forge du: paths overlap: 'r' and 'r/a'" },
             { { "r", "R" }, "forge du: paths overlap" },
             { { "R", "r" }, "forge du: paths overlap" },
             { { "r/a", "r" }, "forge du: paths overlap" },
         }) {
        Result r = runDu(args.first, source);
        CHECK(r.code == 2);
        CHECK(r.out.empty());
        CHECK(r.err.starts_with(args.second));
        CHECK(r.err.ends_with("\n"));
    }
    // A name that merely shares a prefix is not nested.
    dirs["ra"] = duListing({});
    CHECK(runDu({ "r", "ra" }, source).code == 0);

    Result help = runDu({ "--help" }, source);
    CHECK(help.code == 0 && help.err.empty() && help.out.starts_with("usage: forge du"));
    CHECK(runDu({ "-h", "--bogus" }, source).code == 2);

    Result missing = runDu({ "r", "nosuch" }, source);
    CHECK(missing.code == 1 && missing.out.empty());
    CHECK(missing.err == "forge du: nosuch: no such directory\n");

    // Without a scanner (non-Windows) valid arguments name the platform; invalid ones are still
    // rejected first.
    CHECK(runDu({ "r" }, DuSource{}).code == 1);
    CHECK(runDu({ "r" }, DuSource{}).err == "forge du: Windows only\n");
    CHECK(runDu({ "--bogus" }, DuSource{}).code == 2);
    CHECK(runDu({ "--help" }, DuSource{}).code == 0);

    // "--" ends options, so a root may start with '-'.
    dirs["-x"] = duListing({ duFile("f", 1, 1) });
    Result dashed = runDu({ "--", "-x" }, source);
    CHECK(dashed.code == 0);
    auto doc = duJson(dashed);
    CHECK(doc && duPath(&doc->get("roots")->arrVal[0]) == "-x");
    CHECK(runForge({ "du", "--help" }).code == 0);
}

void duTreeDepthTopAndSort()
{
    DuFakeDirs dirs = duSampleTree();
    DuSource source = duFakeSource(dirs);

    Result r = runDu({ "r" }, source);
    CHECK(r.code == 0 && r.err.empty());
    auto doc = duJson(r);
    if (doc) {
        const JsonValue* totals = doc->get("totals");
        CHECK(duInt(totals, "files") == 4 && duInt(totals, "dirs") == 3);
        CHECK(duInt(totals, "logicalBytes") == 1160 && duInt(totals, "allocatedBytes") == 16384);
        const JsonValue& root = doc->get("roots")->arrVal[0];
        CHECK(duPath(&root) == "r");
        CHECK(duInt(&root, "ownFiles") == 1 && duInt(&root, "ownLogicalBytes") == 10 && duInt(&root, "ownAllocatedBytes") == 4096);
        // Allocated order: a (8192) before b (4096); b holds c, which depth 1 does not list.
        CHECK(duPath(duChild(root, 0)) == "r/a" && duPath(duChild(root, 1)) == "r/b" && duChild(root, 2) == nullptr);
        CHECK(duInt(duChild(root, 0), "allocatedBytes") == 8192 && duInt(duChild(root, 0), "logicalBytes") == 150);
        CHECK(duChild(root, 0)->get("collapsed") == nullptr);
        CHECK(duChild(root, 1)->get("collapsed") != nullptr && duInt(duChild(root, 1), "dirs") == 1);
        CHECK(duInt(duChild(root, 1), "files") == 1);
        CHECK(doc->get("truncated")->boolOr(true) == false && doc->get("complete")->boolOr(false) == true);
        // The junction is reported, never entered, and adds no bytes or directories.
        CHECK(duInt(doc->get("reparsePoints"), "count") == 1);
        CHECK(doc->get("reparsePoints")->get("sample")->arrVal[0].get("path")->strOr() == "r/l");
        CHECK(doc->get("reparsePoints")->get("sample")->arrVal[0].get("tag")->strOr() == "0xA0000003");
    }

    auto logicalDoc = duJson(runDu({ "r", "--sort", "logical" }, source));
    if (logicalDoc)
        CHECK(duPath(duChild(logicalDoc->get("roots")->arrVal[0], 0)) == "r/b");

    auto flat = duJson(runDu({ "r", "--depth", "0" }, source));
    if (flat) {
        const JsonValue& root = flat->get("roots")->arrVal[0];
        CHECK(duChild(root, 0) == nullptr && root.get("collapsed") != nullptr);
        CHECK(duInt(&root, "logicalBytes") == 1160);
    }

    auto deep = duJson(runDu({ "r", "--depth", "2" }, source));
    if (deep) {
        const JsonValue* b = duChild(deep->get("roots")->arrVal[0], 1);
        CHECK(b != nullptr && duPath(duChild(*b, 0)) == "r/b/c" && b->get("collapsed") == nullptr);
        CHECK(duInt(duChild(*b, 0), "files") == 1);
    }

    auto top = duJson(runDu({ "r", "--top", "1" }, source));
    if (top) {
        const JsonValue& root = top->get("roots")->arrVal[0];
        CHECK(duChild(root, 0) != nullptr && duChild(root, 1) == nullptr);
        const JsonValue* omitted = root.get("omittedChildren");
        CHECK(duInt(omitted, "count") == 1 && duInt(omitted, "logicalBytes") == 1000 && duInt(omitted, "allocatedBytes") == 4096);
        CHECK(top->get("truncated")->boolOr(false) == true);
        // Totals stay exact when the list is cut.
        CHECK(duInt(top->get("totals"), "logicalBytes") == 1160);
    }

    // Equal-sized directories list by name, whatever order they were read in and wherever --top
    // cuts.
    DuFakeDirs ties;
    std::vector<DuEntry> tieDirs;
    for (int i = 11; i >= 0; --i) {
        char name[8];
        std::snprintf(name, sizeof(name), "d%02d", i);
        tieDirs.push_back(duDir(name));
        ties[std::string("t/") + name] = duListing({ duFile("f", 5, 512) });
    }
    ties["t"] = duListing(tieDirs);
    auto tied = duJson(runDu({ "t", "--top", "5", "--depth", "1" }, duFakeSource(ties)));
    if (tied) {
        const JsonValue& tiedRoot = tied->get("roots")->arrVal[0];
        for (std::size_t i = 0; i < 5; ++i) {
            char want[8];
            std::snprintf(want, sizeof(want), "t/d%02d", static_cast<int>(i));
            CHECK(duPath(duChild(tiedRoot, i)) == want);
        }
    }

    // Two roots: separate trees, summed totals, listed in the order given.
    dirs["s"] = duListing({ duFile("s1", 7, 512) });
    auto two = duJson(runDu({ "s", "r" }, duFakeSource(dirs)));
    if (two) {
        CHECK(duPath(&two->get("roots")->arrVal[0]) == "s" && duPath(&two->get("roots")->arrVal[1]) == "r");
        CHECK(duInt(two->get("totals"), "logicalBytes") == 1167 && duInt(two->get("totals"), "files") == 5);
    }
}

void duHardlinksCountOnce()
{
    // x and y are one file (id 5). The link in the directory that sorts first is kept, whichever
    // order the listings come in.
    DuFakeDirs dirs{
        { "r", duListing({ duDir("b"), duDir("a") }) },
        { "r/a", duListing({ duFile("k", 7, 512, 0, 0), duFile("x", 100, 4096, 0, 5) }) },
        { "r/b", duListing({ duFile("y", 100, 4096, 0, 5), duFile("z", 7, 512, 0, 0), duFile("w", 7, 512, 0, 0) }) },
    };
    auto doc = duJson(runDu({ "r", "--depth", "1", "--largest-files", "9" }, duFakeSource(dirs)));
    if (doc) {
        CHECK(duInt(doc->get("totals"), "files") == 4 && duInt(doc->get("totals"), "logicalBytes") == 121);
        CHECK(duInt(doc->get("hardlinks"), "duplicateLinks") == 1 && duInt(doc->get("hardlinks"), "logicalBytesNotCounted") == 100);
        const JsonValue& root = doc->get("roots")->arrVal[0];
        CHECK(duPath(duChild(root, 0)) == "r/a" && duInt(duChild(root, 0), "files") == 2);
        CHECK(duPath(duChild(root, 1)) == "r/b" && duInt(duChild(root, 1), "files") == 2);
        const JsonValue* largest = doc->get("largestFiles");
        CHECK(largest != nullptr && largest->arrVal.size() == 4 && duPath(&largest->arrVal[0]) == "r/a/x");
    }

    // The same file ID on different volumes is two files; on one volume across roots, one.
    dirs["s"] = duListing({ duFile("x2", 100, 4096, 0, 5) });
    auto sameVolume = duJson(runDu({ "r", "s" }, duFakeSource(dirs)));
    if (sameVolume)
        CHECK(duInt(sameVolume->get("hardlinks"), "duplicateLinks") == 2 && duInt(sameVolume->get("totals"), "files") == 4);
    auto otherVolume = duJson(runDu({ "r", "s" }, duFakeSource(dirs, { { "s", 9 } })));
    if (otherVolume)
        CHECK(duInt(otherVolume->get("hardlinks"), "duplicateLinks") == 1 && duInt(otherVolume->get("totals"), "files") == 5);
}

void duFiltersByExtensionAndAge()
{
    // Now is 3,000,000 s; 2d ago is 2,827,200.
    DuFakeDirs dirs{
        { "r", duListing({ duFile("a.cpp", 10, 10, 1000000), duFile("B.CPP", 20, 20, 2900000), duFile("c.h", 30, 30, 1000000),
                           duFile("d.txt", 40, 40, 1000000), duFile("noext", 50, 50, 1000000), duFile(".cpp", 60, 60, 1000000),
                           duFile("e.tar.gz", 70, 70, 1000000), duFile("edge", 1, 1, 86399), duFile("edge2", 2, 2, 86400),
                           duFile("trail.", 4, 4, 1000000), duDir("sub") }) },
        { "r/sub", duListing({ duFile("s.Cpp", 8, 8, 1000000) }) },
    };
    DuSource source = duFakeSource(dirs);
    auto bytes = [&](std::vector<std::string_view> args) {
        args.insert(args.begin(), "r");
        auto doc = duJson(runDu(args, source));
        return doc ? duInt(doc->get("totals"), "logicalBytes") : std::int64_t{ -1 };
    };
    CHECK(bytes({}) == 10 + 20 + 30 + 40 + 50 + 60 + 70 + 1 + 2 + 4 + 8);
    CHECK(bytes({ "--ext", "cpp,.H" }) == 10 + 20 + 30 + 8);
    CHECK(bytes({ "--ext", "GZ" }) == 70);
    CHECK(bytes({ "--ext", "cpp", "--older-than", "2d" }) == 10 + 8);
    CHECK(bytes({ "--older-than", "1970-01-02" }) == 1);
    CHECK(bytes({ "--older-than", "1970-01-01" }) == 0);
    CHECK(bytes({ "--ext", "h", "--older-than", "1970-01-01" }) == 0);
    // Filters leave directories counted: only matching files add bytes.
    auto none = duJson(runDu({ "r", "--ext", "zzz" }, source));
    CHECK(none && duInt(none->get("totals"), "files") == 0 && duInt(none->get("totals"), "dirs") == 1);
    CHECK(bytes({ "--ext", "cpp", "--ext", "h" }) == 10 + 20 + 30 + 8);
}

// The newestModified of the node named path in a parsed report, "<missing>" when there is none.
std::string duNewest(const JsonValue& root, std::string_view path)
{
    std::vector<const JsonValue*> stack{ &root };
    while (!stack.empty()) {
        const JsonValue* node = stack.back();
        stack.pop_back();
        if (node->get("path") != nullptr && node->get("path")->strOr() == path) {
            const JsonValue* member = node->get("newestModified");
            return member == nullptr ? "<missing>" : member->isNull() ? "null"
                                                                      : std::string(member->strOr());
        }
        if (const JsonValue* children = node->get("children"))
            for (const JsonValue& child : children->arrVal)
                stack.push_back(&child);
    }
    return "<missing>";
}

void duReportsNewestFileTimePerFolder()
{
    // 1,000,000,000 s is 2001-09-09T01:46:40Z. A directory's own time (the 9e9 on "a") is not a
    // file's.
    DuEntry dirA = duDir("a");
    dirA.mtime = 9000000000;
    DuFakeDirs dirs{
        { "r", duListing({ dirA, duDir("b"), duDir("e"), duFile("r1", 10, 10, 1000000000) }) },
        { "r/a", duListing({ duFile("a1", 1, 1, 1000000500), duFile("a2", 1, 1, 1000000300) }) },
        { "r/b", duListing({ duDir("c") }) },
        { "r/b/c", duListing({ duFile("c1", 1, 1, 1000000900), duFile("c2", 1, 1, 86399) }) },
        { "r/e", duListing({}) },
    };
    DuSource source = duFakeSource(dirs);
    auto doc = duJson(runDu({ "r", "--depth", "3", "--top", "100" }, source));
    if (doc) {
        const JsonValue& roots = doc->get("roots")->arrVal[0];
        CHECK(duNewest(roots, "r") == "2001-09-09T02:01:40Z");     // c1, two levels down
        CHECK(duNewest(roots, "r/a") == "2001-09-09T01:55:00Z");
        CHECK(duNewest(roots, "r/b") == "2001-09-09T02:01:40Z");   // nested propagation
        CHECK(duNewest(roots, "r/b/c") == "2001-09-09T02:01:40Z");
        CHECK(duNewest(roots, "r/e") == "null");                   // no file: no time
    }
    // The root's own file is the newest of a folder whose subdirectories are older.
    DuFakeDirs top{ { "t", duListing({ duDir("o"), duFile("n", 1, 1, 1000000000) }) }, { "t/o", duListing({ duFile("f", 1, 1, 951868799) }) } };
    auto topDoc = duJson(runDu({ "t", "--depth", "2" }, duFakeSource(top)));
    CHECK(topDoc && duNewest(topDoc->get("roots")->arrVal[0], "t") == "2001-09-09T01:46:40Z");
    CHECK(topDoc && duNewest(topDoc->get("roots")->arrVal[0], "t/o") == "2000-02-29T23:59:59Z");
    // A file a filter drops is not a file the folder holds: only c2 (86399 s) survives here.
    auto old = duJson(runDu({ "r", "--depth", "3", "--top", "100", "--older-than", "1970-01-02" }, source));
    CHECK(old && duNewest(old->get("roots")->arrVal[0], "r") == "1970-01-01T23:59:59Z");
    CHECK(old && duNewest(old->get("roots")->arrVal[0], "r/a") == "null");
    // Text output: a date column, a dash for a folder with no file.
    Result text = runDu({ "r", "--depth", "3", "--top", "100", "--text" }, source);
    CHECK(text.out.starts_with("  ALLOCATED     LOGICAL     FILES  NEWEST      PATH\n"));
    CHECK(text.out.find("  2001-09-09  r\n") != std::string::npos);
    CHECK(text.out.find("  -" + std::string(13, ' ') + "r/e\n") != std::string::npos);
}

void duLargestFilesAndByExtension()
{
    DuFakeDirs dirs{
        { "r", duListing({ duDir("b"), duDir("a"), duFile("huge.txt", 900, 1000), duFile("noext", 1, 1), duFile("x.TXT", 3, 8) }) },
        { "r/a", duListing({ duFile("big.bin", 500, 512) }) },
        { "r/b", duListing({ duFile("same.bin", 500, 512) }) },
    };
    DuSource source = duFakeSource(dirs);
    auto cut = duJson(runDu({ "r", "--largest-files", "3" }, source));
    if (cut) {
        const JsonValue* largest = cut->get("largestFiles");
        CHECK(largest != nullptr && largest->arrVal.size() == 3);
        if (largest != nullptr && largest->arrVal.size() == 3) {
            // Equal sizes order by directory then listing order, not by thread timing.
            CHECK(duPath(&largest->arrVal[0]) == "r/huge.txt");
            CHECK(duPath(&largest->arrVal[1]) == "r/a/big.bin" && duPath(&largest->arrVal[2]) == "r/b/same.bin");
            CHECK(duInt(&largest->arrVal[0], "logicalBytes") == 900 && duInt(&largest->arrVal[0], "allocatedBytes") == 1000);
        }
        CHECK(duInt(cut.operator->(), "filesCounted") == 5 && cut->get("truncated")->boolOr(false) == true);
    }
    // --largest-files ranks by --sort (allocated vs logical), not always logical.
    DuFakeDirs sparse{ { "s", duListing({ duFile("sparse.bin", 10000, 0), duFile("dense.bin", 100, 4096) }) } };
    DuSource sparseSrc = duFakeSource(sparse);
    auto byAlloc = duJson(runDu({ "s", "--largest-files", "1", "--sort", "allocated" }, sparseSrc));
    auto byLogic = duJson(runDu({ "s", "--largest-files", "1", "--sort", "logical" }, sparseSrc));
    CHECK(byAlloc && duPath(&byAlloc->get("largestFiles")->arrVal[0]) == "s/dense.bin");
    CHECK(byLogic && duPath(&byLogic->get("largestFiles")->arrVal[0]) == "s/sparse.bin");
    auto all = duJson(runDu({ "r", "--largest-files", "10" }, source));
    CHECK(all && all->get("largestFiles")->arrVal.size() == 5 && all->get("truncated")->boolOr(true) == false);
    auto off = duJson(runDu({ "r" }, source));
    CHECK(off && off->get("largestFiles") == nullptr && off->get("byExt") == nullptr);

    auto exts = duJson(runDu({ "r", "--by-ext", "--sort", "logical" }, source));
    if (exts) {
        const JsonValue* rows = exts->get("byExt");
        CHECK(rows != nullptr && rows->arrVal.size() == 3 && duInt(exts.operator->(), "byExtOmitted") == 0);
        if (rows != nullptr && rows->arrVal.size() == 3) {
            CHECK(rows->arrVal[0].get("ext")->strOr() == ".bin" && duInt(&rows->arrVal[0], "files") == 2 && duInt(&rows->arrVal[0], "logicalBytes") == 1000);
            CHECK(rows->arrVal[1].get("ext")->strOr() == ".txt" && duInt(&rows->arrVal[1], "files") == 2 && duInt(&rows->arrVal[1], "logicalBytes") == 903);
            CHECK(rows->arrVal[2].get("ext")->strOr() == "(none)" && duInt(&rows->arrVal[2], "files") == 1);
        }
    }
    auto topExts = duJson(runDu({ "r", "--by-ext", "--top", "2" }, source));
    CHECK(topExts && topExts->get("byExt")->arrVal.size() == 2 && duInt(topExts.operator->(), "byExtOmitted") == 1 &&
          topExts->get("truncated")->boolOr(false) == true);
}

void duPartialScansAreNeverSilent()
{
    DuFakeDirs dirs;
    std::vector<DuEntry> entries;
    for (int i = 0; i < 25; ++i) {
        char name[8];
        std::snprintf(name, sizeof(name), "d%02d", i);
        entries.push_back(duDir(name));
        dirs[std::string("r/") + name] = duDenied();
        entries.push_back(duLink(std::string("l") + name));
    }
    entries.push_back(duDir("broken"));
    entries.push_back(duFile("ok", 5, 5));
    dirs["r"] = duListing(entries);
    dirs["r/broken"].status = DuListing::Status::Failed;
    dirs["r/broken"].message = "boom";
    dirs["r/broken"].entries.push_back(duFile("half", 3, 3));
    DuSource source = duFakeSource(dirs);

    Result r = runDu({ "r", "--top", "100" }, source);
    CHECK(r.code == 0);
    CHECK(r.err == "forge du: partial result: 25 directories denied access, 1 failed\n");
    auto doc = duJson(r);
    if (doc) {
        CHECK(duInt(doc.operator->(), "accessDeniedCount") == 25 && doc->get("accessDenied")->arrVal.size() == 20);
        CHECK(doc->get("accessDenied")->arrVal[0].strOr() == "r/d00" && doc->get("accessDenied")->arrVal[19].strOr() == "r/d19");
        CHECK(duInt(doc.operator->(), "errorCount") == 1 && doc->get("errors")->arrVal[0].get("message")->strOr() == "boom");
        CHECK(doc->get("errors")->arrVal[0].get("path")->strOr() == "r/broken");
        CHECK(duInt(doc->get("reparsePoints"), "count") == 25 && doc->get("reparsePoints")->get("sample")->arrVal.size() == 20);
        CHECK(doc->get("complete")->boolOr(true) == false && doc->get("truncated")->boolOr(false) == true);
        // What a failed listing did read is counted; denied directories add nothing but are still
        // directories.
        CHECK(duInt(doc->get("totals"), "files") == 2 && duInt(doc->get("totals"), "dirs") == 26);
    }
    Result text = runDu({ "r", "--text" }, source);
    CHECK(text.out.find("PARTIAL: 25 directories denied access:") != std::string::npos);
    CHECK(text.out.find("PARTIAL: 1 directories failed:") != std::string::npos);
    CHECK(text.out.find("r/broken: boom") != std::string::npos);
    // When only issue samples are capped (--top keeps every child), --text says so accurately.
    Result sampleOnlyText = runDu({ "r", "--top", "100", "--text" }, source);
    CHECK(sampleOnlyText.out.find("truncated: issue samples were capped") != std::string::npos);
    // Resolved-path overlap check catches aliases that differ lexically (e.g. "." vs absolute
    // path).
    DuSource aliasSrc = source;
    aliasSrc.openRoot = [&](const std::string& p) -> std::expected<DuRoot, std::string> {
        if (p == "alias")
            return DuRoot{ "r/d00", 1 };
        return DuRoot{ p, 1 };
    };
    Result resolvedOverlap = runDu({ "r", "alias" }, aliasSrc);
    CHECK(resolvedOverlap.code == 2 && resolvedOverlap.err.find("overlap") != std::string::npos);

    // A clean scan says so.
    DuFakeDirs clean = duSampleTree();
    Result ok = runDu({ "r" }, duFakeSource(clean));
    CHECK(ok.err.empty() && ok.out.find("\"complete\":true") != std::string::npos && ok.out.find("\"accessDeniedCount\":0") != std::string::npos);

    // One failed listing alone makes the result incomplete.
    DuFakeDirs failedOnly = duSampleTree();
    failedOnly["r/a"].status = DuListing::Status::Failed;
    failedOnly["r/a"].message = "io";
    Result failed = runDu({ "r" }, duFakeSource(failedOnly));
    CHECK(failed.err == "forge du: partial result: 0 directories denied access, 1 failed\n");
    CHECK(failed.out.find("\"complete\":false") != std::string::npos);

    // Exactly the sample limit of reparse points is shown whole, not marked cut.
    DuFakeDirs links;
    std::vector<DuEntry> linkEntries;
    for (int i = 0; i < 20; ++i)
        linkEntries.push_back(duLink("l" + std::to_string(i)));
    links["r"] = duListing(linkEntries);
    auto exact = duJson(runDu({ "r" }, duFakeSource(links)));
    CHECK(exact && exact->get("truncated")->boolOr(true) == false && exact->get("reparsePoints")->get("sample")->arrVal.size() == 20);
}

// 6 x 6 x 8 files with a file ID per (size, name) so many links collide across directories.
void duOutputIsIndependentOfThreadCount()
{
    DuFakeDirs dirs;
    std::vector<DuEntry> top;
    unsigned seed = 12345;
    auto next = [&] { return seed = seed * 1103515245u + 12345u; };
    for (int a = 0; a < 6; ++a) {
        std::string aName = "a" + std::to_string(a);
        top.push_back(duDir(aName));
        std::vector<DuEntry> mid;
        for (int b = 0; b < 6; ++b) {
            std::string bName = "b" + std::to_string(b);
            mid.push_back(duDir(bName));
            std::vector<DuEntry> leaf;
            for (int f = 0; f < 8; ++f) {
                std::uint64_t id = (next() >> 16) % 40 + 1;
                leaf.push_back(duFile("f" + std::to_string(f) + (f % 3 == 0 ? ".cpp" : f % 3 == 1 ? ".h"
                                                                                                  : ""),
                                      id * 37 % 1000 + 1, id * 37 % 1000 + 512, 0, id));
            }
            dirs["r/" + aName + "/" + bName] = duListing(leaf);
        }
        dirs["r/" + aName] = duListing(mid);
    }
    dirs["r"] = duListing(top);
    DuSource source = duFakeSource(dirs);
    std::string reference;
    for (std::string_view threads : { "1", "2", "4", "4", "3" }) {
        Result r = runDu({ "r", "--jobs", threads, "--depth", "3", "--top", "5", "--largest-files", "12", "--by-ext" }, source);
        CHECK(r.code == 0 && r.err.empty());
        if (reference.empty())
            reference = r.out;
        CHECK(r.out == reference);
    }
    auto doc = parseJson(reference);
    // The input really had links to deduplicate and files to count.
    CHECK(doc && duInt(doc->get("hardlinks"), "duplicateLinks") > 0 && duInt(doc->get("totals"), "files") > 0);
    CHECK(doc && duInt(doc->get("totals"), "files") + duInt(doc->get("hardlinks"), "duplicateLinks") == 6 * 6 * 8);
}

void duTextAndPrettyRenderings()
{
    DuFakeDirs dirs = duSampleTree();
    DuSource source = duFakeSource(dirs);
    Result text = runDu({ "r", "--text", "--largest-files", "1", "--by-ext", "--top", "1" }, source);
    CHECK(text.code == 0 && text.out.starts_with("  ALLOCATED     LOGICAL     FILES  NEWEST      PATH\n"));
    CHECK(text.out.find("16.0 KiB") != std::string::npos && text.out.find("1.1 KiB") != std::string::npos);
    CHECK(text.out.find("  r/a\n") != std::string::npos);
    CHECK(text.out.find("... 1 more directories") != std::string::npos);
    CHECK(text.out.find("4 files, 3 directories, 16.0 KiB allocated, 1.1 KiB logical") != std::string::npos);
    CHECK(text.out.find("1 links not followed:\n  r/l\n") != std::string::npos);
    CHECK(text.out.find("truncated: ") != std::string::npos);
    CHECK(text.out.find('{') == std::string::npos);

    Result compact = runDu({ "r" }, source);
    Result pretty = runDu({ "r", "--pretty" }, source);
    CHECK(pretty.code == 0 && pretty.out.starts_with("{\n  \"roots\": [\n") && pretty.out.ends_with("\n"));
    auto a = parseJson(compact.out);
    auto b = parseJson(pretty.out);
    CHECK(a && b && formatJsonValue(*a) == formatJsonValue(*b));
    CHECK(compact.out.find('\n') == compact.out.find_last_of('\n') && compact.out.back() == '\n');

    // --depth 32 nests deepest; it must still parse back through --pretty's own parser.
    DuFakeDirs chain;
    std::string path = "c";
    for (int i = 0; i < 40; ++i) {
        chain[path] = duListing({ duDir("d"), duFile("f", 1, 1) });
        path += "/d";
    }
    chain[path] = duListing({});
    Result deep = runDu({ "c", "--depth", "32", "--pretty" }, duFakeSource(chain));
    CHECK(deep.code == 0 && parseJson(deep.out).has_value());
}

#ifdef _WIN32
// A stdout sink for the real scanner.
Result runRealDu(std::vector<std::string_view> args)
{
    Result result;
    result.code = duCommand(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString });
    return result;
}

void duLiveWindowsTree()
{
    std::string base = makeTempDir();
    std::string root = base.substr(0, base.size() - 1);
    makeDirectory(base + "a");
    makeDirectory(base + "b");
    makeDirectory(base + "denied");
    writeFixture(base + "a\\x.dat", std::string(10000, 'x'));
    CHECK(CreateHardLinkW(utf8ToUtf16(base + "a\\x2.dat").c_str(), utf8ToUtf16(base + "a\\x.dat").c_str(), nullptr) != 0);
    writeFixture(base + "b\\y.dat", std::string(20000, 'y'));
    writeFixture(base + "b\\z.txt", "hello");
    writeFixture(base + "caf\xC3\xA9-\xE6\x97\xA5\xE6\x9C\xAC.txt", "12345678");
    // A junction pointing back at the root: following it would never end.
    const std::string cmd = "C:\\Windows\\System32\\cmd.exe";
    auto junction = runProcess(cmd, std::vector<std::string>{ "/c", "mklink", "/J", base + "loop", root }, "");
    CHECK(junction.has_value() && junction->exitCode == 0);
    // A path past MAX_PATH, made and removed with the \\?\ prefix.
    std::wstring longDir = L"\\\\?\\" + utf8ToUtf16(root);
    for (int i = 0; i < 5; ++i) {
        longDir += L"\\" + std::wstring(60, L'L');
        CHECK(CreateDirectoryW(longDir.c_str(), nullptr) != 0);
    }
    HANDLE longFile = CreateFileW((longDir + L"\\deep.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(longFile != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    WriteFile(longFile, "abc", 3, &written, nullptr);
    CloseHandle(longFile);
    // Everyone is denied listing the directory (SID S-1-1-0 spelled with * so no account name is
    // needed).
    const std::string icacls = "C:\\Windows\\System32\\icacls.exe";
    auto deny = runProcess(icacls, std::vector<std::string>{ base + "denied", "/deny", "*S-1-1-0:(RD)" }, "");
    CHECK(deny.has_value() && deny->exitCode == 0);
    WIN32_FIND_DATAW probe;
    HANDLE probeHandle = FindFirstFileW(utf8ToUtf16(base + "denied\\*").c_str(), &probe);
    bool reallyDenied = probeHandle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED;
    if (probeHandle != INVALID_HANDLE_VALUE)
        FindClose(probeHandle);

    Result r = runRealDu({ root, "--depth", "1", "--largest-files", "3", "-j", "4" });
    CHECK(r.code == 0);
    auto doc = parseJson(r.out);
    CHECK(doc.has_value());
    if (doc) {
        const JsonValue* totals = doc->get("totals");
        // x.dat once (its second link is a duplicate), y.dat, z.txt, the Unicode file, deep.txt.
        CHECK(duInt(totals, "files") == 5);
        CHECK(duInt(totals, "logicalBytes") == 10000 + 20000 + 5 + 8 + 3);
        CHECK(duInt(totals, "dirs") == 3 + 5);
        CHECK(duInt(totals, "allocatedBytes") >= 30000 && duInt(totals, "allocatedBytes") < 30000 + 5 * 65536);
        CHECK(duInt(doc->get("hardlinks"), "duplicateLinks") == 1 && duInt(doc->get("hardlinks"), "logicalBytesNotCounted") == 10000);
        CHECK(duInt(doc->get("reparsePoints"), "count") == 1);
        CHECK(doc->get("reparsePoints")->get("sample")->arrVal[0].get("path")->strOr() == slashes(root) + "/loop");
        const JsonValue* largest = doc->get("largestFiles");
        CHECK(largest != nullptr && largest->arrVal.size() == 3);
        if (largest != nullptr && largest->arrVal.size() == 3) {
            CHECK(largest->arrVal[0].get("path")->strOr().ends_with("/b/y.dat"));
            CHECK(largest->arrVal[1].get("path")->strOr().ends_with("/a/x.dat"));
            CHECK(largest->arrVal[2].get("path")->strOr().ends_with("-\xE6\x97\xA5\xE6\x9C\xAC.txt"));
        }
        if (reallyDenied)
            CHECK(duInt(doc.operator->(), "accessDeniedCount") == 1 && doc->get("complete")->boolOr(true) == false);
        else
            CHECK(duInt(doc.operator->(), "accessDeniedCount") == 0);
    }
    Result again = runRealDu({ root, "--depth", "1", "--largest-files", "3", "--jobs", "1" });
    CHECK(again.out == r.out);
    // The files were written just now: a far-future cutoff keeps all five, "1d ago" none (the
    // FILETIME-to-Unix conversion).
    auto future = parseJson(runRealDu({ root, "--older-than", "2100-01-01" }).out);
    CHECK(future && duInt(future->get("totals"), "files") == 5);
    auto recent = parseJson(runRealDu({ root, "--older-than", "1d" }).out);
    CHECK(recent && duInt(recent->get("totals"), "files") == 0);
    Result unicode = runRealDu({ root, "--largest-files", "20" });
    CHECK(unicode.out.find("caf\xC3\xA9-\xE6\x97\xA5\xE6\x9C\xAC.txt") != std::string::npos);
    Result longRun = runRealDu({ root, "--depth", "6" });
    CHECK(longRun.out.find(std::string(60, 'L')) != std::string::npos);

    Result noSuch = runRealDu({ root + "\\nosuch" });
    CHECK(noSuch.code == 1 && noSuch.err.find("forge du: ") == 0 && noSuch.err.find("nosuch") != std::string::npos);
    Result aFile = runRealDu({ base + "a\\x.dat" });
    CHECK(aFile.code == 1 && aFile.err.find("not a directory") != std::string::npos);

    (void)runProcess(icacls, std::vector<std::string>{ base + "denied", "/remove:d", "*S-1-1-0" }, "");
    std::error_code ignored;
    std::filesystem::remove_all(std::filesystem::path(L"\\\\?\\" + utf8ToUtf16(root) + L"\\" + std::wstring(60, L'L')), ignored);
    removeAll(base);
}

// Sets path's last-write time to unixSeconds.
void duSetWriteTime(const std::string& path, std::int64_t unixSeconds)
{
    HANDLE file = CreateFileW(utf8ToUtf16(path).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(file != INVALID_HANDLE_VALUE);
    ULARGE_INTEGER ticks;
    ticks.QuadPart = static_cast<ULONGLONG>(unixSeconds + 11644473600LL) * 10000000ULL;
    FILETIME time{ ticks.LowPart, ticks.HighPart };
    CHECK(SetFileTime(file, nullptr, nullptr, &time) != 0);
    CloseHandle(file);
}

// The FILETIME-to-ISO path on real files: times set with SetFileTime come back per folder.
void duLiveNewestFileTime()
{
    std::string base = makeTempDir();
    std::string root = base.substr(0, base.size() - 1);
    makeDirectory(base + "a");
    makeDirectory(base + "a\\sub");
    makeDirectory(base + "e");
    writeFixture(base + "a\\old.txt", "o");
    writeFixture(base + "a\\sub\\new.txt", "n");
    writeFixture(base + "top.txt", "t");
    duSetWriteTime(base + "a\\old.txt", 1000000000);    // 2001-09-09T01:46:40Z
    duSetWriteTime(base + "a\\sub\\new.txt", 1500000000); // 2017-07-14T02:40:00Z
    duSetWriteTime(base + "top.txt", 1200000000);      // 2008-01-10T21:20:00Z
    auto doc = parseJson(runRealDu({ root, "--depth", "3" }).out);
    CHECK(doc.has_value());
    if (doc) {
        const JsonValue& tree = doc->get("roots")->arrVal[0];
        std::string slashed = slashes(root);
        CHECK(duNewest(tree, slashed) == "2017-07-14T02:40:00Z");
        CHECK(duNewest(tree, slashed + "/a") == "2017-07-14T02:40:00Z");
        CHECK(duNewest(tree, slashed + "/a/sub") == "2017-07-14T02:40:00Z");
        CHECK(duNewest(tree, slashed + "/e") == "null");
    }
    removeAll(base);
}
#endif
} // namespace

int runDuTests()
{
    int before = checks, failedBefore = failures;
    duSizeAndCutoffParsing();
    duCliValidation();
    duTreeDepthTopAndSort();
    duHardlinksCountOnce();
    duFiltersByExtensionAndAge();
    duReportsNewestFileTimePerFolder();
    duLargestFilesAndByExtension();
    duPartialScansAreNeverSilent();
    duOutputIsIndependentOfThreadCount();
    duTextAndPrettyRenderings();
#ifdef _WIN32
    duLiveWindowsTree();
    duLiveNewestFileTime();
#endif
    std::fprintf(stderr, "du: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
