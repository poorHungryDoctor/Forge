// Tests of spell.cpp, run by tests.cpp.
#include "tests.h"

// --- forge spell ---

// The words of words (space-separated) whose isKnownWord answer is not known, each followed by a
// space, and printed on stderr so a failing check says which. dictionary: the words. words: the
// cases. known: the answer expected for every case.
std::string spellDisagreements(const Dictionary& dictionary, std::string_view words, bool known)
{
    std::string wrong;
    for (std::size_t start = 0; start < words.size();) {
        std::size_t space = words.find(' ', start);
        std::size_t end = space == std::string_view::npos ? words.size() : space;
        std::string_view word = words.substr(start, end - start);
        if (!word.empty() && isKnownWord(dictionary, word) != known)
            wrong += std::string(word) + " ";
        start = end + 1;
    }
    if (!wrong.empty())
        std::fprintf(stderr, "expected %s: %s\n", known ? "known" : "unknown", wrong.c_str());
    return wrong;
}

// A SCOWL header ends at a line "---"; '#' lines, blank lines and CRs are skipped; words are
// lower-cased.
void spellWordListSkipsHeaderCommentsAndBlanks()
{
    WordSet set;
    addWordList("Custom wordlist header\nnotaword\n---\nAlpha\r\n\n# comment\n  beta  \n", set);
    CHECK(set.size() == 2 && set.contains("alpha") && set.contains("beta"));
}

// SCOWL's words and the forms it lists are known; misspellings it does not list are not (fixtures:
// english.txt, and misspellings from Wikipedia's list of common misspellings).
void spellListedWordsAndTheirListedFormsAreKnown(Dictionary& dictionary)
{
    dictionary.added.clear();
    CHECK(spellDisagreements(dictionary, "committed beginning visited matrices children doesn't function's widget's users' value", true).empty());
    CHECK(spellDisagreements(dictionary, "commited writed runned begining comming basicly arised churchs teh qauds", false).empty());
}

// A listed stem keeps exactly the forms the list gives it, even when forge's words or the code add
// it, so the rules never turn commit into commited.
void spellListedStemsGetNoRuleFormsEvenWhenAdded(Dictionary& dictionary)
{
    dictionary.added = { "commit", "write", "run", "begin", "basic", "arise", "church", "come" };
    CHECK(spellDisagreements(dictionary, "commited writed runned begining basicly arised churchs comming", false).empty());
}

// An added stem the list lacks gets each regular form, spelled by the rules for e, y, ie, ee, o, x,
// -ic, -le and doubling, and none of the misspelled alternatives (fixtures: made-up stems that
// english.txt does not list, so only the rules can know them).
void spellAddedStemsGetTheRegularForms(Dictionary& dictionary)
{
    dictionary.added = { "glorp", "zeb", "florpy", "snarfle", "blix", "frumpic", "kodel", "tofo", "glie", "splee" };
    CHECK(spellDisagreements(dictionary,
                             "glorps glorped glorping glorper glorpest glorply glorpers glorpings glorp's glorps' "
                             "zebs zebbed zebbing zebber florpies florpied florpying florpier florpiest florpily "
                             "snarfles snarfled snarfling snarfler snarfly blixes blixed blixing frumpically "
                             "kodelled kodeled tofos tofoes glying glied spleed spleeing",
                             true)
              .empty());
    CHECK(spellDisagreements(dictionary, "glorpped zebed zebing florpys florpyed snarfleing snarfleed blixs blixxed frumpicly glieing",
                             false)
              .empty());
}

// There is no prefix rule: a prefix on a listed word is known only when listed or added, which
// keeps Wikipedia's common misspellings recomend, untill, mispell, destory and devide unknown.
void spellPrefixedWordsNeedTheListOrTheAddedWords(Dictionary& dictionary)
{
    dictionary.added = { "retriangulate" };
    CHECK(spellDisagreements(dictionary, "retriangulate retriangulates unclamped", true).empty());
    CHECK(spellDisagreements(dictionary, "recomend untill mispell destory devide subgradient", false).empty());
}

