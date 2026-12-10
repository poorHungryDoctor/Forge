// Tests of inspect.cpp, run by tests.cpp.
#include "tests.h"

// --- forge inspect: reading PE files (inspect design, "5. forge inspect"). ---

// forge inspect on each fixture directory prints exactly its committed expected JSON (design
// "Tests, written first"): the fixtures are finished, committed input, never edited to match code.
void inspectPeFixturesMatchTheirExpectedJson()
{
    std::string fixtures = fixturesDirectory();
    withCurrentDirectory(fixtures,
                         [&] {
                             struct Case {
                                 std::string dir;
                                 int count;
                             };
                             Case cases[] = { { "peX64", 3 }, { "peArm64", 3 }, { "peMsvc", 1 } };
                             for (const Case& c : cases) {
                                 Result r = runForge({ "inspect", c.dir });
                                 auto expected = readFile(c.dir + ".json");
                                 CHECK(expected.has_value());
                                 CHECK(r.code == 0);
                                 if (expected)
                                     CHECK(r.out == *expected);
                                 CHECK(r.err.ends_with("forge inspect: " + std::to_string(c.count) + " read, 0 skipped, 0 errors\n"));
                             }
                         });
}

// resolveNeeded finds a dependency only in the importer's own directory, ignoring case, and never
// resolves an API set even when a file of that name sits right beside it (design "Resolution",
// "Tests, written first").
void inspectResolvesADependencyOnlyBesideTheImporterIgnoringCase()
{
    std::string fixtures = fixturesDirectory();
    auto mainBytes = readFile(fixtures + "peX64/main.dll");
    auto depBytes = readFile(fixtures + "peX64/dep.dll");
    auto lazyBytes = readFile(fixtures + "peX64/lazy.dll");
    CHECK(mainBytes.has_value() && depBytes.has_value() && lazyBytes.has_value());
    if (!mainBytes || !depBytes || !lazyBytes)
        return;

    auto mainReport = readPe("a/main.dll", *mainBytes);
    auto depReport = readPe("a/DEP.DLL", *depBytes);
    auto lazyElsewhere = readPe("b/lazy.dll", *lazyBytes);
    auto apiSetFile = readPe("a/api-ms-win-core-fixture-l1-1-0.dll", *lazyBytes);
    CHECK(mainReport.has_value() && depReport.has_value() && lazyElsewhere.has_value() && apiSetFile.has_value());
    if (!mainReport || !depReport || !lazyElsewhere || !apiSetFile)
        return;

    std::vector<BinaryReport> reports{ *mainReport, *depReport, *lazyElsewhere, *apiSetFile };
    resolveNeeded(reports);
    const BinaryReport& resolvedMain = reports[0];
    CHECK(resolvedMain.needed.size() == 3);
    for (const NeededLibrary& lib : resolvedMain.needed) {
        if (lib.name == "dep.dll")
            CHECK(lib.resolved == "a/DEP.DLL");
        else if (lib.name == "lazy.dll")
            CHECK(!lib.resolved.has_value());
        else if (lib.apiSet)
            CHECK(!lib.resolved.has_value());
        else
            CHECK(false); // an unexpected needed entry
    }
}

// Every truncation of every PE fixture gives readPe either the full file's report or a named error,
// never a crash or a read past the buffer (design "Tests, written first"), proven with a
// GuardedBuffer so a read past the end would crash the tests instead of reading garbage.
void inspectEveryTruncationOfEachPeFixtureGivesTheFullReportOrANamedError()
{
    std::string fixtures = fixturesDirectory();
    std::vector<std::string> files = { fixtures + "peX64/dep.dll", fixtures + "peX64/lazy.dll", fixtures + "peX64/main.dll",
                                       fixtures + "peArm64/dep.dll", fixtures + "peArm64/lazy.dll", fixtures + "peArm64/main.dll",
                                       fixtures + "peMsvc/forwarded.dll" };
    for (const std::string& file : files) {
        auto contents = readFile(file);
        CHECK(contents.has_value());
        if (!contents)
            continue;
        auto full = readPe(file, *contents);
        CHECK(full.has_value());

        int errors = 0;
        for (std::size_t length = 0; length < contents->size(); ++length) {
            GuardedBuffer guarded(std::string_view(*contents).substr(0, length));
            auto result = readPe(file, guarded.bytes());
            if (result)
                CHECK(full.has_value() && *result == *full);
            else
                ++errors;
        }
        CHECK(errors != 0); // the check saw real failures, not just successes
    }
}

// Proves GuardedBuffer's guard page really is inaccessible: a child that reads one byte past it
// must not exit 0 (design "Tests, written first").
void guardedBufferCrashesOnAReadPastTheEnd()
{
    ProcessResult r = runSelfChild({ "--child", "guard" });
#if __has_feature(address_sanitizer)
    if (r.exitCode != 0 && r.err.find("AddressSanitizer:") != std::string::npos &&
        r.err.find("READ memory access") != std::string::npos)
        return;
#endif
#ifdef _WIN32
    CHECK(r.exitCode == static_cast<int>(0xC0000005));
#else
    CHECK(r.exitCode == 128 + SIGSEGV);
#endif
}

// The file offsets of a few PE fields inside bytes, computed independently of inspect.cpp so the
// mutation tests below can flip them without depending on forge's own parser. sectionTable,
// numberOfSections: so a test that needs a section's own fields (the last one, say) need not
// recompute them.
struct PeFieldOffsets {
    std::size_t machine;
    std::size_t optionalHeaderMagic;
    std::size_t firstDelayLoadAttributes;
    std::size_t exportDirectory;
    std::size_t importDirectory;
    std::size_t sectionTable;
    std::uint16_t numberOfSections;
};

std::uint16_t readLe16ForTest(std::string_view bytes, std::size_t offset)
{
    return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset]) |
                                      (static_cast<unsigned char>(bytes[offset + 1]) << 8));
}

std::uint32_t readLe32ForTest(std::string_view bytes, std::size_t offset)
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3])) << 24);
}

// As readLe32ForTest, 8 bytes: used by the ELF tests below, whose section-header fields are 64-bit.
std::uint64_t readLe64ForTest(std::string_view bytes, std::size_t offset)
{
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
    return value;
}

