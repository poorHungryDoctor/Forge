// Tests of seek.cpp, run by tests.cpp.
#include "tests.h"

namespace {
// Where a snapshot with one volume keeps its first entry: the 40-byte header, then one 24-byte
// volume.
constexpr std::size_t seekFirstEntry = 40 + 24;

// A snapshot of paths on C:, each given a distinct file ID, with that volume's journal state.
std::expected<std::string, std::string> seekIndexOnC(const std::vector<std::string>& paths, std::uint64_t timestamp)
{
    std::vector<SeekName> names;
    for (const auto& path : paths) names.push_back({ path, names.size() + 1 });
    return makeSeekIndex(names, std::vector<SeekVolume>{ { 'C', 77, 1000 } }, timestamp);
}

// snapshot with the byte at index at replaced by value: one field damaged, everything else intact.
std::string seekDamaged(std::string snapshot, std::size_t at, char value)
{
    snapshot[at] = value;
    return snapshot;
}

void seekSnapshotsCarryFileIdsAndVolumeCheckpoints()
{
    // Two names share an ID: hard links. The D: name sorts last although it is given first.
    const std::vector<SeekName> names{ { "D:\\data\\b.txt", 9 },
                                       { "C:\\work\\a.txt", 0x0001000000000005ull },
                                       { "C:\\work\\alias.txt", 0x0001000000000005ull } };
    const std::vector<SeekVolume> volumes{ { 'C', 0x01d629ffe712f85cull, 22869759896ll }, { 'D', 5, 0 } };
    auto snapshot = makeSeekIndex(names, volumes, 99);
    CHECK(snapshot.has_value());
    if (!snapshot) return;
    auto read = readSeekIndex(*snapshot);
    CHECK(read.has_value());
    if (read) {
        CHECK(read->timestamp == 99);
        CHECK(read->volumes == volumes);
        CHECK(read->names == std::vector<SeekName>({ names[1], names[2], names[0] }));
    }
    auto found = searchSeekIndex(*snapshot, "b.txt", 5, 1);
    CHECK(found && *found == std::vector<std::string>{ "D:\\data\\b.txt" });

    // A name on a volume with no checkpoint could never be brought up to date.
    CHECK(!makeSeekIndex(names, std::vector<SeekVolume>{ volumes[0] }, 1));
    CHECK(!makeSeekIndex(names, std::vector<SeekVolume>{ volumes[0], volumes[1], volumes[0] }, 1));
    CHECK(!makeSeekIndex(names, std::vector<SeekVolume>{ { 'c', 1, 1 }, volumes[1] }, 1));
    CHECK(!makeSeekIndex(names, std::vector<SeekVolume>{ { 'C', 1, -1 }, volumes[1] }, 1));
    // One path given twice keeps the lower ID, in either order.
    for (auto ids : { std::pair<std::uint64_t, std::uint64_t>{ 7, 3 }, { 3, 7 } }) {
        auto twice = makeSeekIndex(std::vector<SeekName>{ { "C:\\x", ids.first }, { "C:\\x", ids.second } },
                                   std::vector<SeekVolume>{ volumes[0] }, 1);
        auto once = twice ? readSeekIndex(*twice) : std::expected<SeekSnapshot, std::string>(std::unexpected("not built"));
        CHECK(once && once->names.size() == 1 && once->names[0].id == 3);
    }
    // A path may spell its drive in lower case; the volume is still C.
    CHECK(makeSeekIndex(std::vector<SeekName>{ { "c:\\x", 1 } }, std::vector<SeekVolume>{ volumes[0] }, 1).has_value());

    // A format 1 snapshot has no IDs; it is refused with the way to rebuild, not searched.
    std::string old = *snapshot;
    old[7] = '1';
    auto refused = searchSeekIndex(old, "a", 5, 1);
    CHECK(!refused && refused.error().find("--index") != std::string::npos);

    // Where the first entry's path starts, read from that entry: its fourth byte is the 'w' of
    // "work".
    std::uint64_t firstPath = 0;
    std::memcpy(&firstPath, snapshot->data() + 40 + 2 * 24, sizeof(firstPath));
    CHECK(firstPath + 3 < snapshot->size() && (*snapshot)[static_cast<std::size_t>(firstPath) + 3] == 'w');
    for (auto [at, value] : { std::pair<std::size_t, char>{ 32, 27 }, // 27 volumes: more than the file holds
                              { 32, 1 },                              // one volume: D:'s entries lose theirs
                              { 40, 'c' },                            // a drive that is not A..Z
                              { 40 + 24, 'C' },                       // the second volume repeats the first
                              { 40 + 16 + 7, '\x80' },                // a negative checkpoint
                              // D: becomes E:, a valid table, but D:'s entry is then on no volume
                              // in it.
                              { 40 + 24, 'E' },
                              // Entries are in path order, which catching up relies on to find what
                              // is below a directory by bisection. "work" becomes `zork`, after the
                              // next path.
                              { static_cast<std::size_t>(firstPath) + 3, 'z' } }) {
        if (at >= snapshot->size()) continue;
        std::string damaged = seekDamaged(*snapshot, at, value);
        CHECK(!searchSeekIndex(damaged, "a", 5, 1));
        CHECK(!readSeekIndex(damaged));
    }

    // Two records for C: are refused even when no entry is left without a volume: which checkpoint
    // would C: be complete up to? Above, the repeat also orphaned D:'s entry; here nothing is on
    // D:.
    auto onlyC = makeSeekIndex(std::vector<SeekName>{ names[1] }, volumes, 1);
    CHECK(onlyC && searchSeekIndex(*onlyC, "a", 5, 1) && !searchSeekIndex(seekDamaged(*onlyC, 40 + 24, 'C'), "a", 5, 1));

    // Cut short at every length, each copy ending at an inaccessible page: a count or offset
    // believed before it is checked against the size reads past the end and crashes the tests.
    for (std::size_t length = 0; length < snapshot->size(); ++length) {
        GuardedBuffer cut(std::string_view(*snapshot).substr(0, length));
        CHECK(!searchSeekIndex(cut.bytes(), "a", 5, 1));
        CHECK(!readSeekIndex(cut.bytes()));
    }
}

// A filesystem on C: reduced to what forge seek indexes: names with file IDs, directories, hard
// links, and directories whose contents the user may not list. Every operation records the IDs an
// NTFS journal would report for it, and no others: renaming a directory touches that directory, not
// what is inside it. listing() is what a fresh index would hold, so it is the reference that
// applySeekChanges on an older listing must reproduce.
struct SeekModel {
    std::map<std::string, std::uint64_t> paths; // every name, files and directories alike
    std::set<std::uint64_t> directories;
    std::set<std::uint64_t> denied; // directories whose contents are not listable
    std::vector<SeekChange> touched;
    std::uint64_t nextId = 100;

