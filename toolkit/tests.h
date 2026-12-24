// What forge's test files share: tests.cpp's includes, `CHECK`, the shared types, constants and
// templates, and the declarations of what one test file uses from another, each under the name of
// the file that defines it.
#pragma once

#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <psapi.h> // K32GetProcessMemoryInfo: resolves from kernel32.dll, no extra library to link

#include <cstring> // memcpy: the guarded buffer below
#include <fcntl.h>
#include <io.h>
#else
#include <dirent.h>
#include <sys/mman.h> // mmap/mprotect: the guarded buffer below
#include <sys/resource.h> // `getrusage`
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits> // PATH_MAX
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
int psNativeTests(Sink err);
int seekNativeTests(Sink err);
#endif

// tests.cpp
extern int checks;
extern int failures;
void check(bool ok, const char* expression, const char* file, int line);
// Says on stderr that a test did not run and why (`skipped: <why>`), and counts it in skips: a test
// that cannot run on this machine neither passes nor fails.
extern int skips;
void skip(std::string_view why);

#define CHECK(expression) check(static_cast<bool>(expression), #expression, __FILE__, __LINE__)

// tests.cpp
void writeString(void* context, std::string_view text);

// One run of forge: its exit code and everything it wrote.
struct Result {
    int code = 0;
    std::string out;
    std::string err;
};

// tests.cpp
Result runForge(std::vector<std::string_view> args);

// Bytes moved each way by the flood child, chosen to exceed a pipe's OS buffer (typically 64 KiB)
// so a sequential write-then-read would deadlock; runProcess must read and write concurrently.
constexpr std::size_t floodSize = 1u << 20;

// tests.cpp
std::string testExecutablePath();
std::size_t systemPageSize();