// The file offset rva maps to by the design's rule (inspect design, "5. forge inspect"), or 0 if no
// section covers it: a test-local reimplementation of resolveRva's section lookup, independent of
// inspect.cpp's own.
std::size_t rvaToFileOffsetForTest(std::string_view bytes, std::size_t sectionTable, std::uint16_t numberOfSections,
                                   std::uint32_t rva)
{
    for (std::uint16_t s = 0; s < numberOfSections; ++s) {
        std::size_t entry = sectionTable + 40 * s;
        std::uint32_t virtualSize = readLe32ForTest(bytes, entry + 8);
        std::uint32_t virtualAddress = readLe32ForTest(bytes, entry + 12);
        std::uint32_t sizeOfRawData = readLe32ForTest(bytes, entry + 16);
        std::uint32_t pointerToRawData = readLe32ForTest(bytes, entry + 20);
        std::uint32_t span = std::max(virtualSize, sizeOfRawData);
        if (rva >= virtualAddress && rva < virtualAddress + span)
            return pointerToRawData + (rva - virtualAddress);
    }
    return 0;
}

PeFieldOffsets locatePeFields(std::string_view bytes)
{
    std::uint32_t lfanew = readLe32ForTest(bytes, 0x3C);
    std::size_t coff = lfanew + 4;
    std::uint16_t numberOfSections = readLe16ForTest(bytes, coff + 2);
    std::uint16_t sizeOfOptionalHeader = readLe16ForTest(bytes, coff + 16);
    std::size_t optOffset = lfanew + 24;
    std::uint32_t numberOfRvaAndSizes = readLe32ForTest(bytes, optOffset + 108);
    CHECK(numberOfRvaAndSizes > 13);
    std::uint32_t exportRva = readLe32ForTest(bytes, optOffset + 112 + 8 * 0);
    std::uint32_t importRva = readLe32ForTest(bytes, optOffset + 112 + 8 * 1);
    std::uint32_t delayRva = readLe32ForTest(bytes, optOffset + 112 + 8 * 13);
    std::size_t sectionTable = optOffset + sizeOfOptionalHeader;

    std::size_t exportFileOffset = rvaToFileOffsetForTest(bytes, sectionTable, numberOfSections, exportRva);
    std::size_t importFileOffset = rvaToFileOffsetForTest(bytes, sectionTable, numberOfSections, importRva);
    std::size_t delayFileOffset = rvaToFileOffsetForTest(bytes, sectionTable, numberOfSections, delayRva);
    CHECK(exportFileOffset != 0);
    CHECK(importFileOffset != 0);
    CHECK(delayFileOffset != 0);
    return PeFieldOffsets{ coff, optOffset, delayFileOffset, exportFileOffset, importFileOffset, sectionTable, numberOfSections };
}

// Writes value as 4 little-endian bytes into bytes at offset, for the mutation tests below.
void setLe32ForTest(std::string& bytes, std::size_t offset, std::uint32_t value)
{
    for (std::size_t i = 0; i < 4; ++i)
        bytes[offset + i] = static_cast<char>((value >> (8 * i)) & 0xFF);
}

// readPe checks its own preconditions rather than trusting the caller (inspect design, "5. forge
// inspect"): text with no PE structure at all is rejected for missing the "MZ" magic, not
// misreported as some downstream field being wrong; main.dll's own bytes with the signature's first
// byte changed name the missing "PE\0\0" signature and the exact offset checked.
void readPeChecksItsOwnMagicAndSignature()
{
    auto notPe = readPe("x.dll", "just text\n");
    CHECK(!notPe.has_value());
    if (!notPe)
        CHECK(notPe.error() == "not a PE file: x.dll");

    auto empty = readPe("x.dll", "");
    CHECK(!empty.has_value());
    if (!empty)
        CHECK(empty.error() == "not a PE file: x.dll");

    auto original = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(original.has_value());
    if (!original)
        return;
    std::uint32_t lfanew = readLe32ForTest(*original, 0x3C);
    std::string mutated = *original;
    mutated[lfanew] = 'X'; // was 'P' of "PE\0\0"
    auto badSignature = readPe("x.dll", mutated);
    CHECK(!badSignature.has_value());
    if (!badSignature)
        CHECK(badSignature.error() == "PE signature not found at offset " + std::to_string(lfanew) + ": x.dll");
}

// Four named errors from main.dll's own bytes, each from one changed field (design "Tests, written
// first" 5): an unsupported PE32 optional header magic, an unsupported machine, a delay-load
// descriptor whose Attributes clears the "fields are RVAs" bit, and a name that is not valid UTF-8,
// its offset given exactly.
void inspectRejectsUnsupportedPeByName()
{
    auto original = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(original.has_value());
    if (!original)
        return;
    PeFieldOffsets offsets = locatePeFields(*original);

    {
        std::string mutated = *original;
        mutated[offsets.optionalHeaderMagic] = static_cast<char>(0x0B);
        mutated[offsets.optionalHeaderMagic + 1] = static_cast<char>(0x01);
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "PE32 (32-bit) not supported: x.dll");
    }
    {
        std::string mutated = *original;
        mutated[offsets.machine] = static_cast<char>(0x4C);
        mutated[offsets.machine + 1] = static_cast<char>(0x01);
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "PE machine 0x014c not supported: x.dll");
    }
    {
        std::string mutated = *original;
        mutated[offsets.firstDelayLoadAttributes] = 0;
        mutated[offsets.firstDelayLoadAttributes + 1] = 0;
        mutated[offsets.firstDelayLoadAttributes + 2] = 0;
        mutated[offsets.firstDelayLoadAttributes + 3] = 0;
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "delay-load descriptor with virtual addresses not supported: x.dll");
    }
    {
        std::string mutated = *original;
        std::size_t at = mutated.find("namedExport");
        CHECK(at != std::string::npos);
        mutated[at] = static_cast<char>(0xFF);
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "name at offset " + std::to_string(at) + " is not valid UTF-8: x.dll");
    }
}