    static bool under(std::string_view path, std::string_view directory)
    {
        return path.size() > directory.size() && path.starts_with(directory) && path[directory.size()] == '\\';
    }

    // Whether no directory above path refuses listing. The name of a denied directory is itself
    // visible.
    bool visible(std::string_view path) const
    {
        for (const auto& [other, id] : paths)
            if (denied.contains(id) && under(path, other)) return false;
        return true;
    }

    std::uint64_t create(const std::string& path, bool directory = false)
    {
        std::uint64_t id = nextId++;
        paths[path] = id;
        if (directory) directories.insert(id);
        touched.push_back({ id, false });
        return id;
    }

    void link(const std::string& existing, const std::string& added)
    {
        paths[added] = paths.at(existing);
        touched.push_back({ paths.at(existing), false });
    }

    // Removes one name; a directory takes everything inside it along, each with its own record.
    void remove(const std::string& path)
    {
        std::vector<std::string> inside;
        for (const auto& [other, id] : paths)
            if (under(other, path)) inside.push_back(other);
        for (auto name = inside.rbegin(); name != inside.rend(); ++name) remove(*name);
        std::uint64_t id = paths.at(path);
        touched.push_back({ id, false });
        paths.erase(path);
        directories.erase(id);
        denied.erase(id);
    }

    // Moves one name; what is inside a directory moves with it and is not recorded.
    void rename(const std::string& from, const std::string& to)
    {
        if (paths.contains(to)) remove(to);
        std::map<std::string, std::uint64_t> moved;
        for (const auto& [other, id] : paths)
            if (other == from || under(other, from)) moved[to + other.substr(from.size())] = id;
        std::erase_if(paths, [&](const auto& item) { return item.first == from || under(item.first, from); });
        paths.insert(moved.begin(), moved.end());
        touched.push_back({ paths.at(to), false });
    }

    // A permission change on a directory: the journal reports it as a security change.
    void setDenied(const std::string& directory, bool refuse)
    {
        std::uint64_t id = paths.at(directory);
        if (refuse) denied.insert(id);
        else denied.erase(id);
        touched.push_back({ id, true });
    }

    std::vector<SeekName> listing() const
    {
        std::vector<SeekName> names;
        for (const auto& [path, id] : paths)
            if (visible(path)) names.push_back({ path, id });
        return names;
    }

    std::optional<SeekResolved> resolve(std::uint64_t id) const
    {
        SeekResolved resolved{ {}, directories.contains(id) };
        for (const auto& [path, other] : paths)
            if (other == id && visible(path)) resolved.paths.push_back(path);
        if (resolved.paths.empty()) return std::nullopt;
        return resolved;
    }

    std::vector<SeekName> walk(std::string_view directory) const
    {
        std::vector<SeekName> names;
        for (const auto& [path, id] : paths)
            if (under(path, directory) && visible(path)) names.push_back({ path, id });
        return names;
    }

