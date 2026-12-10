// Tests of sort.cpp, run by tests.cpp.
#include "tests.h"

namespace {
struct SortRun {
    int code = 0;
    std::string out;
    std::string err;
};

SortRun runSort(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    SortRun run;
    Sink out{ &run.out, writeString, false };
    Sink err{ &run.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    run.code = runSortWithIo(std::span<const std::string_view>(args.begin(), args.size()), out, err, io);
    return run;
}

// What `forge sort args` writes for stdinText; a run that fails or complains gives "<failed>".
std::string sorted(std::initializer_list<std::string_view> args, std::string stdinText)
{
    SortRun run = runSort(args, std::move(stdinText));
    return run.code == 0 && run.err.empty() ? run.out : "<failed>";
}

// Whether `forge sort args` fails with exit 2, names what is wrong, and writes nothing to stdout.
bool sortRejects(std::initializer_list<std::string_view> args, std::string_view named)
{
    SortRun run = runSort(args, "b\na\n");
    return run.code == 2 && run.out.empty() && run.err.find(named) != std::string::npos;
}

void sortDefaultIsBytewiseOverLinesOfAnyShape()
{
    CHECK(sorted({}, "b\na\nB\n") == "B\na\nb\n");
    CHECK(sorted({}, "b\na") == "a\nb\n");           // a last line without LF is a line, output ends in LF
    CHECK(sorted({}, "") == "");
    CHECK(sorted({}, "\n\n") == "\n\n");
    CHECK(sorted({}, "b\r\na\r\n") == "a\r\nb\r\n"); // CR is line content
    CHECK(sorted({}, "a\r\na\n") == "a\na\r\n");     // so "a" sorts before "a\r"
    CHECK(sorted({}, "\xFF\n\xC3\xA9\n\x80\n") == "\x80\n\xC3\xA9\n\xFF\n"); // invalid bytes pass, compared unsigned
    CHECK(sorted({ "-" }, "b\na\n") == "a\nb\n");
    CHECK(sorted({ "--", "-" }, "b\na\n") == "a\nb\n");
}

void sortNumbersAreExactAndStated()
{
    CHECK(sorted({ "-n" }, "10\n9\n-3\n2.5\n-0\n0.0\nabc\n 7\n1e3\n+5\n") == "-3\n+5\n-0\n0.0\nabc\n1e3\n2.5\n 7\n9\n10\n");
    CHECK(sortCompareNumbers("99999999999999999999999", "100000000000000000000000", false) < 0); // beyond double
    CHECK(sortCompareNumbers("1.10", "1.1", false) == 0);
    CHECK(sortCompareNumbers("-1", "-2", false) > 0);
    CHECK(sortCompareNumbers("-0", "0", false) == 0);
    CHECK(sortCompareNumbers(".5", "0.4", false) > 0);
    CHECK(sortCompareNumbers("-.5", "-0.4", false) < 0);
    CHECK(sortCompareNumbers("1.0000000000000000000001", "1", false) > 0);
    CHECK(sorted({ "-nr" }, "1\n3\n2\n") == "3\n2\n1\n");
}

void sortHumanNumbersUse1024AndSuffixFirst()
{
    CHECK(sorted({ "-h" }, "1K\n1000\n2M\n1.5K\n-1K\n999\n3G\n") == "-1K\n999\n1000\n1K\n1.5K\n2M\n3G\n");
    CHECK(sortCompareNumbers("2000K", "1M", true) < 0); // suffix decides before the number
    CHECK(sortCompareNumbers("1k", "1K", true) == 0);
    CHECK(sortCompareNumbers("0K", "0", true) == 0);
    CHECK(sortCompareNumbers("-1M", "-2K", true) < 0);
    CHECK(sortCompareNumbers("1T", "1G", true) > 0);
    CHECK(sortCompareNumbers("1K", "1K", false) == 0 && sortCompareNumbers("1K", "2", false) < 0); // -n ignores the suffix
}

void sortVersionsCompareDigitRunsByValue()
{
    CHECK(sortCompareVersions("a2", "a10", false) < 0);
    CHECK(sortCompareVersions("a02", "a2", false) == 0);
    CHECK(sortCompareVersions("a1.10", "a1.9", false) > 0);
    CHECK(sortCompareVersions("a", "a1", false) < 0);
    CHECK(sortCompareVersions("1.0", "1.0.1", false) < 0);
    CHECK(sortCompareVersions("x99999999999999999999", "x100000000000000000000", false) < 0);
    CHECK(sortCompareVersions("A1", "a1", true) == 0 && sortCompareVersions("A1", "a1", false) < 0);
    CHECK(sorted({ "-V" }, "v1.10\nv1.9\nv1.9.1\nv1.09\n") == "v1.09\nv1.9\nv1.9.1\nv1.10\n");
}

void sortReverseCaseAndStability()
{
    CHECK(sorted({ "-i" }, "b\nA\na\nB\n") == "A\na\nB\nb\n");
    CHECK(sorted({ "-ir" }, "b\nA\na\nB\n") == "b\nB\na\nA\n"); // the last resort reverses too
    CHECK(sorted({ "-s", "-i" }, "b\nA\na\nB\n") == "A\na\nb\nB\n");
    CHECK(sorted({ "-s", "-ir" }, "b\nA\na\nB\n") == "b\nB\nA\na\n"); // equal keys keep input order under -r -s
    CHECK(sorted({ "-s", "-i" }, "\xC3\xA9\n\xC3\x89\n") == "\xC3\x89\n\xC3\xA9\n"); // only a-z fold: É < é stays
    CHECK(sorted({ "-i" }, "_\nZ\na\n") == "a\nZ\n_\n");                                 // folds up, as GNU: '_' after 'Z'
    CHECK(sorted({ "-r" }, "a\nc\nb\n") == "c\nb\na\n");
    CHECK(sorted({ "-nis" }, "2\n1\n") == "1\n2\n"); // flags cluster
}

void sortUniqueKeepsTheFirstOfEachKey()
{
    CHECK(sorted({ "-u" }, "b\na\nb\nA\n") == "A\na\nb\n");
    CHECK(sorted({ "-u", "-i" }, "b\nB\na\nA\n") == "a\nb\n");
    CHECK(sorted({ "-u", "-n" }, "1\n01\n1.0\n2\n") == "1\n2\n");
    CHECK(sorted({ "-u", "-r" }, "a\nb\na\n") == "b\na\n");
    CHECK(sorted({ "-u", "-k1,1" }, "a 2\nb 1\na 1\n") == "a 2\nb 1\n");
}

void sortKeysSelectFieldsWithGnuBlankRules()
{
    CHECK(sorted({ "-k2n" }, "b 2\na 10\nc 1\n") == "c 1\nb 2\na 10\n");
    CHECK(sorted({ "-k2,2" }, "a 10\nc 1\nb 2\n") == "c 1\na 10\nb 2\n");
    CHECK(sorted({ "-t:", "-k2,2" }, "x:b:1\ny:a:2\n") == "y:a:2\nx:b:1\n");
    CHECK(sorted({ "-t", ":", "-k2" }, "x:b:1\ny:a:0\n") == "y:a:0\nx:b:1\n"); // to the end of the line
    CHECK(sorted({ "-t:", "-k2" }, "z\nb:1\n") == "z\nb:1\n");                  // missing field is empty
    CHECK(sorted({ "-k1,1", "-k2n" }, "a 2\nb 1\na 1\n") == "a 1\na 2\nb 1\n");
    CHECK(sorted({ "-n", "-k2,2" }, "a 10\nb 9\n") == "b 9\na 10\n");        // inherits the global kind
    CHECK(sorted({ "-n", "-k1,1r" }, "10 a\n9 b\n") == "9 b\n10 a\n");       // own modifier replaces it: text, reversed
    CHECK(sorted({ "-k2,2" }, "b  x\na x\n") == "b  x\na x\n");              // a field keeps its leading blanks
    CHECK(sorted({ "-s", "-k1,2" }, "a 1 z\na 1 y\n") == "a 1 z\na 1 y\n"); // the end field bounds the key
    CHECK(sorted({ "-k1,1r", "-k2,2n" }, "a 2\nb 1\na 1\n") == "b 1\na 1\na 2\n");
    CHECK(sorted({ "-k2,2hr" }, "x 1K\ny 2M\nz 5\n") == "y 2M\nx 1K\nz 5\n");
    CHECK(sorted({ "-k2,2V" }, "x v10\ny v9\n") == "y v9\nx v10\n");
    CHECK(sorted({ "-k2,2i" }, "1 b\n2 A\n") == "2 A\n1 b\n");
}

void sortRejectsWhatItDoesNotSupport()
{
    CHECK(sortRejects({ "-x" }, "unknown option '-x'"));
    CHECK(sortRejects({ "--bogus" }, "unknown option '--bogus'"));
    CHECK(sortRejects({ "-k0" }, "invalid -k"));
    CHECK(sortRejects({ "-k1.2" }, "character positions"));
    CHECK(sortRejects({ "-k2,1" }, "before the start field"));
    CHECK(sortRejects({ "-k1q" }, "unknown modifier"));
    CHECK(sortRejects({ "-k1nh" }, "mutually exclusive"));
    CHECK(sortRejects({ "-nh" }, "mutually exclusive"));
    CHECK(sortRejects({ "-t", "ab" }, "exactly one byte"));
    CHECK(sortRejects({ "--top", "x" }, "invalid --top"));
    CHECK(sortRejects({ "--top=" }, "invalid --top"));
    CHECK(sortRejects({ "--top" }, "needs a value"));
    CHECK(sortRejects({ "-o" }, "needs a value"));
    CHECK(sortRejects({ "--freq", "-n" }, "--freq"));
    CHECK(sortRejects({ "--freq", "-u" }, "--freq"));
    SortRun tty = runSort({}, "a\n", true);
    CHECK(tty.code == 2 && tty.out.empty() && tty.err.find("terminal") != std::string::npos);
    SortRun missing = runSort({ "no-such-file-forge-sort" });
    CHECK(missing.code == 1 && missing.out.empty() && missing.err.find("forge sort:") == 0);
    SortRun help = runSort({ "--help" }, {}, true);
    CHECK(help.code == 0 && help.err.empty() && help.out.find("usage: forge sort") == 0);
}

void sortTopAndJsonReportTheWholeResult()
{
    SortRun top = runSort({ "--top", "2" }, "d\nb\nc\na\n");
    CHECK(top.code == 0 && top.out == "a\nb\n" && top.err.find("truncated: --top 2 of 4") != std::string::npos);
    SortRun whole = runSort({ "--top=4" }, "d\nb\nc\na\n");
    CHECK(whole.code == 0 && whole.out == "a\nb\nc\nd\n" && whole.err.empty());
    CHECK(sorted({ "--json", "--top", "2" }, "d\nb\nc\na\n") == "{\"lines\":[\"a\",\"b\"],\"total\":4,\"truncated\":true}\n");
    CHECK(sorted({ "--json", "--top", "4" }, "d\nb\nc\na\n") == "{\"lines\":[\"a\",\"b\",\"c\",\"d\"],\"total\":4,\"truncated\":false}\n");
    CHECK(sorted({ "--json", "--top", "0" }, "d\nb\n") == "{\"lines\":[],\"total\":2,\"truncated\":true}\n");
    CHECK(sorted({ "--json" }, "") == "{\"lines\":[],\"total\":0,\"truncated\":false}\n");
    CHECK(sorted({ "--json", "-u", "--top", "2" }, "b\na\nb\nc\n") == "{\"lines\":[\"a\",\"b\"],\"total\":3,\"truncated\":true}\n");
    CHECK(sorted({ "--json", "-r", "--top", "1" }, "a\nc\nb\n") == "{\"lines\":[\"c\"],\"total\":3,\"truncated\":true}\n");
    CHECK(sorted({ "--json" }, "a\"b\n\t\n") == "{\"lines\":[\"\\t\",\"a\\\"b\"],\"total\":2,\"truncated\":false}\n");
    SortRun invalid = runSort({ "--json" }, "ok\n\xFF\n");
    CHECK(invalid.code == 1 && invalid.out.empty() && invalid.err.find("input line") != std::string::npos);

    // The top-N path (partial sort) must give exactly the head of the full sort, ties included.
    std::string many;
    for (int i = 0; i < 3000; ++i)
        many += std::to_string((i * 7919) % 1009) + " " + std::to_string(i % 5) + "\n";
    std::string full = sorted({ "-n", "-k1,1" }, many);
    std::string head = runSort({ "-n", "-k1,1", "--top", "100" }, many).out;
    std::size_t cut = 0;
    for (int i = 0; i < 100; ++i)
        cut = full.find('\n', cut) + 1;
    CHECK(full != "<failed>" && head == full.substr(0, cut));
}

void sortFreqCountsIdenticalLines()
{
    CHECK(sorted({ "--freq" }, "b\na\nb\nc\na\nb\n") == "3\tb\n2\ta\n1\tc\n");
    CHECK(sorted({ "--freq" }, "y\nx\n") == "1\tx\n1\ty\n"); // ties by line
    CHECK(sorted({ "--freq" }, "a\r\na\n") == "1\ta\n1\ta\r\n");
    CHECK(sorted({ "--freq", "--json" }, "b\na\nb\n") == "{\"counts\":[{\"line\":\"b\",\"count\":2},{\"line\":\"a\",\"count\":1}],\"lines\":3,\"total\":2,\"truncated\":false}\n");
    CHECK(sorted({ "--freq", "--json", "--top", "1" }, "b\na\nb\n") == "{\"counts\":[{\"line\":\"b\",\"count\":2}],\"lines\":3,\"total\":2,\"truncated\":true}\n");
    SortRun cut = runSort({ "--freq", "--top", "1" }, "b\na\nb\n");
    CHECK(cut.code == 0 && cut.out == "2\tb\n" && cut.err.find("1 of 2 distinct") != std::string::npos);
    CHECK(sorted({ "--freq" }, "") == "");
}

void sortReadsFilesStdinAndWritesAtomically()
{
    std::string dir = makeTempDir();
    std::string one = dir + "one.txt", two = dir + "two.txt", empty = dir + "empty.txt";
    writeFixture(one, "b\na");
    writeFixture(two, "c\n");
    writeFixture(empty, "");
    std::string_view oneView = one, twoView = two, emptyView = empty;
    CHECK(sorted({ oneView, twoView, "-", emptyView }, "d") == "a\nb\nc\nd\n"); // "a" and "c" stay separate lines
    CHECK(sorted({ oneView, "-", "-" }, "z\n") == "a\nb\nz\n");                 // stdin is read once

    SortRun inPlace = runSort({ "-o", oneView, oneView, twoView });
    auto content = readFile(one);
    CHECK(inPlace.code == 0 && inPlace.out.empty() && content && *content == "a\nb\nc\n");
    SortRun clustered = runSort({ "-ro" + one, oneView });
    content = readFile(one);
    CHECK(clustered.code == 0 && content && *content == "c\nb\na\n");
    SortRun absent = runSort({ "-o", dir + "absent.txt", oneView });
    CHECK(absent.code == 1 && absent.err.find("forge sort:") == 0 && absent.out.empty());
    removeAll(dir);
}

#ifdef _WIN32
void sortRealStdinIsBinaryAndNulIsEmptyInput()
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    auto piped = runProcess(forge, std::vector<std::string>{ "sort" }, "b\r\na\r\n");
    CHECK(piped.has_value() && piped->exitCode == 0 && piped->out == "a\r\nb\r\n");
    auto empty = runProcess("C:\\Windows\\System32\\cmd.exe", std::vector<std::string>{ "/c", forge + " sort <nul" }, "");
    CHECK(empty.has_value() && empty->exitCode == 0 && empty->out.empty() && empty->err.empty());
}
#endif
} // namespace

int runSortTests()
{
    int before = checks, failedBefore = failures;
#ifdef _WIN32
    sortRealStdinIsBinaryAndNulIsEmptyInput();
#endif
    sortDefaultIsBytewiseOverLinesOfAnyShape();
    sortNumbersAreExactAndStated();
    sortHumanNumbersUse1024AndSuffixFirst();
    sortVersionsCompareDigitRunsByValue();
    sortReverseCaseAndStability();
    sortUniqueKeepsTheFirstOfEachKey();
    sortKeysSelectFieldsWithGnuBlankRules();
    sortRejectsWhatItDoesNotSupport();
    sortTopAndJsonReportTheWholeResult();
    sortFreqCountsIdenticalLines();
    sortReadsFilesStdinAndWritesAtomically();
    std::fprintf(stderr, "sort: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