// A crafted NumberOfFunctions or NumberOfNames of 0xFFFFFFFF must not allocate a table of that size
// before checking it fits in the file: a many-GB allocation attempt is itself a denial of service.
// resolveRva checks the whole table's extent (with a 64-bit length, so the multiplication cannot
// overflow first) before any vector is sized, so the usual "not in the file" error comes back
// naming the table, using the same AddressOfFunctions/AddressOfNames the file already had.
void inspectRejectsAnExportTableCountThatWouldOverAllocate()
{
    auto original = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(original.has_value());
    if (!original)
        return;
    PeFieldOffsets offsets = locatePeFields(*original);
    std::uint32_t addressOfFunctions = readLe32ForTest(*original, offsets.exportDirectory + 28);
    std::uint32_t addressOfNames = readLe32ForTest(*original, offsets.exportDirectory + 32);

    auto hexTrimmedForTest = [](std::uint32_t value) {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "%x", value);
        return std::string(buffer);
    };

    {
        std::string mutated = *original;
        setLe32ForTest(mutated, offsets.exportDirectory + 20, 0xFFFFFFFFu); // NumberOfFunctions
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() ==
                  "export address table at RVA 0x" + hexTrimmedForTest(addressOfFunctions) + " is not in the file: x.dll");
    }
    {
        std::string mutated = *original;
        setLe32ForTest(mutated, offsets.exportDirectory + 24, 0xFFFFFFFFu); // NumberOfNames
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "export name table at RVA 0x" + hexTrimmedForTest(addressOfNames) + " is not in the file: x.dll");
    }
}

// The lookup-table entry read must be bounds-checked against the actual buffer, not just against
// resolveRva's SizeOfRawData check (which only asks whether the section still claims to hold the
// bytes, not whether the file actually does): the first import descriptor's OriginalFirstThunk is
// pointed at the last 8 bytes the last section's header still claims, and then those bytes are cut
// off the file. resolveRva passes (the section header did not change), so only readLe's own check
// against bytes.size() can catch it; run through a GuardedBuffer so a missing check reads the guard
// page and crashes instead of returning the named error.
void lookupTableEntryPastTheTruncatedFileIsANamedErrorNotACrash()
{
    auto original = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(original.has_value());
    if (!original)
        return;
    PeFieldOffsets offsets = locatePeFields(*original);
    CHECK(offsets.numberOfSections > 0);
    CHECK(original->size() > 8);

    std::size_t lastEntry = offsets.sectionTable + 40 * (offsets.numberOfSections - 1);
    std::uint32_t lastVirtualAddress = readLe32ForTest(*original, lastEntry + 12);
    std::uint32_t lastSizeOfRawData = readLe32ForTest(*original, lastEntry + 16);
    CHECK(lastSizeOfRawData >= 8);
    std::uint32_t lastEightRva = lastVirtualAddress + lastSizeOfRawData - 8;

    std::string mutated = original->substr(0, original->size() - 8);
    setLe32ForTest(mutated, offsets.importDirectory + 0, lastEightRva); // OriginalFirstThunk

    GuardedBuffer guarded(mutated);
    auto result = readPe("x.dll", guarded.bytes());
    CHECK(!result.has_value());
    if (!result) {
        CHECK(result.error().find("import lookup table") != std::string::npos);
        CHECK(result.error().find("past end of file") != std::string::npos);
    }
}

// --- forge inspect: reading ELF files (inspect design, "5. forge inspect"). ---

// forge inspect on each ELF fixture directory prints exactly its committed expected JSON (inspect
// design, "Tests, written first"): the fixtures are finished, committed input, never edited to
// match code. Pins the soname, the needed list, RUNPATH against RPATH, the weak, protected and
// versioned exports, the unversioned import, glibc's real version requirements, and PIE against
// ET_EXEC.
void inspectElfFixturesMatchTheirExpectedJson()
{
    std::string fixtures = fixturesDirectory();
    withCurrentDirectory(fixtures,
                         [&] {
                             struct Case {
                                 std::string dir;
                                 int count;
                             };
                             Case cases[] = { { "elfX64", 4 }, { "elfArm64", 4 }, { "elfGnu", 3 } };
                             for (const Case& c : cases) {
                                 Result r = runForge({ "inspect", c.dir });
                                 auto expected = readFile(c.dir + ".json");
                                 CHECK(expected.has_value());
                                 CHECK(r.code == 0);
                                 if (expected)
                                     CHECK(r.out == *expected);
                                 CHECK(r.err.ends_with("forge inspect: " + std::to_string(c.count) + " read, 0 skipped, 0 errors\n"));
                             }
                         });
}

// resolveNeeded's ELF branch prefers DT_RUNPATH over DT_RPATH and expands $ORIGIN to the importer's
// own directory (inspect design, "Output", "Tests, written first").
void elfResolvesThroughRunpathAndIgnoresRpathWhenBothArePresent()
{
    std::string fixtures = fixturesDirectory();
    auto fixtureBytes = readFile(fixtures + "elfX64/libfixture.so");
    auto depBytes = readFile(fixtures + "elfX64/libdep.so");
    CHECK(fixtureBytes.has_value() && depBytes.has_value());
    if (!fixtureBytes || !depBytes)
        return;

    auto fixtureReport = readElf("a/libfixture.so", *fixtureBytes);
    auto depReport = readElf("a/lib/libdep.so", *depBytes);
    CHECK(fixtureReport.has_value() && depReport.has_value());
    if (!fixtureReport || !depReport)
        return;

    std::vector<BinaryReport> reports{ *fixtureReport, *depReport };
    resolveNeeded(reports);
    CHECK(reports[0].needed.size() == 1);
    if (reports[0].needed.size() == 1)
        CHECK(reports[0].needed[0].resolved == "a/lib/libdep.so");

    // Written by hand: DT_RUNPATH set to a directory without the library, DT_RPATH set to the
    // directory that actually holds it. The loader ignores DT_RPATH whenever DT_RUNPATH exists, so
    // this must resolve to nothing (one of review's named mutants: "read DT_RPATH when DT_RUNPATH
    // exists").
    BinaryReport importer;
    importer.path = "b/importer.so";
    importer.format = "elf";
    importer.machine = "x86-64";
    importer.kind = "library";
    // Both are written with $ORIGIN so that either would resolve if it were used: with a plain
    // relative directory the rpath entry could never match, and the check would hold whichever list
    // the code searched.
    importer.runpath = { "$ORIGIN/empty" };
    importer.rpath = { "$ORIGIN/holds" };
    importer.needed = { NeededLibrary{ "target.so", false, false, std::nullopt } };

    BinaryReport target;
    target.path = "b/holds/target.so";
    target.format = "elf";
    target.machine = "x86-64";
    target.kind = "library";

    std::vector<BinaryReport> secondReports{ importer, target };
    resolveNeeded(secondReports);
    CHECK(!secondReports[0].needed[0].resolved.has_value());
}