// Unknown comment words come back with their line and code-point column; code and string literals
// are not checked.
void spellReportsCommentWordsWithLinesAndCodePointColumns(Dictionary& dictionary)
{
    dictionary.added.clear();
    std::string_view source = "int x = 0; // the commited value\n"
                              "/* first line\n"
                              " * \xC2\xA7 teh second */\n"
                              "const char* s = \"teh qauds\"; int tehh = 1;\n";
    SpellCounts counts;
    auto found = spellCheckSource(dictionary, source, counts);
    CHECK(found.has_value());
    if (!found)
        return;
    CHECK(found->size() == 2);
    if (found->size() != 2)
        return;
    CHECK((*found)[0].line == 1 && (*found)[0].column == 19 && (*found)[0].word == "commited");
    CHECK((*found)[1].line == 3 && (*found)[1].column == 6 && (*found)[1].word == "teh");
    CHECK(counts.checked == 7);
}

// Chunks holding code (digits, _ . / \ ` @ & and brackets inside, or a hyphen at either end) are
// skipped and counted, never reported.
void spellSkipsCodeChunks(Dictionary& dictionary)
{
    dictionary.added.clear();
    std::string_view source = "// see e.g. foo_bar(), x86, http://x.y/tehh, `tehh --build`, @param, \\brief, &ntilde; and v2.0 -ings tehh-\n";
    SpellCounts counts;
    auto found = spellCheckSource(dictionary, source, counts);
    CHECK(found.has_value() && found->empty());
    CHECK(counts.skipped == 12);
    CHECK(counts.checked == 2);
}

// Straight and curly apostrophes, possessives, hyphens, capitals, acronym plurals, the code's
// identifiers and camelCase parts.
void spellHandlesApostrophesHyphensCapitalsAndIdentifiers(Dictionary& dictionary)
{
    dictionary.added.clear();
    std::string_view source = "int frobnicateWidget = 0;\n"
                              "// The frobnicateWidget's value doesn\xE2\x80\x99t re-enter well-knwon GPUs; see\n"
                              "// WriteQuadsToFile, not WriteQaudsToFile. NOTE the 'tehh' users' calloc'd QQXs colmax\n"
                              "void* p = calloc(1, 1); int colMax = 0;\n";
    CHECK(addIdentifiers(source, dictionary.added).has_value());
    SpellCounts counts;
    auto found = spellCheckSource(dictionary, source, counts);
    CHECK(found.has_value());
    if (!found)
        return;
    std::string words;
    for (const Misspelling& m : *found)
        words += m.word + "@" + std::to_string(m.line) + " ";
    CHECK(words == "knwon@2 Qauds@3 tehh@3 QQXs@3 ");
    if (words != "knwon@2 Qauds@3 tehh@3 QQXs@3 ")
        std::fprintf(stderr, "found: %s\n", words.c_str());
}

// A comment word that is one part of an identifier, not the whole of it, is known through that part
// (fixture: from a real C++ source file, the comment words of one line and the declaration of
// another; "unmap" is in neither list, and "metricunmap" whole does not match it).
void spellKnowsAnIdentifierPartWrittenAlone(Dictionary& dictionary)
{
    dictionary.added.clear();
    std::string_view source = "/* points are metric w; unmap to recover raw v (metricUnmap's */\n"
                              "Vec2d metricUnmap(const MetricFrame& f, const Vec2d& w);\n";
    CHECK(addIdentifiers(source, dictionary.added).has_value());
    SpellCounts counts;
    auto found = spellCheckSource(dictionary, source, counts);
    CHECK(found.has_value() && found->empty());
}

// `forge spell <path>` writes each unknown word as path:line:column: word and exits 1; a file whose
// comment words are all known gives no output and exits 0.
void spellCommandReportsUnknownWordsAndPassesCleanFiles()
{
    std::string dir = makeTempDir();
    std::string bad = dir + "bad.cpp";
    std::string good = dir + "good.cpp";
    writeFixture(dir + "bad.cpp", "int glorpWidget = 0; // the glorpWidgets teh\n");
    writeFixture(dir + "good.cpp", "// the value, well-known\n");
    Result r = runForge({ "spell", bad });
    CHECK(r.code == 1);
    CHECK(r.out == bad + ":1:42: teh\n");
    CHECK(r.err.find("1 unknown, 0 errors") != std::string::npos);
    Result clean = runForge({ "spell", good });
    CHECK(clean.code == 0);
    CHECK(clean.out.empty());
    CHECK(clean.err.find("0 unknown, 0 errors") != std::string::npos);
    removeAll(dir);
}