// Memory whose last usable byte is followed by an inaccessible page, so a read one byte past it
// crashes (design "Tests" item 4): Windows VirtualAlloc then VirtualProtect(PAGE_NOACCESS) on the
// last page; POSIX mmap then mprotect(PROT_NONE). content is copied so it ends exactly at that
// page, proven by guardedBufferCrashesOnAReadPastTheEnd in inspectTests.cpp.
class GuardedBuffer
{
public:
    explicit GuardedBuffer(std::string_view content)
    {
        std::size_t pageSize = systemPageSize();
        std::size_t dataPages = (content.size() + pageSize - 1) / pageSize;
        if (dataPages == 0)
            dataPages = 1; // still need a page to anchor an empty view right before the guard page
        regionSize_ = (dataPages + 1) * pageSize;
#ifdef _WIN32
        region_ = VirtualAlloc(nullptr, regionSize_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        CHECK(region_ != nullptr);
        DWORD oldProtect = 0;
        CHECK(VirtualProtect(static_cast<char*>(region_) + dataPages * pageSize, pageSize, PAGE_NOACCESS, &oldProtect) != 0);
#else
        region_ = mmap(nullptr, regionSize_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(region_ != MAP_FAILED);
        CHECK(mprotect(static_cast<char*>(region_) + dataPages * pageSize, pageSize, PROT_NONE) == 0);
#endif
        end_ = static_cast<char*>(region_) + dataPages * pageSize;
        size_ = content.size();
        std::memcpy(end_ - size_, content.data(), size_);
    }
    GuardedBuffer(const GuardedBuffer&) = delete;
    GuardedBuffer& operator=(const GuardedBuffer&) = delete;
    ~GuardedBuffer()
    {
#ifdef _WIN32
        VirtualFree(region_, 0, MEM_RELEASE);
#else
        munmap(region_, regionSize_);
#endif
    }

    // content's bytes, ending at the guard page: bytes().data()[bytes().size()] crashes.
    std::string_view bytes() const
    {
        return std::string_view(end_ - size_, size_);
    }

private:
    void* region_ = nullptr;
    std::size_t regionSize_ = 0;
    char* end_ = nullptr;
    std::size_t size_ = 0;
};

// Name of the environment variable that makes this binary a child of a mode (`runChildMode`) when
// it runs as a program forge starts: a "drift" or "fail" clang-format for formatText, or a gcc for
// `fakeCompiler`. Such a program gets forge's arguments and no "--child <mode>", so the mode
// travels through the child's inherited environment instead of argv; the child gets its own
// arguments after "--child <mode>". Set only for the duration of a test's own call.
constexpr const char* childModeEnvVar = "FORGE_TEST_CHILD_MODE";

// tests.cpp
std::optional<std::string> getEnvVar(const char* name);
void setEnvVar(const char* name, const std::optional<std::string>& value);
void setChildMode(const char* value);
ProcessResult runSelfChild(std::vector<std::string> arguments);
std::string runGit(const std::string& directory, std::vector<std::string> args, int line);
void commitFiles(const std::string& directory, std::vector<std::string> files, const std::string& message, int line);
void makeRepository(const std::string& directory, std::vector<std::string> files, const std::string& message, int line);

// Runs body with the process's current directory set to dir, then restores it: needed because
// `forge format --all` resolves listTrackedFiles' "." (and listChangedFiles' "." in the bare form)
// against the process's actual working directory. dir: the directory to switch to.
template <typename Body>
void withCurrentDirectory(const std::string& dir, Body body)
{
#ifdef _WIN32
    wchar_t previous[MAX_PATH];
    DWORD length = GetCurrentDirectoryW(MAX_PATH, previous);
    CHECK(length != 0);
    CHECK(SetCurrentDirectoryW(utf8ToUtf16(dir).c_str()) != 0);
    body();
    CHECK(SetCurrentDirectoryW(previous) != 0);
#else
    char previous[PATH_MAX];
    CHECK(getcwd(previous, sizeof(previous)) != nullptr);
    CHECK(chdir(dir.c_str()) == 0);
    body();
    CHECK(chdir(previous) == 0);
#endif
}

// Sets the environment variable name to value, or unsets it for nothing, until the end of the
// scope.
struct ScopedVariable {
    std::string name;
    std::optional<std::string> saved;
    ScopedVariable(std::string variable, const std::optional<std::string>& value) : name(std::move(variable)), saved(getEnvVar(name.c_str()))
    {
        set(value);
    }
    ~ScopedVariable() { set(saved); }
    void set(const std::optional<std::string>& value) { setEnvVar(name.c_str(), value); }
};

// tests.cpp
std::string makeTempDir();
std::vector<std::string> filesInDir(const std::string& dir);
void removeAll(const std::string& dir);
void writeFixture(const std::string& path, std::string_view bytes);
void makeDirectory(const std::string& path);
// A compiler for a test's compile command, as forge finds one: the file name (clang, clang++,
// clang-cl) in the bin directory of an LLVM made once a run, whose lib/clang/23/include is empty. A
// unit then reads no compiler's own headers, whatever is on the machine's PATH.
std::string testCompiler(std::string_view name);
// A gcc that answers forge's query of its include directories as a test says, whatever gcc the
// machine has: a copy of this test binary at directory/name (name.exe on Windows), returned. Run
// while `childModeEnvVar` is "compiler", it answers --version alone as the pinned clang does (so
// that forge's search for the pinned LLVM takes it, when it is in that LLVM's bin directory);
// else it appends its arguments as a line to <path>.runs, then writes the file <path>.<language>
// (the value of its -x: c, c++) to stderr and exits 0; without -x or that file it exits 1. Asked
// -###, it appends a line to <path>.listings and lists one job, its own -cc1, then the lines of
// <path>.jobs if any.
std::string fakeCompiler(const std::string& directory, std::string_view name);

// An empty directory beside testCompiler's clang, the --sysroot of a test's command for a Linux
// target, so that no test reads the gcc installation or the headers of the machine it runs on.
std::string testSysroot();

using Strings = std::vector<std::string>;

// benchTests.cpp
int runBenchTests();

// boundsTests.cpp
int runBoundsTests();

// cacheTests.cpp
int runCacheTests();

// claimsTests.cpp
int runClaimsTests();

// cleanTests.cpp
int runCleanTests();

// commentsTests.cpp
void lineCommentInsideStringLiteralIsNotAComment();
void lineCommentInsideCharLiteralIsNotAComment();
void blockCommentStartInsideStringLiteralIsNotAComment();
void blockCommentStartInsideCharLiteralIsNotAComment();
void quoteCharLiteralBeforeLineCommentIsRecognized();
void backslashStringLiteralBeforeLineCommentIsRecognized();
void escapedQuoteInsideStringDoesNotEndLiteral();
void encodingPrefixesDoNotChangeStringLexing();
void encodingPrefixesDoNotChangeCharLexing();
void digitSeparatorBeforeDigitIsNotACharLiteral();
void digitSeparatorBeforeLetterIsNotACharLiteral();
void rawStringWithCustomDelimiterProtectsCloseParenQuoteAndCommentMarkers();
void rawStringSpanningLinesIsOneLiteral();
void identifierEndingInRIsNotARawStringPrefix();
void blockCommentSpanningLinesIgnoresLineCommentMarker();
void lineCommentIgnoresBlockCommentMarkers();
void backslashNewlineContinuesLineComment();
void unterminatedBlockCommentIsANamedError();
void unterminatedRawStringIsANamedError();
void rawStringDelimiterWithASpaceIsANamedError();
void emptyInputHasNoComments();
void realBlockComment();
void realLineComments();
void realFormulaComment();
void lineRunSplitsWhenMarkerChanges();
void lineRunSplitsWhenIndentationChanges();
void trailingLineCommentIsExcludedFromUnits();
void trailingBlockCommentIsExcludedFromUnits();
void blockCommentWithCodeAfterCloseIsExcludedFromUnits();
void backslashContinuedLineCommentIsExcludedAndEndsARun();
void oneLineBlockIsASingleUnit();
void blockClosingOnItsOwnLineHasNoEmptyTrailingContentLine();
void blockClosingOnTheLastTextLineKeepsThatLinesText();
void openerIsStarStarForDoubleStarOpener();
void openerIsStarForTripleStarOpener();
void lineRunParagraphsSplitAtEmptyCommentLine();
void blockParagraphsSplitAtEmptyContinuationLine();
void indentedByTwoColumnsIsProtected();
void indentedByOnlyOneColumnIsNotProtected();
void twoRunsOfDoubleSpacesAreProtectedAsTable();
void paragraphIndentedPastTheCommentsTextIsProtected();
void oneAlignedGapIsProtectedAsTable();
void doubleSpaceAfterASentenceIsNotATable();
void bannerProtectsATenCharRuler();
void codeProtectsALineEndingInSemicolon();
void numberedProtectsADigitDotItem();
void introProtectsAColonBeforeABulletList();
void bulletProtectsADashItem();
void urlProtectsAnHttpLink();
void labelWordOnFirstLineDoesNotProtect();
void labelWordOnLaterLineProtects();
void directiveLineProtectsEveryParagraphInTheUnit();
void mixedContinuationPrefixProtectsEveryParagraphInTheUnit();
void hardBreakNeedsAnEarlyLineThatEndsASentence();
void closingTailDoesNotWidenTheWidestLine();
void realHardBreakAfterIndependentSentence();
void realHardBreakAfterFormulaColon();
void realDoxygenParamBlockIsProtected();
void doxygenProtectsAParamTag();
void realNotationTableIsProtected();
void lineRunJoinsIntoFewerLines();
void starBlockContinuationLineKeepsStarPrefix();
void unprefixedBlockContinuationLineKeepsPlainPrefix();
void paragraphOnBlocksFirstLineUsesOpenerThenContinuationPrefix();
void hardBreakIsKept();
void wordLongerThanWidthIsAloneOnItsLine();
void closingTailForcesLastWordToNewLine();
void alignedCommentTablesAreLeftAsWritten();
void indentedBlocksAreNeitherFilledNorBroken();
void protectedParagraphIsUntouched();
void codeOutsideCommentsIsUntouched();
void tabInPrefixIsCopiedAsTab();
void idempotenceOnRealFixtures();
void reflowsRealBlockComment();
void reflowsRealLineComments();
void reflowsRealKeepsBreakAfterDistinctSentence();
void continuationPrefixSurvivesASecondPass();
void reflowRangeTouchingOnlyTheSecondParagraphsLastLineReflowsOnlyIt();
void reflowWithEmptyRangesChangesNothing();

// cpuTests.cpp
int runCpuTests();

// depsTests.cpp
int runDepsTests();

// duTests.cpp
int runDuTests();

// evalTests.cpp
int runEvalTests();

// forgeTests.cpp
void helpPrintsUsageToStdoutAndSucceeds();
void helpStylingChangesOnlyPresentation();
void versionReportsEmbeddedBuildWithoutHelpStyling();
void noArgumentsPrintsUsageToStderrAndFails();
void unknownCommandIsNamedAndFails();
void helpOptionsListsSharedAndRetiredNames();
void argumentsArriveExactly();
void stdinComesBackIntact();
void floodChildFinishesWithBothOutputsComplete();
void stderrIsKeptSeparateFromStdout();
void exitCodeIsPassedThrough();
void nonexistentProgramIsANamedError();
void parseToolVersionExtractsXDotYDotZ();
void parseToolVersionOnTextWithNoVersionIsEmpty();
void selectClangFormatChoosesFirstMatchAfterNonMatch();
void selectClangFormatErrorListsCandidates();
void selectClangFormatErrorForNone();
void toolchainDirectoryIsThePinnedLlvmUnderTheCacheRoot();
#ifdef _WIN32
void msvcSysrootIsThePinnedToolsetUnderTheCacheRoot();
#endif
void findsPinnedClangFormatOnThisMachine();
void listChangedFilesFindsExactlyTheExpectedTargetsInOrderWithTheirBases();
void createMergeConflict(const std::string& dir, const std::string& file, std::string_view sideA,
                         std::string_view sideB, int line);
void unmergedFileGivesTheNamedError();
void topHelpIsAnIndexAndCommandHelpsCarryTheContract();
void styleForRootNamesTheRepositoryFileOrTheBuiltInStyle();
void jsonNumbersAreParsedExactlyAndWithinTheirRanges();
void jsonNumbersRejectMalformedSyntaxAndDoubleRangeErrors();
void jsonNumberConversionsIgnoreTheNumericLocale();
void jsonFixedNumbersKeepTheirPrintfFormatting();
void jsonWriterEscapesAStringTheWayRfc8259Does();
void jsonWriterSeparatesAndNestsWithoutWhitespace();
void jsonWriterWritesNumbersInTheFormTheCallerChooses();
void jsonWriterRejectsMisuseByName();
void graphAlgorithmTests();
void retiredOptionsNameTheirReplacement();
#ifdef _WIN32
void replaceFailureLeavesTheFilesEachCodeAllows();
void replaceWaitsOutHoldsWithinOneBudgetPerProcess();
#endif

// formatTests.cpp
void lfRoundTrips();
void crlfDecodesToLfAndRoundTrips();
void mixedDecodesToLfAndIsWrittenAsLf();
void loneCrSurvivesBothWays();
void crCrLfDecodesToLoneCrThenLf();
void bomRemovedThenRestored();
void bomNotAtStartIsOrdinaryText();
void continuationByteWhereLeadExpectedGivesLineAndByte();
void invalidLeadBytesAreRejected();
void sequenceCutShortByNonContinuationByteIsRejected();
void sequenceCutShortByEndIsRejected();
void overlongEncodingsAreRejected();
void surrogateIsRejected();
void aboveMaxCodePointIsRejected();
void validMultiByteTextIsAccepted();
void emptyInputDecodesToEmptyLf();
void identicalTextsHaveNoChangedLines();
void emptyBaseAgainstTrailingNewlineGivesOneRangeCoveringEveryLine();
void emptyBaseAgainstNoTrailingNewlineGivesOneRangeCoveringEveryLine();
void bothEmptyHaveNoChangedLines();
void finalNewlineAddedOrRemovedChangesNoLine();
void insertionGivesARangeOnlyOnTheInsertedLine();
void deletionOnlyGivesNoRange();
void replacementGivesARangeOnTheReplacedLine();
void twoSeparatedHunksGiveTwoRanges();
void unequalInsertionAndDeletionAtTheSameSpotGiveOneRange();
void changedLinesMatchesADynamicProgrammingLcsReferenceOnRandomInputs();
void changedLinesOnLargeDisjointTextsUsesLinearSpaceAndReportsItsTime();
void clangFormatChangesAreApplied(std::string_view clangFormat);
void formatStyleKeepsBlockCommentContinuationAligned(std::string_view clangFormat);
void formatStyleKeepsLineCommentPrefixAsWritten(std::string_view clangFormat);
void formatStyleAddsNoNamespaceEndComment(std::string_view clangFormat);
void reflowAppliesAfterClangFormat(std::string_view clangFormat);
void textNeedingASecondPassSettles(std::string_view clangFormat);
void driftGivesNonConvergenceError();
void failGivesTheClangFormatErrorWithItsStderr();
void formatTextWithBaseEqualToCurrentReturnsCurrentWithoutRunningClangFormat(std::string_view clangFormat);
void formatTextFormatsOnlyAnInsertedMisformattedLine(std::string_view clangFormat);
void formatTextReflowsOnlyTheParagraphContainingAnEditedLine(std::string_view clangFormat);
void formatTextOnADeletionOnlyEditReturnsCurrentUnchanged(std::string_view clangFormat);
void formatTextRecomputesRangesAfterClangFormatShiftsLines(std::string_view clangFormat);
void formatTextLeavesAnUnchangedParagraphAloneWhenClangFormatRemovesLinesBeforeIt(std::string_view clangFormat);
#ifdef _WIN32
void formatTextWithMoreRangesThanFitOnACommandLineGivesANamedErrorWithNoCrash(std::string_view clangFormat);
#endif
void crlfFileWithBomComesBackFormattedWithCrlfAndTheMark(std::string_view clangFormat);
void secondFormatFileReturnsFalseAndLeavesTheFileUnchanged(std::string_view clangFormat);
void invalidUtf8FileGivesTheDecodeErrorAndIsUntouched(std::string_view clangFormat);
#ifdef _WIN32
void lockedFileGivesAWriteOrReadErrorAndLeavesNoTempFile(std::string_view clangFormat);
#else
void unwritableDirectoryGivesAWriteErrorAndLeavesNoTempFile(std::string_view clangFormat);
#endif
void formatFileWithACrlfHeadVersionChangesOnlyTheEditedLine(std::string_view clangFormat);
void formatAllWithPathsGivesItsError();
void nonCppPathIsRejectedBeforeAnythingIsFormatted();
void formatAllOutsideGitRepositoryGivesTheGitError();
void formatPathsFormatsNamedFilesInArgumentOrderAndSecondRunPrintsNothing();
void commentsWrapAtTheRepositoryColumnLimit(std::string_view clangFormat);
void everyFormUsesTheRepositoryClangFormat();
void allFormatsTrackedCppFilesOnlyLeavingUntrackedCppAndTrackedTxtUntouched();
void formatWithNoArgumentsFormatsChangedLinesAndUntrackedFilesThenPrintsNothingOnASecondRun();
void formatWithNoArgumentsOnACleanTreeGivesTheNoFilesMessage();
void formatWithNoArgumentsOutsideARepositoryGivesTheGitError();
void formatChangedWithPathsScopesDiffToNamedFilesAndLeavesOtherFilesUntouched();
void formatChangedWithPathsIgnoresUnrelatedConflictAndFailsOnNamedConflict();
void oneWorkerAndEightWorkersProduceByteIdenticalResults(std::string_view clangFormat);
void oneInvalidUtf8FileGivesItsErrorWhileOthersStillFormat(std::string_view clangFormat);

// grepTests.cpp
int runGrepTests();

// hardwareTests.cpp
int runHardwareTests();

// inspectTests.cpp
void inspectPeFixturesMatchTheirExpectedJson();
void inspectResolvesADependencyOnlyBesideTheImporterIgnoringCase();
void inspectEveryTruncationOfEachPeFixtureGivesTheFullReportOrANamedError();
void guardedBufferCrashesOnAReadPastTheEnd();
void readPeChecksItsOwnMagicAndSignature();
void inspectRejectsUnsupportedPeByName();
void inspectRejectsAnExportTableCountThatWouldOverAllocate();
void lookupTableEntryPastTheTruncatedFileIsANamedErrorNotACrash();
void inspectElfFixturesMatchTheirExpectedJson();
void elfResolvesThroughRunpathAndIgnoresRpathWhenBothArePresent();
void inspectEveryTruncationOfEachElfFixtureGivesTheFullReportOrANamedError();
void elfRejectsUnsupportedFilesByName();
void elfDoesNotExportAHiddenSymbol();
void elfExportsAGnuUniqueSymbol();
void elfIgnoresTheVersionSymbolsHiddenBit();
void elfStaticBinaryHasNoDynamicSection();
#ifndef _WIN32
void testsBinaryNeedsOnlyGlibc();
#endif
void inspectCommandSkipsReportsAndCountsErrors();
void inspectSortsFilesByTheirFullReportPathNotPerDirectoryLevel();
#ifndef _WIN32
void inspectRejectsAFileNameThatIsNotValidUtf8();
#endif
void inspectReadsPeAndElfInOneRun();
void inspectHelpAndMissingPaths();
void inspectJsonEscapesAndWritesAnEmptyList();
void mapFileGivesTheBytesAndEmptyAndMissingFiles();
int runInspectTests();

// jsonTests.cpp
int runJsonTests();

// keysTests.cpp
int runKeysTests();

// layoutTests.cpp
int runLayoutCommandTests();

// memoryTests.cpp
void memoryHelpValidationAndNativeBoundaryHonorSinks();
#ifdef _WIN32
void nativeMemoryDispatchAndLiteralUnicodeTarget();
void windowLooksUpNoHeapSchemaAfterTheTargetExits();
void windowFoldsTheMovedReallocationsOfAFirstLaunch();
void windowStartsAtTheTargetEntryPoint();
void windowRefusesDotNetAssemblies();
#endif

// optTests.cpp
void optReadsIrStructure();
void optAnalysesLoops();
void optStagesMatchWholeCompile();

// packTests.cpp
int runPackTests();

// planTests.cpp
int runPlanTests();

// psTests.cpp
int runPsTests();
int runLocksTests();

// retroTests.cpp
void retroAggregatesMultiHostCostsSkillsAndSubagents();
void retroCountsEachModelCallAndTokenOnce();
void retroToolsEmitsOneRecordPerCallWithCommandHeads();
void retroSessionsEmitsOneRecordPerSessionFromNestedRoots();
void retroEpisodesExtractsClaimsFailuresCorrectionsAndClusters();
void nudgeAdvisesShellIncumbentsAndNewFunctionsOnly();

// seekTests.cpp
int runSeekTests();
int benchmarkSeek();

// shakeTests.cpp
int runShakeTests();

// shrinkTests.cpp
int runShrinkTests();

// similarTests.cpp
void compileCommandsAreReadFromTheArgumentsForm();
void compileCommandsRejectWhatTheyCannotRead();
void unitFlagsAddWhatEachCommandNeeds();
void irArgumentsForAClStyleCompiler();
void irArgumentsForAGccStyleCompiler();
void irArgumentsDecideTheStyleFromTheCompilerName();
void anArgumentThatLoadsCodeFromInsideTheTopIsNotPassed();
void theCommandLineSplitsAreClangs();
void responseFilesAreExpandedAsClangExpandsThem();
void everyCompileRunsOnlyClangsOwnCompiler();
void aCompilesJobsAreListedOncePerKey();
void pinnedClangsGiveEachCommandItsOwnDriver();
void blockOrderValueNumbersAndConstantsDoNotChangeTokens();
void aReversedComparisonIsADifferentToken();
void lifetimeMarkersAreNotTokens();
void codeReachedOnlyByUnwindingIsNotRead();
void aDirectCallKeepsItsLinkageNameAndAnIndirectOneDoesNot();
void onlyTheUnitsOwnFunctionsAreRead();
void aWindowsPathMatchesWhateverItsCaseAndSeparators();
void foreignInlinedCodeIsOneTokenPerCallSiteAndOwnInlinedCodeStaysExpanded();
void malformedIrIsANamedError();
void aMetadataIntegerIsItsWholeField();
void aDefinitionsSubprogramIsItsAttachmentNotItsName();
void aRenamedFunctionHasTheSameTokensAndTheCacheFollowsItsFiles();
void aHeaderThatShadowsAnIncludedOneIsACacheMissForSimilar();
void repeatsOfAKnownSequenceAreTheLeftMaximalOnes();
void repeatsMatchABruteForceReferenceOnRandomSequences();
JsonValue parseOutput(const Result& result);
// Writes text to the file name, which may have directories, under dir, which ends with a separator:
// the directories that are not there are made.
void writeSourceFile(const std::string& dir, std::string_view name, std::string_view text);
std::string makeSourceTree(std::initializer_list<std::pair<std::string_view, std::string_view>> files, bool plain = false);
// A run's stderr less the line saying the files were walked, git not listing them: for a test of
// something else in a plain `makeSourceTree`.
std::string unwalked(std::string_view err);
int runSimilarTests();

// sortTests.cpp
int runSortTests();

// sourceTests.cpp
int runSourceTests();

// parseTests.cpp
int runParseTests();

// matchTests.cpp
int runMatchTests();

// spellTests.cpp
void spellWordListSkipsHeaderCommentsAndBlanks();
void spellListedWordsAndTheirListedFormsAreKnown(Dictionary& dictionary);
void spellListedStemsGetNoRuleFormsEvenWhenAdded(Dictionary& dictionary);
void spellAddedStemsGetTheRegularForms(Dictionary& dictionary);
void spellPrefixedWordsNeedTheListOrTheAddedWords(Dictionary& dictionary);
void spellReportsCommentWordsWithLinesAndCodePointColumns(Dictionary& dictionary);
void spellSkipsCodeChunks(Dictionary& dictionary);
void spellHandlesApostrophesHyphensCapitalsAndIdentifiers(Dictionary& dictionary);
void spellKnowsAnIdentifierPartWrittenAlone(Dictionary& dictionary);
void spellCommandReportsUnknownWordsAndPassesCleanFiles();
void spellFilesReportsOnlyLinesThatDifferFromTheBase();
void spellFilesKnowsIdentifiersFromLaterFiles();
void spellArgumentsFollowFormats();
void spellChangedWithPathsScopesChecksToModifiedLinesOfNamedFiles();

// tidyTests.cpp
int runLlvmCommandTests(std::string_view command);

// traitsTests.cpp
int runTraitsCommandTests();

// watchTests.cpp
int runWatchTests();