// Every truncation of every ELF fixture gives readElf either the full file's report or a named
// error, never a crash or a read past the buffer (inspect design, "Tests, written first"), as
// inspectEveryTruncationOfEachPeFixtureGivesTheFullReportOrANamedError proves for PE, through a
// GuardedBuffer so a read past the end would crash the tests instead of reading garbage.
void inspectEveryTruncationOfEachElfFixtureGivesTheFullReportOrANamedError()
{
    std::string fixtures = fixturesDirectory();
    std::vector<std::string> files = { fixtures + "elfX64/executable",
                                       fixtures + "elfX64/libdep.so",
                                       fixtures + "elfX64/libfixture.so",
                                       fixtures + "elfX64/libfixtureRpath.so",
                                       fixtures + "elfArm64/executable",
                                       fixtures + "elfArm64/libdep.so",
                                       fixtures + "elfArm64/libfixture.so",
                                       fixtures + "elfArm64/libfixtureRpath.so",
                                       fixtures + "elfGnu/executable",
                                       fixtures + "elfGnu/libglibcFixture.so",
                                       fixtures + "elfGnu/noPieExecutable" };
    for (const std::string& file : files) {
        auto contents = readFile(file);
        CHECK(contents.has_value());
        if (!contents)
            continue;
        auto full = readElf(file, *contents);
        CHECK(full.has_value());

        int errors = 0;
        for (std::size_t length = 0; length < contents->size(); ++length) {
            GuardedBuffer guarded(std::string_view(*contents).substr(0, length));
            auto result = readElf(file, guarded.bytes());
            if (result)
                CHECK(full.has_value() && *result == *full);
            else
                ++errors;
        }
        CHECK(errors != 0); // the check saw real failures, not just successes
    }
}

// Four named errors from libfixture.so's own bytes, each from one changed field (inspect design,
// "Tests, written first"): an unsupported EI_CLASS, EI_DATA, e_machine and e_type, each named with
// the exact decimal value read.
void elfRejectsUnsupportedFilesByName()
{
    auto original = readFile(fixturesDirectory() + "elfX64/libfixture.so");
    CHECK(original.has_value());
    if (!original)
        return;

    {
        std::string mutated = *original;
        mutated[4] = static_cast<char>(1); // EI_CLASS: was 2 (ELFCLASS64)
        auto result = readElf("x.so", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "32-bit ELF not supported: x.so");
    }
    {
        std::string mutated = *original;
        mutated[5] = static_cast<char>(2); // EI_DATA: was 1 (ELFDATA2LSB)
        auto result = readElf("x.so", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "big-endian ELF not supported: x.so");
    }
    {
        std::string mutated = *original;
        mutated[18] = static_cast<char>(40); // e_machine: was 62 (EM_X86_64)
        mutated[19] = 0;
        auto result = readElf("x.so", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "ELF machine 40 not supported: x.so");
    }
    {
        std::string mutated = *original;
        mutated[16] = static_cast<char>(1); // e_type: was 3 (ET_DYN)
        mutated[17] = 0;
        auto result = readElf("x.so", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "ELF type 1 not supported: x.so");
    }
}

// The file offset of a dynamic symbol's st_other byte, found by walking the section headers
// independently of inspect.cpp's own ELF reader, as locatePeFields does for PE, so the mutation
// test below does not depend on forge's own parsing to find what it then mutates.
struct ElfSymbolLocation {
    std::size_t entry = 0;         // the symbol's own 24-byte table entry
    std::size_t index = 0;         // its index in the table
    std::size_t versionEntry = 0;  // its 2-byte .gnu.version entry, or 0 when the file has no such section
};

ElfSymbolLocation locateElfDynamicSymbol(std::string_view bytes, std::string_view symbolName)
{
    std::size_t shoff = static_cast<std::size_t>(readLe64ForTest(bytes, 40));
    std::uint16_t shentsize = readLe16ForTest(bytes, 58);
    std::uint16_t shnum = readLe16ForTest(bytes, 60);

    std::size_t dynsymOffset = 0;
    std::size_t dynsymSize = 0;
    std::size_t dynsymEntsize = 0;
    std::uint32_t dynsymLink = 0;
    std::size_t versymOffset = 0;
    for (std::uint16_t s = 0; s < shnum; ++s) {
        std::size_t entry = shoff + static_cast<std::size_t>(shentsize) * s;
        std::uint32_t type = readLe32ForTest(bytes, entry + 4);
        if (type == 11) // SHT_DYNSYM
        {
            dynsymOffset = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 24));
            dynsymSize = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 32));
            dynsymLink = readLe32ForTest(bytes, entry + 40);
            dynsymEntsize = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 56));
        } else if (type == 0x6FFFFFFF) // SHT_GNU_versym
        {
            versymOffset = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 24));
        }
    }
    CHECK(dynsymEntsize != 0);

    std::size_t stringsOffset = 0;
    if (dynsymLink < shnum) {
        std::size_t entry = shoff + static_cast<std::size_t>(shentsize) * dynsymLink;
        stringsOffset = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 24));
    }

    std::size_t count = dynsymEntsize == 0 ? 0 : dynsymSize / dynsymEntsize;
    for (std::size_t i = 1; i < count; ++i) {
        std::size_t entry = dynsymOffset + dynsymEntsize * i;
        std::uint32_t nameOffset = readLe32ForTest(bytes, entry);
        std::size_t nameAt = stringsOffset + nameOffset;
        std::size_t end = nameAt;
        while (bytes[end] != '\0')
            ++end;
        if (bytes.substr(nameAt, end - nameAt) == symbolName)
            return ElfSymbolLocation{ entry, i, versymOffset == 0 ? 0 : versymOffset + 2 * i };
    }
    CHECK(false); // the symbol must be found: a test bug, not an expected outcome
    return ElfSymbolLocation{};
}