// A target with a HEAD version gets only the unknown words on lines that differ from it.
void spellFilesReportsOnlyLinesThatDifferFromTheBase()
{
    std::string dir = makeTempDir();
    std::string path = dir + "edit.cpp";
    writeFixture(dir + "edit.cpp", "// old teh\n// new tehh\n");
    std::string out;
    std::string err;
    std::vector<FormatTarget> targets{ FormatTarget{ path, "// old teh\n// new\n" } };
    CHECK(spellFiles(targets, Sink{ &out, writeString }, Sink{ &err, writeString }) == 1);
    CHECK(out == path + ":2:8: tehh\n");
    removeAll(dir);
}

// Every target's identifiers are known in every target's comments, including a target checked
// before the file that defines them.
void spellFilesKnowsIdentifiersFromLaterFiles()
{
    std::string dir = makeTempDir();
    std::string first = dir + "first.cpp";
    std::string second = dir + "second.cpp";
    writeFixture(dir + "first.cpp", "// qzvxWidget holds the state\n");
    writeFixture(dir + "second.cpp", "int qzvxWidget = 0;\n");
    std::string out;
    std::string err;
    std::vector<FormatTarget> targets{ FormatTarget{ first, "" }, FormatTarget{ second, "" } };
    CHECK(spellFiles(targets, Sink{ &out, writeString }, Sink{ &err, writeString }) == 0);
    CHECK(out.empty());
    removeAll(dir);
}

// spell takes format's arguments: --help prints the help; --all with paths, or a path that is not C
// or C++, is a named error.
void spellArgumentsFollowFormats()
{
    Result help = runForge({ "spell", "--help" });
    CHECK(help.code == 0 && help.out.starts_with("usage: forge spell"));
    Result both = runForge({ "spell", "--all", "x.cpp" });
    CHECK(both.code == 1 && both.err.starts_with("forge spell: give --all or file paths, not both"));
    Result allAndChanged = runForge({ "spell", "--all", "--changed" });
    CHECK(allAndChanged.code == 1 && allAndChanged.err == "forge spell: give --all or --changed, not both\n");
    Result text = runForge({ "spell", "notes.txt" });
    CHECK(text.code == 1 && text.err.starts_with("forge spell: not a C or C++ file: notes.txt"));
}

// `forge spell --changed <path>...` checks only changed comment lines of the named files (plus
// untracked named files whole), ignoring untouched typos and unnamed dirty files while still
// loading identifiers from every named file.
void spellChangedWithPathsScopesChecksToModifiedLinesOfNamedFiles()
{
    std::string dir = makeTempDir();
    std::string namedPath = dir + "named.cpp";
    std::string cleanPath = dir + "clean.cpp";
    std::string namedUntrackedPath = dir + "namedUntracked.cpp";
    std::string otherDirtyPath = dir + "otherDirty.cpp";

    writeFixture(namedPath, "// old teh\nint x = 0;\n");
    writeFixture(cleanPath, "// preExistingTypo qzvx\nint glorpSpecialName = 0;\n");
    writeFixture(otherDirtyPath, "// ok\n");
    makeRepository(dir, { "named.cpp", "clean.cpp", "otherDirty.cpp" }, "initial", __LINE__);

    // Added line in named.cpp uses clean.cpp's identifier (valid) plus one new typo (tehh).
    writeFixture(namedPath, "// old teh\n// glorpSpecialName tehh\nint x = 0;\n");
    writeFixture(namedUntrackedPath, "// untracked wronng\n");
    writeFixture(otherDirtyPath, "// ok\n// unrelatedTypo\n");

    withCurrentDirectory(dir, [&] {
        Result r = runForge({ "spell", "--changed", "named.cpp", "clean.cpp" });
        CHECK(r.code == 1);
        CHECK(r.out == "named.cpp:2:21: tehh\n");

        Result cleanOnly = runForge({ "spell", "--changed", "clean.cpp" });
        CHECK(cleanOnly.code == 0);
        CHECK(cleanOnly.out.empty());

        Result withUntracked = runForge({ "spell", "--changed", "namedUntracked.cpp" });
        CHECK(withUntracked.code == 1);
        CHECK(withUntracked.out == "namedUntracked.cpp:1:14: wronng\n");
    });

    removeAll(dir);
}