    // The listing before `change`, brought up to date with only the IDs `change` touched.
    std::vector<SeekName> caughtUp(const std::function<void(SeekModel&)>& change)
    {
        std::vector<SeekName> before = listing();
        touched.clear();
        change(*this);
        return applySeekChanges('C', before, touched, [&](std::uint64_t id) { return resolve(id); }, [&](std::string_view directory) { return walk(directory); });
    }
};

// C:\work with two files and a subdirectory, C:\workshop beside it (a name that only shares a
// prefix with C:\work), and C:\other.
SeekModel seekModelFixture()
{
    SeekModel model;
    model.create("C:\\work", true);
    model.create("C:\\work\\a.txt");
    model.create("C:\\work\\b.txt");
    model.create("C:\\work\\sub", true);
    model.create("C:\\work\\sub\\deep.txt");
    model.create("C:\\workshop", true);
    model.create("C:\\workshop\\tool.txt");
    model.create("C:\\other", true);
    model.create("C:\\other\\c.txt");
    return model;
}

void seekChangesBringAnOldListingUpToDate()
{
    // Each case changes the fixture; the old listing plus the touched IDs must give the new
    // listing.
    const std::vector<std::pair<const char*, std::function<void(SeekModel&)>>> cases{
        { "nothing touched", [](SeekModel&) {} },
        { "file created", [](SeekModel& m) { m.create("C:\\work\\new.txt"); } },
        { "file deleted", [](SeekModel& m) { m.remove("C:\\work\\a.txt"); } },
        { "file deleted and its name reused by a new file",
          [](SeekModel& m) {
              m.remove("C:\\work\\a.txt");
              m.create("C:\\work\\a.txt");
          } },
        { "file created and deleted again",
          [](SeekModel& m) {
              m.create("C:\\work\\temp.txt");
              m.remove("C:\\work\\temp.txt");
          } },
        { "file renamed", [](SeekModel& m) { m.rename("C:\\work\\a.txt", "C:\\other\\z.txt"); } },
        { "file renamed over another", [](SeekModel& m) { m.rename("C:\\work\\a.txt", "C:\\work\\b.txt"); } },
        { "file renamed by case only", [](SeekModel& m) { m.rename("C:\\work\\a.txt", "C:\\work\\A.txt"); } },
        { "hard link added", [](SeekModel& m) { m.link("C:\\work\\a.txt", "C:\\other\\alias.txt"); } },
        { "hard link removed, the other name stays",
          [](SeekModel& m) {
              m.link("C:\\work\\a.txt", "C:\\other\\alias.txt");
              m.remove("C:\\work\\a.txt");
          } },
        { "directory renamed: what is inside follows, C:\\workshop does not",
          [](SeekModel& m) { m.rename("C:\\work", "C:\\moved"); } },
        { "directory moved into another", [](SeekModel& m) { m.rename("C:\\work", "C:\\other\\work"); } },
        { "two directories swap names",
          [](SeekModel& m) {
              m.rename("C:\\work", "C:\\temp");
              m.rename("C:\\other", "C:\\work");
              m.rename("C:\\temp", "C:\\other");
          } },
        { "directory and a directory inside it both renamed",
          [](SeekModel& m) {
              m.rename("C:\\work\\sub", "C:\\work\\inner");
              m.rename("C:\\work", "C:\\outer");
          } },
        { "directory moved out, then its old parent deleted",
          [](SeekModel& m) {
              m.rename("C:\\work\\sub", "C:\\other\\sub");
              m.remove("C:\\work");
          } },
        { "directory deleted with everything in it", [](SeekModel& m) { m.remove("C:\\work"); } },
        { "directory deleted and a new one made under its name",
          [](SeekModel& m) {
              m.remove("C:\\work");
              m.create("C:\\work", true);
              m.create("C:\\work\\fresh.txt");
          } },
        { "directory created with files in it",
          [](SeekModel& m) {
              m.create("C:\\made", true);
              m.create("C:\\made\\one.txt");
              m.create("C:\\made\\inner", true);
              m.create("C:\\made\\inner\\two.txt");
          } },
        { "directory made unlistable: its contents leave the listing, its name stays",
          [](SeekModel& m) { m.setDenied("C:\\work", true); } },
        { "file created inside an unlistable directory",
          [](SeekModel& m) {
              m.setDenied("C:\\work", true);
              m.create("C:\\work\\hidden.txt");
          } },
        { "renamed directory made unlistable",
          [](SeekModel& m) {
              m.rename("C:\\work", "C:\\moved");
              m.setDenied("C:\\moved", true);
          } },
        { "directory made unlistable, then renamed: the earlier record still asks for the walk",
          [](SeekModel& m) {
              m.setDenied("C:\\work", true);
              m.rename("C:\\work", "C:\\moved");
          } },
        { "directory moved into an unlistable one: it and its contents leave with no record for the contents",
          [](SeekModel& m) {
              m.setDenied("C:\\other", true);
              m.rename("C:\\work", "C:\\other\\work");
          } },
    };
    for (const auto& [name, change] : cases) {
        SeekModel model = seekModelFixture();
        auto result = model.caughtUp(change);
        if (result != model.listing()) std::fprintf(stderr, "seek changes: %s\n", name);
        CHECK(result == model.listing());
    }

    // Contents nobody could list before appear without any record of their own when the directory
    // becomes listable: only a walk can find them.
    SeekModel hidden = seekModelFixture();
    hidden.setDenied("C:\\work", true);
    CHECK(hidden.listing().size() == 5); // C:\work, C:\workshop and its file, C:\other and its file
    auto revealed = hidden.caughtUp([](SeekModel& m) { m.setDenied("C:\\work", false); });
    CHECK(revealed == hidden.listing());
    CHECK(revealed.size() == 9);

    // A directory that was never listed arrives where it can be: the record is its rename, and
    // nothing says what it holds.
    SeekModel arriving = seekModelFixture();
    arriving.setDenied("C:\\work", true);
    auto arrived = arriving.caughtUp([](SeekModel& m) { m.rename("C:\\work\\sub", "C:\\sub"); });
    CHECK(arrived == arriving.listing());
    CHECK(std::any_of(arrived.begin(), arrived.end(), [](const SeekName& name) { return name.path == "C:\\sub\\deep.txt"; }));
    // The same arrival beside a D: name that happens to carry the directory's ID: the directory is
    // still new to C:, so it is still walked.
    SeekModel beside = seekModelFixture();
    beside.setDenied("C:\\work", true);
    std::vector<SeekName> besideBefore = beside.listing();
    besideBefore.push_back({ "D:\\elsewhere", beside.paths.at("C:\\work\\sub") });
    beside.touched.clear();
    beside.rename("C:\\work\\sub", "C:\\sub");
    auto besideAfter = applySeekChanges('C', besideBefore, beside.touched, [&](std::uint64_t id) { return beside.resolve(id); }, [&](std::string_view directory) { return beside.walk(directory); });
    CHECK(std::any_of(besideAfter.begin(), besideAfter.end(), [](const SeekName& name) { return name.path == "C:\\sub\\deep.txt"; }));

    // A new directory holding a new directory is walked once, from the top: the walk already sees
    // inside.
    SeekModel nested = seekModelFixture();
    std::vector<SeekName> nestedBefore = nested.listing();
    nested.touched.clear();
    nested.create("C:\\made", true);
    nested.create("C:\\made\\inner", true);
    nested.create("C:\\made\\inner\\two.txt");
    nested.create("C:\\other\\lone.txt"); // a new file is not a directory: nothing to walk
    std::vector<std::string> walks;
    auto walkedOnce = applySeekChanges('C', nestedBefore, nested.touched, [&](std::uint64_t id) { return nested.resolve(id); }, [&](std::string_view directory) {
                                           walks.emplace_back(directory);
                                           return nested.walk(directory); });
    CHECK(walkedOnce == nested.listing());
    CHECK(walks == std::vector<std::string>{ "C:\\made" });

    // Only what a change reaches is handed over for replacement: nothing for a new file, and for a
    // renamed directory itself and the three names below it, not C:\workshop beside it.
    auto affectedBy = [](const std::function<void(SeekModel&)>& change) {
        SeekModel m = seekModelFixture();
        std::vector<SeekName> old = m.listing();
        m.touched.clear();
        change(m);
        SeekCatchUp catchUp('C', m.touched, [&](std::uint64_t id) { return m.resolve(id); });
        for (const auto& name : old) catchUp.note(name.path, name.id);
        catchUp.seal();
        std::vector<std::string> affected;
        for (const auto& name : old)
            if (catchUp.affects(name.path, name.id)) affected.push_back(name.path);
        return affected;
    };
    CHECK(affectedBy([](SeekModel& m) { m.create("C:\\work\\new.txt"); }).empty());
    CHECK(affectedBy([](SeekModel& m) { m.rename("C:\\work\\sub", "C:\\work\\inner"); }) ==
          std::vector<std::string>({ "C:\\work\\sub", "C:\\work\\sub\\deep.txt" }));
    CHECK(affectedBy([](SeekModel& m) { m.rename("C:\\work", "C:\\moved"); }) ==
          std::vector<std::string>({ "C:\\work", "C:\\work\\a.txt", "C:\\work\\b.txt", "C:\\work\\sub", "C:\\work\\sub\\deep.txt" }));
    CHECK(affectedBy([](SeekModel& m) { m.setDenied("C:\\other", true); }) == std::vector<std::string>({ "C:\\other", "C:\\other\\c.txt" }));

    // IDs belong to a volume: a D: name with the ID of a deleted C: file is not that file.
    SeekModel model = seekModelFixture();
    std::vector<SeekName> before = model.listing();
    before.push_back({ "D:\\work\\a.txt", model.paths.at("C:\\work\\a.txt") });
    model.touched.clear();
    model.remove("C:\\work\\a.txt");
    auto kept = applySeekChanges('C', before, model.touched, [&](std::uint64_t id) { return model.resolve(id); }, [&](std::string_view directory) { return model.walk(directory); });
    std::vector<SeekName> expected = model.listing();
    expected.push_back(before.back());
    CHECK(kept == expected);
}

// One to four random operations on the model, of every kind it has. pick(n) returns a number below
// n.
void seekRandomOperations(SeekModel& m, const std::function<std::size_t(std::size_t)>& pick)
{
    for (std::size_t operation = 0, count = 1 + pick(4); operation < count; ++operation) {
        std::vector<std::string> all, folders{ "C:" };
        for (const auto& [path, id] : m.paths) {
            all.push_back(path);
            if (m.directories.contains(id)) folders.push_back(path);
        }
        // The counter moves on every operation, so a fresh name is never one already in use.
        std::string fresh = folders[pick(folders.size())] + "\\n" + std::to_string(m.nextId++);
        std::string any = all.empty() ? "" : all[pick(all.size())];
        switch (pick(7)) {
        case 0: m.create(fresh); break;
        case 1: m.create(fresh, true); break;
        case 2:
            if (!any.empty()) m.remove(any);
            break;
        case 3: // rename or move, never into itself
            if (!any.empty() && fresh != any && !SeekModel::under(fresh, any)) m.rename(any, fresh);
            break;
        case 4: // rename over an existing file
            if (all.size() > 1) {
                std::string target = all[pick(all.size())];
                bool files = !m.directories.contains(m.paths.at(any)) && !m.directories.contains(m.paths.at(target));
                if (files && m.paths.at(any) != m.paths.at(target)) m.rename(any, target);
            }
            break;
        case 5:
            if (!any.empty() && !m.directories.contains(m.paths.at(any))) m.link(any, fresh);
            break;
        default:
            if (folders.size() > 1) {
                const std::string& folder = folders[1 + pick(folders.size() - 1)];
                m.setDenied(folder, !m.denied.contains(m.paths.at(folder)));
            }
        }
    }
}

// Random sequences of every operation the model has, from a fixed seed: after each batch the
// caught-up listing must equal the model's own. The named cases above say what is covered; this
// finds the orderings nobody thought to name.
void seekChangesMatchAFreshListingOverRandomHistories()
{
    std::mt19937 random(20261118);
    auto pick = [&](std::size_t count) { return static_cast<std::size_t>(random() % count); };
    std::size_t failures = 0, batches = 0;
    for (unsigned history = 0; history < 200; ++history) {
        SeekModel model = seekModelFixture();
        for (unsigned batch = 0; batch < 8 && failures == 0; ++batch) {
            auto result = model.caughtUp([&](SeekModel& m) {
                seekRandomOperations(m, pick);
            });
            ++batches;
            if (result != model.listing()) {
                ++failures;
                std::fprintf(stderr, "seek changes: history %u batch %u differs from a fresh listing\n", history, batch);
            }
        }
    }
    CHECK(failures == 0);
    CHECK(batches == 1600);
}

// A snapshot of the model as first listed, and an overlay that successive catch-ups extend: what a
// query keeps between runs. advance() applies a change to the model and then to the overlay, with
// the journal position the catch-up is said to have reached.
struct SeekOverlayModel {
    SeekModel model = seekModelFixture();
    std::string base = makeSeekIndex(model.listing(), std::vector<SeekVolume>{ { 'C', 7, 100 } }, 1).value();
    std::string overlay; // empty until the first catch-up
    std::int64_t reached = 100;