// No linker puts a hidden symbol in .dynsym, so this patches one in directly: setting namedExport's
// st_other to STV_HIDDEN removes it from exports while the other three (weak, protected and data)
// stay (inspect design, "Tests, written first"; one of review's named mutants: "report hidden
// symbols as exports").
void elfDoesNotExportAHiddenSymbol()
{
    auto original = readFile(fixturesDirectory() + "elfX64/libfixture.so");
    CHECK(original.has_value());
    if (!original)
        return;
    auto before = readElf("x.so", *original);
    CHECK(before.has_value());
    if (!before)
        return;
    CHECK(before->exports.size() == 4);

    std::string mutated = *original;
    ElfSymbolLocation named = locateElfDynamicSymbol(mutated, "namedExport");
    mutated[named.entry + 5] = static_cast<char>(2); // st_other: STV_HIDDEN

    auto after = readElf("x.so", mutated);
    CHECK(after.has_value());
    if (!after)
        return;
    CHECK(after->exports.size() == 3);
    for (const ExportedSymbol& symbol : after->exports)
        CHECK(symbol.name != "namedExport");
}

// A GNU_UNIQUE binding is exported like a global one. No linker used here emits that binding, and
// only a real libstdc++ carries them (106 in the glibc 2.31 copy this laptop measured), so this
// sets weakExport's binding to it and checks the symbol stays in exports.
void elfExportsAGnuUniqueSymbol()
{
    auto original = readFile(fixturesDirectory() + "elfX64/libfixture.so");
    CHECK(original.has_value());
    if (!original)
        return;

    std::string mutated = *original;
    ElfSymbolLocation weak = locateElfDynamicSymbol(mutated, "weakExport");
    unsigned char info = static_cast<unsigned char>(mutated[weak.entry + 4]);
    mutated[weak.entry + 4] = static_cast<char>((10u << 4) | (info & 0x0Fu)); // STB_GNU_UNIQUE, same type

    auto report = readElf("x.so", mutated);
    CHECK(report.has_value());
    if (!report)
        return;
    CHECK(report->exports.size() == 4);
    bool found = false;
    for (const ExportedSymbol& symbol : report->exports)
        if (symbol.name == "weakExport")
            found = true;
    CHECK(found);
}

// Bit 15 of a .gnu.version entry marks a non-default version; it is not part of the index. Every
// version name in these fixtures is defined once, so no fixture sets it: this does, and the export
// must keep its version instead of losing it to an index no version definition matches.
void elfIgnoresTheVersionSymbolsHiddenBit()
{
    auto original = readFile(fixturesDirectory() + "elfX64/libfixture.so");
    CHECK(original.has_value());
    if (!original)
        return;

    std::string mutated = *original;
    ElfSymbolLocation named = locateElfDynamicSymbol(mutated, "namedExport");
    CHECK(named.versionEntry != 0);
    unsigned char high = static_cast<unsigned char>(mutated[named.versionEntry + 1]);
    mutated[named.versionEntry + 1] = static_cast<char>(high | 0x80u);

    auto report = readElf("x.so", mutated);
    CHECK(report.has_value());
    if (!report)
        return;
    bool checked = false;
    for (const ExportedSymbol& symbol : report->exports)
        if (symbol.name == "namedExport") {
            CHECK(symbol.version == "FIXTURE_1.0");
            checked = true;
        }
    CHECK(checked);
}

// A statically linked executable (fixtures/elfStatic) has no SHT_DYNAMIC section: readElf gives an
// executable with none of the dynamic-only fields (inspect design, "Tests, written first").
void elfStaticBinaryHasNoDynamicSection()
{
    std::string path = fixturesDirectory() + "elfStatic/executable";
    auto bytes = readFile(path);
    CHECK(bytes.has_value());
    if (!bytes)
        return;
    auto report = readElf(path, *bytes);
    CHECK(report.has_value());
    if (!report)
        return;
    CHECK(report->kind == "executable");
    CHECK(report->needed.empty());
    CHECK(report->imports.empty());
    CHECK(report->exports.empty());
    CHECK(report->requiredVersions.empty());
}

#ifndef _WIN32
// On Linux forge links glibc dynamically, since libclang, which forge keys loads, cannot be loaded
// into a static binary (it crashed in clang_createIndex in CI), and everything else statically, so
// the binary needs only glibc's own libraries.
void testsBinaryNeedsOnlyGlibc()
{
    auto bytes = readFile(testExecutablePath());
    CHECK(bytes.has_value());
    if (!bytes)
        return;
    auto report = readElf(testExecutablePath(), *bytes);
    CHECK(report.has_value());
    if (!report)
        return;
    CHECK(!report->needed.empty());
    for (const NeededLibrary& library : report->needed) {
        const std::string& name = library.name;
        bool glibc = name.starts_with("libc.so") || name.starts_with("libm.so") || name.starts_with("ld-linux");
        if (!glibc)
            std::fprintf(stderr, "the tests binary needs %s, which is not part of glibc\n", name.c_str());
        CHECK(glibc);
    }
}
#else
// The libraries `report` names that Windows loads before the entry point runs, other than those
// that resolve to ntdll.dll, kernel32.dll or kernelbase.dll, which every process has mapped by then
// (and, in a `--san` build, the ASan runtime). An API set such as api-ms-win-core-synch-l1-2-0.dll,
// which the windows-2025 runner's STL imports and this laptop's does not, resolves to kernelbase:
// `GetModuleHandle` follows the API set schema, and gives null for a set hosted by a DLL that is
// not mapped (api-ms-win-core-com resolves to combase). build.sh delay-loads every other DLL forge
// links (README "Build", startup).
std::vector<std::string> eagerImportsBeyondKernel32(const BinaryReport& report)
{
    const std::array<HMODULE, 3> mapped = { GetModuleHandleW(L"ntdll.dll"), GetModuleHandleW(L"kernel32.dll"),
                                            GetModuleHandleW(L"kernelbase.dll") };
    std::vector<std::string> eager;
    for (const NeededLibrary& library : report.needed) {
        std::string lower = library.name;
        std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        HMODULE host = GetModuleHandleW(utf8ToUtf16(library.name).c_str());
        bool core = host && std::ranges::find(mapped, host) != mapped.end();
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
        core = core || lower.starts_with("clang_rt.asan");
#endif
#endif
        if (!library.delayLoad && !core)
            eager.push_back(library.name);
    }
    return eager;
}