    bool advance(const std::function<void(SeekModel&)>& change)
    {
        model.touched.clear();
        change(model);
        reached += 10;
        std::vector<SeekVolumeChanges> volumes{ { { 'C', 7, reached }, model.touched } };
        auto next = advanceSeekOverlay(
            base, overlay, volumes, [&](char, std::uint64_t id) { return model.resolve(id); },
            [&](std::string_view directory) { return model.walk(directory); }, 2);
        if (next) overlay = *next;
        return next.has_value();
    }

    // Whether snapshot and overlay together hold exactly the model's listing, at the reached
    // checkpoint.
    bool current() const
    {
        auto read = readSeekIndex(base, overlay);
        // The snapshot was made at time 1; every overlay is stamped 2.
        return read && read->names == model.listing() && read->volumes == std::vector<SeekVolume>{ { 'C', 7, reached } } &&
               read->timestamp == (overlay.empty() ? 1u : 2u);
    }

    std::vector<std::string> search(std::string_view query) const { return searchSeekIndex(base, query, 1000, 2, overlay).value(); }
};

void seekOverlaysCarryCatchUpsBetweenQueries()
{
    SeekOverlayModel seek;
    CHECK(seek.current()); // no overlay yet: the snapshot alone
    CHECK(seek.search("new.txt").empty());

    CHECK(seek.advance([](SeekModel& m) { m.create("C:\\work\\new.txt"); }));
    CHECK(seek.current());
    CHECK(seek.search("new.txt") == std::vector<std::string>{ "C:\\work\\new.txt" });
    CHECK(searchSeekIndex(seek.base, "new.txt", 5, 1).value().empty()); // the snapshot itself is untouched

    // The second catch-up starts from the first one's overlay: a snapshot name goes, a directory
    // moves with what the first catch-up added inside it.
    CHECK(seek.advance([](SeekModel& m) {
        m.remove("C:\\work\\a.txt");
        m.rename("C:\\work", "C:\\moved");
    }));
    CHECK(seek.current());
    CHECK(seek.search("a.txt").empty());
    CHECK(seek.search("new.txt") == std::vector<std::string>{ "C:\\moved\\new.txt" });
    CHECK(seek.search("deep.txt") == std::vector<std::string>{ "C:\\moved\\sub\\deep.txt" });

    // A name only the overlay held is removed from it.
    CHECK(seek.advance([](SeekModel& m) { m.remove("C:\\moved\\new.txt"); }));
    CHECK(seek.current());
    CHECK(seek.search("new.txt").empty());

    // A snapshot entry an earlier catch-up replaced is out of the picture for good. Here C:\other
    // was renamed away and a new C:\other made; when the renamed directory moves again, the file in
    // the new C:\other must not follow it just because the snapshot once had that directory at that
    // path.
    CHECK(seek.advance([](SeekModel& m) {
        m.rename("C:\\other", "C:\\elsewhere");
        m.create("C:\\other", true);
        m.create("C:\\other\\mine.txt");
    }));
    CHECK(seek.current());
    CHECK(seek.advance([](SeekModel& m) { m.rename("C:\\elsewhere", "C:\\further"); }));
    CHECK(seek.current());
    CHECK(seek.search("mine.txt") == std::vector<std::string>{ "C:\\other\\mine.txt" });

    // A catch-up with nothing touched still moves the checkpoint.
    CHECK(seek.advance([](SeekModel&) {}));
    CHECK(seek.current());

    // Searching snapshot and overlay together gives what searching a fresh snapshot of the same
    // names gives, in the same order: the ranking does not know which of the two a name came from.
    std::mt19937 random(20261119);
    auto pick = [&](std::size_t count) { return static_cast<std::size_t>(random() % count); };
    std::size_t stale = 0, misranked = 0;
    for (unsigned history = 0; history < 60; ++history) {
        SeekOverlayModel chained;
        for (unsigned step = 0; step < 6; ++step) {
            if (!chained.advance([&](SeekModel& m) { seekRandomOperations(m, pick); }) || !chained.current()) ++stale;
            auto fresh = makeSeekIndex(chained.model.listing(), std::vector<SeekVolume>{ { 'C', 7, 0 } }, 3);
            for (std::string_view query : { "n", "txt", "work\\", "1" })
                if (!fresh || chained.search(query) != searchSeekIndex(*fresh, query, 1000, 1).value()) ++misranked;
        }
    }
    CHECK(stale == 0);
    CHECK(misranked == 0);

    // An overlay belongs to one snapshot and one set of volumes.
    auto other = makeSeekIndex(seek.model.listing(), std::vector<SeekVolume>{ { 'C', 7, 100 } }, 9);
    CHECK(other && !readSeekIndex(*other, seek.overlay) && !searchSeekIndex(*other, "a", 5, 1, seek.overlay));
    SeekModel& model = seek.model;
    auto resolve = [&](char, std::uint64_t id) { return model.resolve(id); };
    auto walk = [&](std::string_view directory) { return model.walk(directory); };
    for (const auto& volumes : { std::vector<SeekVolumeChanges>{}, // C: not caught up
                                 std::vector<SeekVolumeChanges>{ { { 'D', 7, 500 }, {} } },
                                 std::vector<SeekVolumeChanges>{ { { 'C', 7, 500 }, {} }, { { 'D', 1, 1 }, {} } },
                                 std::vector<SeekVolumeChanges>{ { { 'C', 8, 500 }, {} } },    // another journal
                                 // behind the overlay's checkpoint, though ahead of the snapshot's
                                 // 100
                                 std::vector<SeekVolumeChanges>{ { { 'C', 7, seek.reached - 1 }, {} } } })
        CHECK(!advanceSeekOverlay(seek.base, seek.overlay, volumes, resolve, walk, 4));
    const std::vector<SeekVolumeChanges> forward{ { { 'C', 7, 500 }, {} } };
    CHECK(advanceSeekOverlay(seek.base, seek.overlay, forward, resolve, walk, 4).has_value());

    // Cut short at every length, and with each byte of its header and bitmap changed: refused or,
    // where the byte is one the format does not constrain, still the size it says it is.
    for (std::size_t length = 1; length < seek.overlay.size(); ++length) {
        GuardedBuffer cut(std::string_view(seek.overlay).substr(0, length));
        CHECK(!readSeekIndex(seek.base, cut.bytes()));
        CHECK(!searchSeekIndex(seek.base, "a", 5, 1, cut.bytes()));
    }
    for (std::size_t at : { std::size_t(0), std::size_t(8), std::size_t(16), std::size_t(24), std::size_t(32) })
        CHECK(!readSeekIndex(seek.base, seekDamaged(seek.overlay, at, static_cast<char>(seek.overlay[at] ^ 1))));
    // The fixture has nine entries, so the bitmap's second byte may use one bit; the others say an
    // entry that does not exist was dropped.
    CHECK(!readSeekIndex(seek.base, seekDamaged(seek.overlay, 41, '\x02')));
    // The added names must be on the snapshot's volumes: here the overlay's own header and bitmap,
    // followed by a valid but empty snapshot of D:.
    auto onD = makeSeekIndex({}, std::vector<SeekVolume>{ { 'D', 7, 500 } }, 2);
    CHECK(onD && !readSeekIndex(seek.base, seek.overlay.substr(0, 42) + *onD));
}

void seekSnapshotsRankNamesPathsAndFuzzySubsequences()
{
    const std::vector<std::string> paths{
        "C:\\work\\forge.cpp", "C:\\work\\forge.cpp.bak", "C:\\work\\myforge.cpp",
        "C:\\work\\frameGraph.cpp", "C:\\forge.cpp\\unrelated.txt", "C:\\other\\forge.cpp",
        "C:\\work\\quarterly report.pdf", "C:\\work\\aforge.cpp.bak", "C:\\work\\xfrg.cpp"
    };
    auto snapshot = seekIndexOnC(paths, 123);
    CHECK(snapshot.has_value());
    if (!snapshot) return;
    // A substring starting earlier ranks first even in a longer name (aforge.cpp.bak, myforge.cpp).
    auto matches = searchSeekIndex(*snapshot, "FORGE.CPP", 20, 1);
    CHECK(matches.has_value());
    if (matches)
        CHECK(*matches == std::vector<std::string>({ "C:\\other\\forge.cpp", "C:\\work\\forge.cpp", "C:\\work\\forge.cpp.bak",
                                                     "C:\\work\\aforge.cpp.bak", "C:\\work\\myforge.cpp",
                                                     "C:\\forge.cpp\\unrelated.txt" }));
    auto fuzzy = searchSeekIndex(*snapshot, "frgcpp", 20, 3);
    CHECK(fuzzy.has_value());
    // Fewer skipped characters rank first even when the match starts later (xfrg.cpp skips one).
    if (fuzzy) {
        CHECK(fuzzy->size() == 8);
        CHECK(fuzzy->size() >= 2 && (*fuzzy)[0] == "C:\\work\\xfrg.cpp" && (*fuzzy)[1] == "C:\\other\\forge.cpp");
    }
    auto context = searchSeekIndex(*snapshot, "work/forge.cpp", 20, 2);
    CHECK(context.has_value());
    if (context) {
        CHECK(context->size() == 4);
        CHECK(context->front() == "C:\\work\\forge.cpp");
    }
    auto spaces = searchSeekIndex(*snapshot, "quarterly report", 20, 1);
    CHECK(spaces.has_value());
    if (spaces) CHECK(*spaces == std::vector<std::string>{ "C:\\work\\quarterly report.pdf" });
    auto absent = searchSeekIndex(*snapshot, "zzzzzz", 20, 1);
    CHECK(absent.has_value());
    if (absent) CHECK(absent->empty());
}

void seekSnapshotsRejectMalformedInputAndHaveStableParallelTopK()
{
    std::vector<std::string> paths;
    for (unsigned i = 0; i < 100000; ++i)
        paths.push_back("C:\\project" + std::to_string(i) + "\\frameGraph" + std::to_string(i % 7) + ".cpp");
    paths.push_back(paths.front());
    auto snapshot = seekIndexOnC(paths, 456);
    CHECK(snapshot.has_value());
    if (!snapshot) return;
    auto serial = searchSeekIndex(*snapshot, "frgcpp", 31, 1);
    CHECK(serial.has_value());
    if (serial) CHECK(serial->size() == 31);
    for (unsigned workers : { 2u, 4u, 8u }) {
        auto parallel = searchSeekIndex(*snapshot, "frgcpp", 31, workers);
        CHECK(parallel.has_value());
        if (serial && parallel) CHECK(*serial == *parallel);
    }
    CHECK(!searchSeekIndex(*snapshot, "", 10, 1));
    CHECK(!searchSeekIndex(*snapshot, "x", 0, 1));
    CHECK(!searchSeekIndex(*snapshot, "x", 10, 0));
    CHECK(!searchSeekIndex(*snapshot, "\xc0\x80", 10, 1));
    // The magic, the entry count, the first entry, the last payload byte, and an entry in the
    // middle of what a second worker validates.
    const std::size_t middle = seekFirstEntry + 50000 * 40;
    for (auto [at, value, workers] :
         { std::tuple<std::size_t, char, unsigned>{ 0, '?', 1 },
           { 16, '\xff', 1 },
           { seekFirstEntry, '\xff', 1 },
           { snapshot->size() - 1, '\xff', 4 },
           { middle, static_cast<char>((*snapshot)[middle] ^ '\x40'), 4 } })
        CHECK(!searchSeekIndex(seekDamaged(*snapshot, at, value), "x", 10, workers));
    CHECK(!seekIndexOnC(std::vector<std::string>{ "relative.txt" }, 1));
    CHECK(!seekIndexOnC(std::vector<std::string>{ "C:\\x\ninjected" }, 1));
    CHECK(!seekIndexOnC(std::vector<std::string>{ "C:\\\xc0\x80" }, 1));
    auto empty = seekIndexOnC({}, 1);
    CHECK(empty.has_value());
    if (empty) {
        auto result = searchSeekIndex(*empty, "anything", 10, 1);
        CHECK(result.has_value());
        if (result) CHECK(result->empty());
        empty->push_back('x');
        CHECK(!searchSeekIndex(*empty, "anything", 10, 1));
    }
#ifdef _WIN32
    auto unicode = seekIndexOnC(std::vector<std::string>{ "C:\\work\\\xc3\x89tude.txt" }, 1);
    CHECK(unicode.has_value());
    if (unicode) {
        auto result = searchSeekIndex(*unicode, "\xc3\xa9TUDE", 10, 2);
        CHECK(result.has_value());
        if (result) CHECK(result->size() == 1);
    }
    auto codePoints = seekIndexOnC(std::vector<std::string>{ "C:\\work\\\xc3\xb1\xc2\xa9.txt" }, 1);
    CHECK(codePoints.has_value());
    if (codePoints) {
        auto result = searchSeekIndex(*codePoints, "\xc3\xa9", 10, 1);
        CHECK(result.has_value());
        if (result) CHECK(result->empty());
    }
#endif
}

void seekCommandHelpErrorsAndSnapshotQueries()
{
    Result help = runForge({ "seek", "--help" });
    CHECK(help.code == 0);
    CHECK(help.out.find("--as-indexed") != std::string::npos);
    CHECK(help.err.empty());
#ifdef _WIN32
    for (auto args : { std::vector<std::string_view>{ "seek" },
                       { "seek", "--unknown" },
                       { "seek", "--index", "--watch" },
                       { "seek", "--jobs", "0", "x" },
                       { "seek", "--top", "-1", "x" },
                       { "seek", "-j", "x", "x" },
                       { "seek", "-j", "2", "--jobs", "2", "x" },
                       { "seek", "--database" },
                       { "seek", "x", "y" },
                       { "seek", "--index", "relative" } }) {
        Result result = runForge(args);
        CHECK(result.code == 2);
        CHECK(result.out.empty());
        CHECK(result.err.starts_with("forge seek:"));
    }
    std::string dir = makeTempDir();
    std::string file = dir + "index.bin";
    auto snapshot = seekIndexOnC(std::vector<std::string>{ "C:\\work\\forge.cpp" }, 123);
    CHECK(snapshot.has_value());
    if (snapshot) {
        writeFixture(file, *snapshot);
        // Every query here is --as-indexed. The fixture's checkpoint is on a journal that does not
        // exist (ID 77), and a query without it would answer that, or a missing or unreadable
        // snapshot, by listing every file on the drive to build a new one. seekNativeTests covers
        // that path with the listing confined to a scratch tree.
        Result found = runForge({ "seek", "--database", file, "--as-indexed", "frgcpp" });
        CHECK(found.code == 0);
        CHECK(found.out == "C:\\work\\forge.cpp\n");
        CHECK(found.err.find("as indexed, not brought up to date") != std::string::npos);
        Result indexing = runForge({ "seek", "--index", "--as-indexed" });
        CHECK(indexing.code == 2);
        Result missing = runForge({ "seek", "--database", file, "--as-indexed", "zzzz" });
        CHECK(missing.code == 1);
        CHECK(missing.out.empty());
        writeFixture(file, "broken");
        Result corrupt = runForge({ "seek", "--database", file, "--as-indexed", "x" });
        CHECK(corrupt.code == 2);
        CHECK(corrupt.out.empty());
        CHECK(corrupt.err.find("invalid seek snapshot") != std::string::npos);
        DeleteFileW(utf8ToUtf16(file).c_str());
    }
    Result absent = runForge({ "seek", "--database", file, "--as-indexed", "x" });
    CHECK(absent.code == 2);
    CHECK(absent.err.find("--index") != std::string::npos);
    removeAll(dir);
    std::string errors;
    CHECK(seekNativeTests(Sink{ &errors, writeString }) == 0);
    if (!errors.empty()) std::fprintf(stderr, "%s", errors.c_str());
#else
    Result unsupported = runForge({ "seek", "x" });
    CHECK(unsupported.code == 2);
    CHECK(unsupported.err.find("only Windows") != std::string::npos);
#endif
}
} // namespace