// forge.exe and tests.exe load only kernel32 and ntdll at startup and delay-load at least one DLL
// (so the check read a real import table); main.dll, which loads dep.dll and an API set at startup,
// fails the same check.
void forgeLoadsOnlyKernel32AndNtdllAtStartup()
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    for (const std::string& path : { executable, forge }) {
        auto bytes = readFile(path);
        CHECK(bytes.has_value());
        if (!bytes)
            continue;
        auto report = readPe(path, *bytes);
        CHECK(report.has_value());
        if (!report)
            continue;
        for (const std::string& name : eagerImportsBeyondKernel32(*report))
            std::fprintf(stderr, "%s loads %s at startup; add it to build.sh's delayLoaded\n", path.c_str(), name.c_str());
        CHECK(eagerImportsBeyondKernel32(*report).empty());
        CHECK(std::ranges::count_if(report->needed, &NeededLibrary::delayLoad) >= 1);
    }
    auto mainBytes = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(mainBytes.has_value());
    if (!mainBytes)
        return;
    auto main = readPe("main.dll", *mainBytes);
    CHECK(main.has_value());
    if (main)
        CHECK((eagerImportsBeyondKernel32(*main) == std::vector<std::string>{ "dep.dll", "api-ms-win-core-fixture-l1-1-0.dll" }));

    // An API set hosted by kernelbase costs nothing at startup; one hosted by a DLL that is not
    // mapped (combase) does.
    BinaryReport apiSets;
    for (const char* name : { "api-ms-win-core-synch-l1-2-0.dll", "api-ms-win-core-com-l1-1-0.dll" }) {
        NeededLibrary library;
        library.name = name;
        library.apiSet = true;
        apiSets.needed.push_back(library);
    }
    CHECK((eagerImportsBeyondKernel32(apiSets) == std::vector<std::string>{ "api-ms-win-core-com-l1-1-0.dll" }));
}

// A delay-loaded DLL that does not load, or lacks a function forge calls, is a named error and exit
// code 1, not an unhandled exception (0xC06D007E, 0xC06D007F). Windows looks beside the executable
// first for a DLL that is not a KnownDLL, so a copy of forge.exe with a non-DLL file named after
// each of those it links still starts and prints its version: it loads none of them at startup.
void delayLoadFailureIsANamedError()
{
    const std::string executable = testExecutablePath();
    auto forgeBytes = readFile(executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe");
    auto depBytes = readFile(fixturesDirectory() + "peX64/dep.dll");
    CHECK(forgeBytes.has_value());
    CHECK(depBytes.has_value());
    if (!forgeBytes || !depBytes)
        return;
    const std::string dir = makeTempDir();
    const std::string forge = dir + "forge.exe";
    writeFixture(forge, *forgeBytes);
    for (const char* name : { "dbghelp.dll", "powrprof.dll", "cfgmgr32.dll", "iphlpapi.dll", "RstrtMgr.dll" })
        writeFixture(dir + name, "not a DLL\n");
    // Neither an eager import's load failure nor an unhandled exception may open a dialog that
    // would hang the build; the children inherit this mode.
    UINT previousMode = SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);

    auto version = runProcess(forge, std::vector<std::string>{ "--version" }, "");
    CHECK(version.has_value());
    if (version) {
        CHECK(version->exitCode == 0);
        CHECK(version->out.starts_with("forge "));
    }
    // forge locks also calls IPHLPAPI (for ports); leave only RstrtMgr's stand-in to fail.
    for (const char* name : { "dbghelp.dll", "powrprof.dll", "cfgmgr32.dll", "iphlpapi.dll" })
        CHECK(DeleteFileW(utf8ToUtf16(dir + name).c_str()));
    auto notLoaded = runProcess(forge, std::vector<std::string>{ "locks", forge }, "");
    CHECK(notLoaded.has_value());
    if (notLoaded) {
        CHECK(notLoaded->exitCode == 1);
        CHECK(notLoaded->err == "forge: cannot load RstrtMgr.DLL for RmStartSession: Windows error 193\n");
    }
    writeFixture(dir + "RstrtMgr.dll", *depBytes); // a real DLL, without RmStartSession
    auto noFunction = runProcess(forge, std::vector<std::string>{ "locks", forge }, "");
    CHECK(noFunction.has_value());
    if (noFunction) {
        CHECK(noFunction->exitCode == 1);
        CHECK(noFunction->err == "forge: RstrtMgr.DLL has no RmStartSession: Windows error 127\n");
    }
    SetErrorMode(previousMode);
    removeAll(dir);
    // An import by ordinal (forge imports WS2_32's #15) has no name to print.
    CHECK(delayLoadFailureMessage(false, "WS2_32.dll", nullptr, 15, 127) == "forge: WS2_32.dll has no #15: Windows error 127\n");
}
#endif

// `forge inspect` on a directory skips non-PE/ELF files and counts them, gives a file with the ELF
// magic but an unsupported EI_CLASS byte its own named error, and reports main.dll; on file
// arguments a non-PE/ELF name and a missing file are each their own named error (design "Command",
// "Tests, written first").
void inspectCommandSkipsReportsAndCountsErrors()
{
    auto mainBytes = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(mainBytes.has_value());
    if (!mainBytes)
        return;
    std::string dir = makeTempDir();
    writeFixture(dir + "main.dll", *mainBytes);
    writeFixture(dir + "notes.txt", "just text\n");
    writeFixture(dir + "empty.dll", "");
    writeFixture(dir + "elf.so", std::string("\x7F", 1) + "ELFextra"); // real ELF magic, EI_CLASS byte 'e'

    std::string dirArgument = dir; // ends with the platform separator: exercises "not doubled"
    std::string reportDir = dirArgument;
#ifdef _WIN32
    reportDir = slashes(std::move(reportDir));
#endif
    if (!reportDir.empty() && reportDir.back() == '/')
        reportDir.pop_back();

    Result r = runForge({ "inspect", dirArgument });
    CHECK(r.code == 2);
    CHECK(r.out.find("\"path\":\"" + reportDir + "/main.dll\"") != std::string::npos);
    std::size_t pathCount = 0;
    for (std::size_t pos = r.out.find("\"path\":"); pos != std::string::npos; pos = r.out.find("\"path\":", pos + 1))
        ++pathCount;
    CHECK(pathCount == 1);
    CHECK(r.err.find("forge inspect: 32-bit ELF not supported: " + reportDir + "/elf.so\n") != std::string::npos);
    CHECK(r.err.ends_with("forge inspect: 1 read, 2 skipped, 1 errors\n"));

    std::string notesPath = dir + "notes.txt";
    std::string mainPath = dir + "main.dll";
    std::string missingPath = dir + "missing.dll";
    std::string reportNotes = reportDir + "/notes.txt";
    std::string reportMissing = reportDir + "/missing.dll";

    Result r2 = runForge({ "inspect", notesPath, mainPath, missingPath });
    CHECK(r2.code == 2);
    CHECK(r2.out.find("\"path\":\"" + reportDir + "/main.dll\"") != std::string::npos);
    CHECK(r2.err.find("forge inspect: not a PE or ELF file: " + reportNotes + "\n") != std::string::npos);
    CHECK(r2.err.find("forge inspect: cannot read " + reportMissing + ": ") != std::string::npos);
    CHECK(r2.err.ends_with("forge inspect: 1 read, 0 skipped, 2 errors\n"));

    removeAll(dir);
}

// A directory's files are sorted by their full report path, not by comparing each directory level's
// own name (design "Command": "sorted by report path, byte order"; "not sorting a directory's
// files" is a listed mutant). A subdirectory's own name always sorts before any sibling it prefixes
// ("sub" before "sub!.dll", since a name sorts before any name it is a byte-prefix of), so
// enumerating each level in its own order and only then descending would visit "sub" (so
// "sub/dep.dll", '/' is 0x2F) before "sub!.dll" ('!' is 0x21) -- the wrong order once "sub" becomes
// a path with more after it. On NTFS this is not just theoretical: FindFirstFile here already
// returns top-level entries in this per-level order, so a naive depth-first walk reproduces exactly
// this mistake unless the whole list is sorted by full path afterward.
void inspectSortsFilesByTheirFullReportPathNotPerDirectoryLevel()
{
    std::string fixtures = fixturesDirectory();
    auto depBytes = readFile(fixtures + "peX64/dep.dll");
    auto lazyBytes = readFile(fixtures + "peX64/lazy.dll");
    CHECK(depBytes.has_value() && lazyBytes.has_value());
    if (!depBytes || !lazyBytes)
        return;

    std::string dir = makeTempDir();
    makeDirectory(dir + "sub");
    writeFixture(dir + "sub/dep.dll", *depBytes);
    writeFixture(dir + "sub!.dll", *lazyBytes);

    Result r = runForge({ "inspect", dir });
    CHECK(r.code == 0);
    std::size_t bangAt = r.out.find("sub!.dll");
    std::size_t subDepAt = r.out.find("sub/dep.dll");
    CHECK(bangAt != std::string::npos && subDepAt != std::string::npos);
    CHECK(bangAt < subDepAt);

    removeAll(dir);
}

#ifndef _WIN32
// A file name found while walking a directory that is not valid UTF-8 (possible on POSIX, where a
// name is just bytes; a Windows file name comes from UTF-16 and is already well-formed) gets the
// same named error an invalid argument gets, rather than going into the JSON as raw bytes (design
// "Command").
void inspectRejectsAFileNameThatIsNotValidUtf8()
{
    std::string dir = makeTempDir();
    writeFixture(dir + "\xFF.dll", "");

    Result r = runForge({ "inspect", dir });
    CHECK(r.code == 2);
    CHECK(r.err.find("forge inspect: path is not valid UTF-8: ") != std::string::npos);
    CHECK(r.err.ends_with("forge inspect: 0 read, 0 skipped, 1 errors\n"));

    removeAll(dir);
}
#endif

// `forge inspect` reads PE and ELF files found in the same directory into one JSON document, sorted
// by report path with the rest of the walk (inspect design, "Tests, written first"): the two
// formats share the same walk, sort and JSON writer, so nothing here is format-specific.
void inspectReadsPeAndElfInOneRun()
{
    auto mainBytes = readFile(fixturesDirectory() + "peX64/main.dll");
    auto libdepBytes = readFile(fixturesDirectory() + "elfX64/libdep.so");
    CHECK(mainBytes.has_value() && libdepBytes.has_value());
    if (!mainBytes || !libdepBytes)
        return;

    std::string dir = makeTempDir();
    writeFixture(dir + "main.dll", *mainBytes);
    writeFixture(dir + "libdep.so", *libdepBytes);

    Result r = runForge({ "inspect", dir });
    CHECK(r.code == 0);
    std::size_t libdepAt = r.out.find("libdep.so");
    std::size_t mainAt = r.out.find("main.dll");
    CHECK(libdepAt != std::string::npos && mainAt != std::string::npos);
    CHECK(libdepAt < mainAt);
    CHECK(r.out.find("\"format\":\"elf\"") != std::string::npos);
    CHECK(r.out.find("\"format\":\"pe\"") != std::string::npos);
    CHECK(r.err.ends_with("forge inspect: 2 read, 0 skipped, 0 errors\n"));

    removeAll(dir);
}

// forge inspect --help prints the usage and exits 0; with no path, the named error and exit 2
// (design "Command", "Tests, written first").
void inspectHelpAndMissingPaths()
{
    Result help = runForge({ "inspect", "--help" });
    CHECK(help.code == 0);
    CHECK(help.err.empty());
    CHECK(help.out.starts_with("usage: forge"));

    Result missing = runForge({ "inspect" });
    CHECK(missing.code == 2);
    CHECK(missing.out.empty());
    CHECK(missing.err == "forge inspect: give at least one file or directory\n");
}

// inspectJson escapes '"', '\' and a control byte exactly, and writes the compact document for no
// reports (design "JSON", "Tests, written first").
void inspectJsonEscapesAndWritesAnEmptyList()
{
    CHECK(inspectJson(std::span<const BinaryReport>()) == "{\"files\":[]}\n");

    BinaryReport report;
    report.path = "p";
    report.format = "pe";
    report.machine = "x86-64";
    report.kind = "library";
    report.name = std::string("a\"b\\c") + '\x01' + "d";
    std::string json = inspectJson(std::span<const BinaryReport>(&report, 1));
    CHECK(json.find("\"name\":\"a\\\"b\\\\c\\u0001d\"") != std::string::npos);
}