int runSeekTests()
{
    int before = checks;
    seekSnapshotsCarryFileIdsAndVolumeCheckpoints();
    seekChangesBringAnOldListingUpToDate();
    seekChangesMatchAFreshListingOverRandomHistories();
    seekOverlaysCarryCatchUpsBetweenQueries();
    seekSnapshotsRankNamesPathsAndFuzzySubsequences();
    seekSnapshotsRejectMalformedInputAndHaveStableParallelTopK();
    seekCommandHelpErrorsAndSnapshotQueries();
    retroAggregatesMultiHostCostsSkillsAndSubagents();
    retroCountsEachModelCallAndTokenOnce();
    retroToolsEmitsOneRecordPerCallWithCommandHeads();
    retroSessionsEmitsOneRecordPerSessionFromNestedRoots();
    retroEpisodesExtractsClaimsFailuresCorrectionsAndClusters();
    nudgeAdvisesShellIncumbentsAndNewFunctionsOnly();
    std::fprintf(stderr, "seek: %d checks, %d total failures\n", checks - before, failures);
    return failures ? 1 : 0;
}

int benchmarkSeek()
{
    for (unsigned count : { 1000u, 10000u, 100000u }) {
        std::vector<std::string> paths;
        paths.reserve(count);
        for (unsigned i = 0; i < count; ++i)
            paths.push_back("C:\\projects\\project" + std::to_string(i / 100) +
                            "\\src\\frameGraph" + std::to_string(i) + ".cpp");
        auto snapshot = seekIndexOnC(paths, 1);
        CHECK(snapshot.has_value());
        if (!snapshot) return 1;
        for (std::string_view query : { "frgcpp", "not-present-xyz" }) {
            auto reference = searchSeekIndex(*snapshot, query, 20, 1);
            CHECK(reference.has_value());
            if (!reference) return 1;
            std::array<double, 4> minimum;
            minimum.fill(std::numeric_limits<double>::max());
            for (unsigned repeat = 0; repeat < 5; ++repeat)
                for (unsigned index = 0; index < 4; ++index) {
                    unsigned threads = 1u << index;
                    auto start = std::chrono::steady_clock::now();
                    auto result = searchSeekIndex(*snapshot, query, 20, threads);
                    double elapsed = std::chrono::duration<double, std::milli>(
                                         std::chrono::steady_clock::now() - start)
                                         .count();
                    CHECK(result && *result == *reference);
                    minimum[index] = std::min(minimum[index], elapsed);
                }
            std::fprintf(stdout, "seek benchmark: %u names, %zu bytes, query=%.*s; best of 5 interleaved runs:",
                         count, snapshot->size(), static_cast<int>(query.size()), query.data());
            for (unsigned index = 0; index < 4; ++index)
                std::fprintf(stdout, " %ut=%.3fms", 1u << index, minimum[index]);
            std::fputc('\n', stdout);
        }
    }
    return failures ? 1 : 0;
}