// mapFile gives a written file's exact bytes, an empty view for an empty file, and a named error
// starting "cannot read " for a missing one (design "Plus", "Tests, written first").
void mapFileGivesTheBytesAndEmptyAndMissingFiles()
{
    std::string dir = makeTempDir();
    writeFixture(dir + "data.bin", "hello");
    auto mapped = mapFile(dir + "data.bin");
    CHECK(mapped.has_value());
    if (mapped)
        CHECK(mapped->bytes() == "hello");

    writeFixture(dir + "empty.bin", "");
    auto emptyMapped = mapFile(dir + "empty.bin");
    CHECK(emptyMapped.has_value());
    if (emptyMapped)
        CHECK(emptyMapped->bytes().empty());

    auto missing = mapFile(dir + "missing.bin");
    CHECK(!missing.has_value());
    if (!missing)
        CHECK(missing.error().starts_with("cannot read "));

    removeAll(dir);
}

int runInspectTests()
{
    const int before = failures;
    const std::string fixtures = fixturesDirectory();
    const std::string dir = makeTempDir();

    auto copyBin = [&](const std::string& src, const std::string& dst) {
        auto bytes = readFile(src);
        CHECK(bytes.has_value());
        if (bytes)
            writeFixture(dst, *bytes);
    };

    std::error_code ec;
    std::filesystem::create_directories(pathFromUtf8(dir + "app"), ec);
    std::filesystem::create_directories(pathFromUtf8(dir + "path1"), ec);
    std::filesystem::create_directories(pathFromUtf8(dir + "path2"), ec);

    copyBin(fixtures + "peX64/main.dll", dir + "app/main.dll");

    auto runResolve = [&](const InspectEnv& env, std::initializer_list<std::string_view> args) {
        Result res;
        std::vector<std::string_view> v(args.begin(), args.end());
        res.code = runInspectResolve(v, Sink{ &res.out, writeString }, Sink{ &res.err, writeString }, env);
        return res;
    };
    auto runPath = [&](const InspectEnv& env, std::initializer_list<std::string_view> args) {
        Result res;
        std::vector<std::string_view> v(args.begin(), args.end());
        res.code = runInspectPath(v, Sink{ &res.out, writeString }, Sink{ &res.err, writeString }, env);
        return res;
    };

    InspectEnv env;
    env.listSeparator = ';';
    env.caseInsensitiveFs = true;
    env.pathextEnv = ".EXE;.DLL";
    env.pathEnv = dir + "path1;" + dir + "path2;" + dir + "missing_dir;" + dir + "path1";

    // 1. Missing eager DLL -> exit 1
    {
        auto r = runResolve(env, { "--resolve", dir + "app/main.dll" });
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("ok")->boolOr(true));
        CHECK(j && j->get("missingLibraries")->arrVal.size() == 1 &&
              j->get("missingLibraries")->arrVal[0].get("library")->strOr() == "dep.dll");
        // lazy.dll is delay-load -> listed in missingDelayLoads, not missingLibraries
        CHECK(j && j->get("missingDelayLoads")->arrVal.size() == 1 &&
              j->get("missingDelayLoads")->arrVal[0].get("library")->strOr() == "lazy.dll");
    }

    // 2. Architecture mismatch (aarch64 DLL earlier in PATH shadowing valid x86-64 DLL in path2!) -> exit 1
    copyBin(fixtures + "peArm64/dep.dll", dir + "path1/dep.dll");
    copyBin(fixtures + "peX64/dep.dll", dir + "path2/dep.dll");
    {
        auto r = runResolve(env, { "--resolve", dir + "app/main.dll" });
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && j->get("machineMismatches")->arrVal.size() == 1);
        if (j && j->get("machineMismatches")->arrVal.size() == 1) {
            const auto& mm = j->get("machineMismatches")->arrVal[0];
            CHECK(mm.get("expectedMachine")->strOr() == "x86-64");
            CHECK(mm.get("actualMachine")->strOr() == "aarch64");
            CHECK(mm.get("shadowedValidPath")->strOr().find("path2/dep.dll") != std::string_view::npos);
        }
    }

    // 3. Missing symbol (x86-64 DLL without dep's exports) -> exit 1
    copyBin(fixtures + "peX64/lazy.dll", dir + "path1/dep.dll");
    {
        auto r = runResolve(env, { "--resolve", dir + "app/main.dll" });
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("missingSymbols")->arrVal.empty());
    }

    // 4. Valid x86-64 dep.dll in path1 (shadowing path2/dep.dll) -> exit 0, reports shadowedLibraries!
    copyBin(fixtures + "peX64/dep.dll", dir + "path1/dep.dll");
    {
        auto r = runResolve(env, { "--resolve", dir + "app/main.dll" });
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("ok")->boolOr() == true);
        CHECK(j && j->get("shadowedLibraries")->arrVal.size() == 1);
    }

    // 5. --path audits missing dirs, duplicate dirs, setx 1024-char warning, and shadowed binaries
    {
        auto rAll = runPath(env, { "--path" });
        auto jAll = parseJson(rAll.out);
        CHECK(rAll.code == 0 && jAll);
        if (jAll) {
            CHECK(jAll->get("missingDirCount")->intOr() == 1);
            CHECK(jAll->get("duplicateDirCount")->intOr() == 1);
            CHECK(jAll->get("shadowedCommands")->arrVal.size() == 1);
            CHECK(jAll->get("shadowedCommands")->arrVal[0].get("command")->strOr() == "dep");
        }

        auto rFound = runPath(env, { "--path", "dep" });
        CHECK(rFound.code == 0);
        auto rMiss = runPath(env, { "--path", "nonexistent_tool" });
        CHECK(rMiss.code == 1);

        InspectEnv truncEnv = env;
        truncEnv.pathEnv.resize(1024, 'x');
        auto rTrunc = runPath(truncEnv, { "--path" });
        CHECK(rTrunc.code == 0 && parseJson(rTrunc.out)->get("nearSetxTruncationLimit")->boolOr() == true);
    }

    removeAll(dir);
#ifdef _WIN32
    forgeLoadsOnlyKernel32AndNtdllAtStartup();
    delayLoadFailureIsANamedError();
#endif
    return failures == before ? 0 : 1;
}
