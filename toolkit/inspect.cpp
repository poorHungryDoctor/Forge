// forge inspect: the PE32+ reader, dependency resolution, the JSON writer, the directory walk and
// the command itself (inspect design, "5. forge inspect"). ELF follows in a later change.
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#endif

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{
// --- Reading a PE file (inspect design, "5. forge inspect"). ---

// The error for a read that would touch a byte outside bytes. what: the field or region being read.
// offset: where the read would start. fileSize: bytes.size(). path: the file being read.
std::string pastEndError(std::string_view what, std::size_t offset, std::size_t fileSize, std::string_view path)
{
    return std::string(what) + " at offset " + std::to_string(offset) + " past end of file (" + std::to_string(fileSize) +
          " bytes): " + std::string(path);
}

// digits[value's low nibble] for hex rendering below.
constexpr char hexDigits[] = "0123456789abcdef";

// value in lower-case hex, zero-padded to width digits (inspect design, "5. forge inspect": "0x<4
// lower-case hex digits>"). value is 64-bit so a computed entry RVA (resolveRva's check below) can
// be shown even once it has grown past 32 bits.
std::string hexPadded(std::uint64_t value, std::size_t width)
{
    std::string result(width, '0');
    for (std::size_t i = width; i-- > 0;)
    {
        result[i] = hexDigits[value & 0xFu];
        value >>= 4;
    }
    return result;
}

// value in lower-case hex with no leading zeros (inspect design, "5. forge inspect": "0x<hex>"), "0" for 0.
std::string hexTrimmed(std::uint64_t value)
{
    std::string padded = hexPadded(value, 16);
    std::size_t firstNonZero = padded.find_first_not_of('0');
    return firstNonZero == std::string::npos ? "0" : padded.substr(firstNonZero);
}

// Reads a little-endian unsigned integer of sizeof(T) bytes at offset, bounds-checked against
// bytes.size() first (inspect design, "5. forge inspect": "every read checks offset + length <=
// bytes.size() first"). what, path: for pastEndError.
template <typename T>
std::expected<T, std::string> readLe(std::string_view bytes, std::size_t offset, std::string_view what, std::string_view path)
{
    if (offset > bytes.size() || sizeof(T) > bytes.size() - offset)
        return std::unexpected(pastEndError(what, offset, bytes.size(), path));
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value = static_cast<T>(value | (static_cast<T>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i)));
    return value;
}

// A section table entry: the fields needed to map an address to a file offset and to tell code from data.
struct Section
{
    std::uint32_t virtualSize;
    std::uint32_t virtualAddress;
    std::uint32_t sizeOfRawData;
    std::uint32_t pointerToRawData;
    std::uint32_t characteristics;
};

// The first section covering rva by the design's rule (5: "VirtualAddress <= rva < VirtualAddress +
// max(VirtualSize, SizeOfRawData)"), or nullptr if none does.
const Section* sectionForRva(std::span<const Section> sections, std::uint32_t rva)
{
    for (const Section& section : sections)
    {
        std::uint64_t span = std::max<std::uint64_t>(section.virtualSize, section.sizeOfRawData);
        if (rva >= section.virtualAddress && static_cast<std::uint64_t>(rva) < static_cast<std::uint64_t>(section.virtualAddress) + span)
            return &section;
    }
    return nullptr;
}

// Resolves rva to a file offset able to hold length bytes (inspect design, "5. forge inspect"). rva is
// 64-bit: a table entry's RVA is a base RVA plus an index times the entry size, and a crafted file
// can make that sum exceed 0xFFFFFFFF, which done in 32 bits would wrap back into a valid, unrelated
// RVA elsewhere in the file instead of failing; no real RVA is that large, so anything past it is
// out of range by construction. (Not exercised by any fixture: the SizeOfRawData check below already
// ends every walk before an entry could reach this far; untested.) what: the field being resolved,
// for the error; path: the file.
std::expected<std::size_t, std::string> resolveRva(std::span<const Section> sections, std::uint64_t rva, std::uint64_t length,
                                                    std::string_view what, std::string_view path)
{
    if (rva > 0xFFFFFFFFu)
        return std::unexpected(std::string(what) + " at RVA 0x" + hexTrimmed(rva) + " is in no section: " + std::string(path));
    const Section* section = sectionForRva(sections, static_cast<std::uint32_t>(rva));
    if (section == nullptr)
        return std::unexpected(std::string(what) + " at RVA 0x" + hexTrimmed(rva) + " is in no section: " + std::string(path));
    std::uint64_t withinSection = rva - section->virtualAddress;
    if (withinSection + length > section->sizeOfRawData)
        return std::unexpected(std::string(what) + " at RVA 0x" + hexTrimmed(rva) + " is not in the file: " + std::string(path));
    return static_cast<std::size_t>(section->pointerToRawData) + static_cast<std::size_t>(withinSection);
}

// Reads the section table's numberOfSections 40-byte entries at offset (inspect design, "5. forge inspect").
std::expected<std::vector<Section>, std::string> readSectionTable(std::string_view bytes, std::size_t offset,
                                                                   std::uint16_t numberOfSections, std::string_view path)
{
    constexpr std::string_view what = "section table";
    std::vector<Section> sections;
    sections.reserve(numberOfSections);
    for (std::uint16_t s = 0; s < numberOfSections; ++s)
    {
        std::size_t entry = offset + 40 * static_cast<std::size_t>(s);
        auto virtualSize = readLe<std::uint32_t>(bytes, entry + 8, what, path);
        if (!virtualSize)
            return std::unexpected(virtualSize.error());
        auto virtualAddress = readLe<std::uint32_t>(bytes, entry + 12, what, path);
        if (!virtualAddress)
            return std::unexpected(virtualAddress.error());
        auto sizeOfRawData = readLe<std::uint32_t>(bytes, entry + 16, what, path);
        if (!sizeOfRawData)
            return std::unexpected(sizeOfRawData.error());
        auto pointerToRawData = readLe<std::uint32_t>(bytes, entry + 20, what, path);
        if (!pointerToRawData)
            return std::unexpected(pointerToRawData.error());
        auto characteristics = readLe<std::uint32_t>(bytes, entry + 36, what, path);
        if (!characteristics)
            return std::unexpected(characteristics.error());
        sections.push_back(Section{*virtualSize, *virtualAddress, *sizeOfRawData, *pointerToRawData, *characteristics});
    }
    return sections;
}

// A NUL-terminated byte string at offset (inspect design, "5. forge inspect"): the NUL must come before
// the end of the file, and the text before it must be valid UTF-8.
std::expected<std::string, std::string> readString(std::string_view bytes, std::size_t offset, std::string_view path)
{
    std::size_t end = offset;
    while (end < bytes.size() && bytes[end] != '\0')
        ++end;
    if (end >= bytes.size())
        return std::unexpected(pastEndError("name", offset, bytes.size(), path));
    std::string_view text = bytes.substr(offset, end - offset);
    auto valid = validateUtf8(text);
    if (!valid)
        return std::unexpected("name at offset " + std::to_string(offset) + " is not valid UTF-8: " + std::string(path));
    return std::string(text);
}

// A name string given by an RVA (inspect design, "5. forge inspect"): resolves rva, then reads the string
// there.
std::expected<std::string, std::string> readName(std::span<const Section> sections, std::string_view bytes, std::uint32_t rva,
                                                  std::string_view path)
{
    auto offset = resolveRva(sections, rva, 1, "name", path);
    if (!offset)
        return std::unexpected(offset.error());
    return readString(bytes, *offset, path);
}

// A PE data directory entry: its RVA and Size, or both 0 when the index is absent (design "Reading a
// PE file" 3: present only when "i < NumberOfRvaAndSizes and its RVA is not 0").
struct DataDirectory
{
    std::uint32_t rva = 0;
    std::uint32_t size = 0;
};

// Data directory index at the optional header starting at optionalHeaderOffset (design "Reading a PE
// file" 3). Returns a zero DataDirectory when index >= numberOfRvaAndSizes, without reading it.
std::expected<DataDirectory, std::string> readDataDirectory(std::string_view bytes, std::size_t optionalHeaderOffset,
                                                             std::uint32_t numberOfRvaAndSizes, std::uint32_t index,
                                                             std::string_view path)
{
    if (index >= numberOfRvaAndSizes)
        return DataDirectory{};
    std::size_t entry = optionalHeaderOffset + 112 + 8 * static_cast<std::size_t>(index);
    auto rva = readLe<std::uint32_t>(bytes, entry, "optional header", path);
    if (!rva)
        return std::unexpected(rva.error());
    auto size = readLe<std::uint32_t>(bytes, entry + 4, "optional header", path);
    if (!size)
        return std::unexpected(size.error());
    return DataDirectory{*rva, *size};
}

// Whether name is a Windows API set ("api-ms-" or "ext-ms-"), ASCII case ignored (design "Output").
bool isApiSetName(std::string_view name)
{
    auto startsWithIgnoreCase = [](std::string_view text, std::string_view prefix)
    {
        if (text.size() < prefix.size())
            return false;
        for (std::size_t i = 0; i < prefix.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(text[i])) != std::tolower(static_cast<unsigned char>(prefix[i])))
                return false;
        return true;
    };
    return startsWithIgnoreCase(name, "api-ms-") || startsWithIgnoreCase(name, "ext-ms-");
}

// The export directory's DLL name and its exports (inspect design, "5. forge inspect"). exportRva,
// exportSize: the export data directory, to tell a forwarder from an ordinary address.
struct ExportDirectoryResult
{
    std::optional<std::string> name;
    std::vector<ExportedSymbol> exports;
};

std::expected<ExportDirectoryResult, std::string> readExports(std::span<const Section> sections, std::string_view bytes,
                                                               std::uint32_t exportRva, std::uint32_t exportSize,
                                                               std::string_view path)
{
    constexpr std::string_view what = "export directory";
    auto dirOffset = resolveRva(sections, exportRva, 40, what, path);
    if (!dirOffset)
        return std::unexpected(dirOffset.error());
    std::size_t dir = *dirOffset;

    auto nameRva = readLe<std::uint32_t>(bytes, dir + 12, what, path);
    if (!nameRva)
        return std::unexpected(nameRva.error());
    auto ordinalBase = readLe<std::uint32_t>(bytes, dir + 16, what, path);
    if (!ordinalBase)
        return std::unexpected(ordinalBase.error());
    auto numberOfFunctions = readLe<std::uint32_t>(bytes, dir + 20, what, path);
    if (!numberOfFunctions)
        return std::unexpected(numberOfFunctions.error());
    auto numberOfNames = readLe<std::uint32_t>(bytes, dir + 24, what, path);
    if (!numberOfNames)
        return std::unexpected(numberOfNames.error());
    auto addressOfFunctions = readLe<std::uint32_t>(bytes, dir + 28, what, path);
    if (!addressOfFunctions)
        return std::unexpected(addressOfFunctions.error());
    auto addressOfNames = readLe<std::uint32_t>(bytes, dir + 32, what, path);
    if (!addressOfNames)
        return std::unexpected(addressOfNames.error());
    auto addressOfNameOrdinals = readLe<std::uint32_t>(bytes, dir + 36, what, path);
    if (!addressOfNameOrdinals)
        return std::unexpected(addressOfNameOrdinals.error());

    ExportDirectoryResult result;
    if (*nameRva != 0)
    {
        auto name = readName(sections, bytes, *nameRva, path);
        if (!name)
            return std::unexpected(name.error());
        result.name = std::move(*name);
    }

    // Each table's whole extent is checked, with a 64-bit length, before any of its vectors is
    // allocated: NumberOfFunctions or NumberOfNames of 0xFFFFFFFF from a crafted file must give the
    // usual "not in the file" error, not an attempt at a many-GB allocation (32-bit length * 4
    // would itself overflow first).
    std::vector<std::uint32_t> addressTable;
    if (*numberOfFunctions > 0) {
        auto addressTableExtent = resolveRva(sections, *addressOfFunctions, 4ull * *numberOfFunctions, "export address table", path);
        if (!addressTableExtent)
            return std::unexpected(addressTableExtent.error());
        addressTable.resize(*numberOfFunctions);
        for (std::uint32_t i = 0; i < *numberOfFunctions; ++i) {
            auto entryOffset = resolveRva(sections, static_cast<std::uint64_t>(*addressOfFunctions) + 4ull * i, 4,
                                          "export address table", path);
            if (!entryOffset)
                return std::unexpected(entryOffset.error());
            auto value = readLe<std::uint32_t>(bytes, *entryOffset, "export address table", path);
            if (!value)
                return std::unexpected(value.error());
            addressTable[i] = *value;
        }
    }

    std::vector<std::string> names;
    std::vector<std::uint16_t> ordinalTable;
    if (*numberOfNames > 0) {
        auto nameTableExtent = resolveRva(sections, *addressOfNames, 4ull * *numberOfNames, "export name table", path);
        if (!nameTableExtent)
            return std::unexpected(nameTableExtent.error());
        names.resize(*numberOfNames);
        for (std::uint32_t j = 0; j < *numberOfNames; ++j) {
            auto entryOffset = resolveRva(sections, static_cast<std::uint64_t>(*addressOfNames) + 4ull * j, 4, "export name table", path);
            if (!entryOffset)
                return std::unexpected(entryOffset.error());
            auto rva = readLe<std::uint32_t>(bytes, *entryOffset, "export name table", path);
            if (!rva)
                return std::unexpected(rva.error());
            auto name = readName(sections, bytes, *rva, path);
            if (!name)
                return std::unexpected(name.error());
            names[j] = std::move(*name);
        }

        auto ordinalTableExtent =
            resolveRva(sections, *addressOfNameOrdinals, 2ull * *numberOfNames, "export ordinal table", path);
        if (!ordinalTableExtent)
            return std::unexpected(ordinalTableExtent.error());
        ordinalTable.resize(*numberOfNames);
        for (std::uint32_t j = 0; j < *numberOfNames; ++j) {
            auto entryOffset = resolveRva(sections, static_cast<std::uint64_t>(*addressOfNameOrdinals) + 2ull * j, 2,
                                          "export ordinal table", path);
            if (!entryOffset)
                return std::unexpected(entryOffset.error());
            auto value = readLe<std::uint16_t>(bytes, *entryOffset, "export ordinal table", path);
            if (!value)
                return std::unexpected(value.error());
            ordinalTable[j] = *value;
        }
    }

    for (std::uint32_t i = 0; i < *numberOfFunctions; ++i) {
        std::uint32_t address = addressTable[i];
        if (address == 0)
            continue;

        std::optional<std::string> forwarder;
        std::optional<std::string> kind;
        if (static_cast<std::uint64_t>(address) >= exportRva && static_cast<std::uint64_t>(address) < static_cast<std::uint64_t>(exportRva) + exportSize)
        {
            auto text = readName(sections, bytes, address, path);
            if (!text)
                return std::unexpected(text.error());
            forwarder = std::move(*text);
        }
        else
        {
            const Section* section = sectionForRva(sections, address);
            if (section == nullptr)
                return std::unexpected("export address table at RVA 0x" + hexTrimmed(address) + " is in no section: " + std::string(path));
            kind = (section->characteristics & 0x20000000u) != 0 ? "function" : "data";
        }

        bool anyName = false;
        for (std::uint32_t j = 0; j < *numberOfNames; ++j)
        {
            if (ordinalTable[j] == i)
            {
                anyName = true;
                result.exports.push_back(ExportedSymbol{names[j], kind, forwarder, std::nullopt});
            }
        }
        if (!anyName)
            result.exports.push_back(ExportedSymbol{"#" + std::to_string(*ordinalBase + i), kind, forwarder, std::nullopt});
    }
    return result;
}

// Every needed library and imported symbol found so far, built up across the import and delay-load
// directories (inspect design, "5. forge inspect").
struct ImportsResult
{
    std::vector<NeededLibrary> needed;
    std::vector<ImportedSymbol> imports;
};

// Reads the PE32+ lookup-table entries at lookupRva until a zero entry (inspect design, "5. forge inspect"
// 8): an ordinal ("#<N>") when bit 63 is set, else a hint/name pair's name. lookupWhat: "import
// lookup table" or "delay-load name table", the label for a bounds error on the entries themselves.
std::expected<std::vector<std::string>, std::string> readLookupTable(std::span<const Section> sections, std::string_view bytes,
                                                                      std::uint32_t lookupRva, std::string_view lookupWhat,
                                                                      std::string_view path)
{
    std::vector<std::string> names;
    for (std::uint32_t m = 0;; ++m)
    {
        auto entryOffset = resolveRva(sections, static_cast<std::uint64_t>(lookupRva) + 8ull * m, 8, lookupWhat, path);
        if (!entryOffset)
            return std::unexpected(entryOffset.error());
        auto entry = readLe<std::uint64_t>(bytes, *entryOffset, lookupWhat, path);
        if (!entry)
            return std::unexpected(entry.error());
        if (*entry == 0)
            break;
        if ((*entry & (std::uint64_t{1} << 63)) != 0)
        {
            names.push_back("#" + std::to_string(*entry & 0xFFFFu));
            continue;
        }
        std::uint32_t hintNameRva = static_cast<std::uint32_t>(*entry & 0x7FFFFFFFu);
        auto hintOffset = resolveRva(sections, hintNameRva, 2, "hint/name entry", path);
        if (!hintOffset)
            return std::unexpected(hintOffset.error());
        auto name = readString(bytes, *hintOffset + 2, path); // the hint (uint16) precedes the name
        if (!name)
            return std::unexpected(name.error());
        names.push_back(std::move(*name));
    }
    return names;
}

// Reads the 20-byte import descriptors at importRva until one whose Name and FirstThunk are both 0
// (inspect design, "5. forge inspect"), appending a needed library and its imports to result for each.
std::expected<void, std::string> readImportDirectory(std::span<const Section> sections, std::string_view bytes,
                                                      std::uint32_t importRva, std::string_view path, ImportsResult& result)
{
    constexpr std::string_view what = "import directory";
    for (std::uint32_t k = 0;; ++k)
    {
        auto descOffset = resolveRva(sections, static_cast<std::uint64_t>(importRva) + 20ull * k, 20, what, path);
        if (!descOffset)
            return std::unexpected(descOffset.error());
        auto originalFirstThunk = readLe<std::uint32_t>(bytes, *descOffset + 0, what, path);
        if (!originalFirstThunk)
            return std::unexpected(originalFirstThunk.error());
        auto nameRva = readLe<std::uint32_t>(bytes, *descOffset + 12, what, path);
        if (!nameRva)
            return std::unexpected(nameRva.error());
        auto firstThunk = readLe<std::uint32_t>(bytes, *descOffset + 16, what, path);
        if (!firstThunk)
            return std::unexpected(firstThunk.error());
        if (*nameRva == 0 && *firstThunk == 0)
            break;

        auto dllName = readName(sections, bytes, *nameRva, path);
        if (!dllName)
            return std::unexpected(dllName.error());

        std::uint32_t lookupRva = *originalFirstThunk != 0 ? *originalFirstThunk : *firstThunk;
        auto names = readLookupTable(sections, bytes, lookupRva, "import lookup table", path);
        if (!names)
            return std::unexpected(names.error());

        result.needed.push_back(NeededLibrary{*dllName, false, isApiSetName(*dllName), std::nullopt});
        for (std::string& name : *names)
            result.imports.push_back(ImportedSymbol{*dllName, std::move(name), std::nullopt});
    }
    return {};
}

// Reads the 32-byte delay-load descriptors at delayRva until one whose DllNameRVA is 0 (design
// "5. forge inspect"), appending a needed library (delayLoad true) and its imports to result.
std::expected<void, std::string> readDelayLoadDirectory(std::span<const Section> sections, std::string_view bytes,
                                                         std::uint32_t delayRva, std::string_view path, ImportsResult& result)
{
    constexpr std::string_view what = "delay-load directory";
    for (std::uint32_t k = 0;; ++k)
    {
        auto descOffset = resolveRva(sections, static_cast<std::uint64_t>(delayRva) + 32ull * k, 32, what, path);
        if (!descOffset)
            return std::unexpected(descOffset.error());
        auto attributes = readLe<std::uint32_t>(bytes, *descOffset + 0, what, path);
        if (!attributes)
            return std::unexpected(attributes.error());
        auto dllNameRva = readLe<std::uint32_t>(bytes, *descOffset + 4, what, path);
        if (!dllNameRva)
            return std::unexpected(dllNameRva.error());
        auto importNameTableRva = readLe<std::uint32_t>(bytes, *descOffset + 16, what, path);
        if (!importNameTableRva)
            return std::unexpected(importNameTableRva.error());
        if (*dllNameRva == 0)
            break;
        if ((*attributes & 1u) == 0)
            return std::unexpected("delay-load descriptor with virtual addresses not supported: " + std::string(path));

        auto dllName = readName(sections, bytes, *dllNameRva, path);
        if (!dllName)
            return std::unexpected(dllName.error());

        auto names = readLookupTable(sections, bytes, *importNameTableRva, "delay-load name table", path);
        if (!names)
            return std::unexpected(names.error());

        result.needed.push_back(NeededLibrary{*dllName, true, isApiSetName(*dllName), std::nullopt});
        for (std::string& name : *names)
            result.imports.push_back(ImportedSymbol{*dllName, std::move(name), std::nullopt});
    }
    return {};
}

// --- Reading an ELF file (inspect design, "5. forge inspect"). ---

constexpr std::uint32_t elfShtDynamic = 6;
constexpr std::uint32_t elfShtDynsym = 11;
constexpr std::uint32_t elfShtGnuVerdef = 0x6FFFFFFDu;
constexpr std::uint32_t elfShtGnuVerneed = 0x6FFFFFFEu;
constexpr std::uint32_t elfShtGnuVersym = 0x6FFFFFFFu;
constexpr std::uint32_t elfShnUndef = 0;

// A section header's fields "Reading an ELF file" 4 needs: sh_type, sh_flags, sh_offset, sh_size,
// sh_link, sh_info and sh_entsize. sh_name is never read: forge finds every section it needs by its
// sh_type, not by name.
struct ElfSection
{
    std::uint32_t type;
    std::uint64_t flags;
    std::uint64_t offset;
    std::uint64_t size;
    std::uint32_t link;
    std::uint32_t info;
    std::uint64_t entsize;
};

// Reads shnum entries of shentsize bytes at shoff: sh_type at +4, sh_flags at +8,
// sh_offset at +24, sh_size at +32, sh_link at +40, sh_info at +44, sh_entsize at +56; shentsize is
// already checked to be at least 64 by the caller.
std::expected<std::vector<ElfSection>, std::string> readElfSectionHeaders(std::string_view bytes, std::size_t shoff,
                                                                          std::uint16_t shnum, std::uint16_t shentsize,
                                                                          std::string_view path)
{
    constexpr std::string_view what = "section headers";
    std::vector<ElfSection> sections;
    sections.reserve(shnum);
    for (std::uint16_t s = 0; s < shnum; ++s)
    {
        std::size_t entry = shoff + static_cast<std::size_t>(shentsize) * s;
        auto type = readLe<std::uint32_t>(bytes, entry + 4, what, path);
        if (!type)
            return std::unexpected(type.error());
        auto flags = readLe<std::uint64_t>(bytes, entry + 8, what, path);
        if (!flags)
            return std::unexpected(flags.error());
        auto offset = readLe<std::uint64_t>(bytes, entry + 24, what, path);
        if (!offset)
            return std::unexpected(offset.error());
        auto size = readLe<std::uint64_t>(bytes, entry + 32, what, path);
        if (!size)
            return std::unexpected(size.error());
        auto link = readLe<std::uint32_t>(bytes, entry + 40, what, path);
        if (!link)
            return std::unexpected(link.error());
        auto info = readLe<std::uint32_t>(bytes, entry + 44, what, path);
        if (!info)
            return std::unexpected(info.error());
        auto entsize = readLe<std::uint64_t>(bytes, entry + 56, what, path);
        if (!entsize)
            return std::unexpected(entsize.error());
        sections.push_back(ElfSection{*type, *flags, *offset, *size, *link, *info, *entsize});
    }
    return sections;
}

// Every DT_NEEDED name (in file order), DT_SONAME, DT_RPATH and DT_RUNPATH as their raw text (not
// yet split on ':'), and DT_FLAGS_1.
struct ElfDynamicInfo
{
    std::vector<std::string> needed;
    std::optional<std::string> soname;
    std::string rpath;
    std::string runpath;
    std::uint64_t flags1 = 0;
};

constexpr std::uint64_t elfDtNeeded = 1;
constexpr std::uint64_t elfDtSoname = 14;
constexpr std::uint64_t elfDtRpath = 15;
constexpr std::uint64_t elfDtRunpath = 29;
constexpr std::uint64_t elfDtFlags1 = 0x6FFFFFFBull;

// Walks the 16-byte (tag, value) entries of dynamic until a zero tag, resolving every
// string through the section dynamic.link names. sections: every section header, for that lookup.
std::expected<ElfDynamicInfo, std::string> readElfDynamicSection(std::span<const ElfSection> sections, std::string_view bytes,
                                                                  const ElfSection& dynamic, std::string_view path)
{
    constexpr std::string_view what = "dynamic section";
    if (dynamic.link >= sections.size())
        return std::unexpected("dynamic section names a string table past the end of the section headers: " + std::string(path));
    const ElfSection& strings = sections[dynamic.link];
    auto readDynString = [&](std::uint64_t offsetInTable) -> std::expected<std::string, std::string>
    { return readString(bytes, static_cast<std::size_t>(strings.offset + offsetInTable), path); };

    ElfDynamicInfo info;
    for (std::size_t i = 0;; ++i)
    {
        std::size_t entry = static_cast<std::size_t>(dynamic.offset) + 16 * i;
        auto tag = readLe<std::uint64_t>(bytes, entry, what, path);
        if (!tag)
            return std::unexpected(tag.error());
        auto value = readLe<std::uint64_t>(bytes, entry + 8, what, path);
        if (!value)
            return std::unexpected(value.error());
        if (*tag == 0)
            break;
        if (*tag == elfDtNeeded)
        {
            auto name = readDynString(*value);
            if (!name)
                return std::unexpected(name.error());
            info.needed.push_back(std::move(*name));
        }
        else if (*tag == elfDtSoname)
        {
            auto name = readDynString(*value);
            if (!name)
                return std::unexpected(name.error());
            info.soname = std::move(*name);
        }
        else if (*tag == elfDtRpath)
        {
            auto text = readDynString(*value);
            if (!text)
                return std::unexpected(text.error());
            info.rpath = std::move(*text);
        }
        else if (*tag == elfDtRunpath)
        {
            auto text = readDynString(*value);
            if (!text)
                return std::unexpected(text.error());
            info.runpath = std::move(*text);
        }
        else if (*tag == elfDtFlags1)
        {
            info.flags1 = *value;
        }
    }
    return info;
}

// raw split on ':' with empty parts dropped: DT_RPATH/DT_RUNPATH's text, as written --
// $ORIGIN is expanded only when resolveNeeded resolves a needed library, never here.
std::vector<std::string> elfSplitSearchPath(const std::string& raw)
{
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= raw.size())
    {
        std::size_t colon = raw.find(':', start);
        std::string part = raw.substr(start, colon == std::string::npos ? std::string::npos : colon - start);
        if (!part.empty())
            parts.push_back(std::move(part));
        if (colon == std::string::npos)
            break;
        start = colon + 1;
    }
    return parts;
}

// One dynamic symbol table entry's fields: name resolved through the table, st_info split
// into binding and type, st_other's visibility bits kept.
struct ElfSymbol
{
    std::string name;
    std::uint8_t binding = 0;
    std::uint8_t type = 0;
    std::uint8_t visibility = 0;
    std::uint16_t shndx = 0;
};

// Reads dynsym's sh_size/sh_entsize entries (entsize checked at least 24 first). Index 0,
// the null entry, is kept as a placeholder (name empty, shndx 0) so every later index still lines
// up one-to-one with .gnu.version, which holds one entry per dynamic symbol including index 0.
std::expected<std::vector<ElfSymbol>, std::string> readElfDynamicSymbols(std::span<const ElfSection> sections,
                                                                         std::string_view bytes, const ElfSection& dynsym,
                                                                         std::string_view path)
{
    constexpr std::string_view what = "dynamic symbols";
    if (dynsym.entsize < 24)
        return std::unexpected("ELF dynamic symbol entry size " + std::to_string(dynsym.entsize) +
                               " not supported: " + std::string(path));
    if (dynsym.link >= sections.size())
        return std::unexpected("dynamic symbols name a string table past the end of the section headers: " + std::string(path));
    const ElfSection& strings = sections[dynsym.link];

    std::size_t count = static_cast<std::size_t>(dynsym.size / dynsym.entsize);
    std::vector<ElfSymbol> symbols;
    symbols.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        std::size_t entry = static_cast<std::size_t>(dynsym.offset) + static_cast<std::size_t>(dynsym.entsize) * i;
        auto nameOffset = readLe<std::uint32_t>(bytes, entry, what, path);
        if (!nameOffset)
            return std::unexpected(nameOffset.error());
        auto symInfo = readLe<std::uint8_t>(bytes, entry + 4, what, path);
        if (!symInfo)
            return std::unexpected(symInfo.error());
        auto other = readLe<std::uint8_t>(bytes, entry + 5, what, path);
        if (!other)
            return std::unexpected(other.error());
        auto shndx = readLe<std::uint16_t>(bytes, entry + 6, what, path);
        if (!shndx)
            return std::unexpected(shndx.error());

        if (i == 0)
        {
            symbols.push_back(ElfSymbol{});
            continue;
        }
        std::string name;
        if (*nameOffset != 0)
        {
            auto text = readString(bytes, static_cast<std::size_t>(strings.offset) + *nameOffset, path);
            if (!text)
                return std::unexpected(text.error());
            name = std::move(*text);
        }
        symbols.push_back(ElfSymbol{std::move(name), static_cast<std::uint8_t>(*symInfo >> 4),
                                    static_cast<std::uint8_t>(*symInfo & 0xFu), static_cast<std::uint8_t>(*other & 3u), *shndx});
    }
    return symbols;
}

// One uint16 per dynamic symbol from .gnu.version, bit 15 cleared (it only marks a
// non-default version and never changes the name reported).
std::expected<std::vector<std::uint16_t>, std::string> readElfVersym(std::string_view bytes, const ElfSection& versym,
                                                                      std::size_t symbolCount, std::string_view path)
{
    constexpr std::string_view what = "symbol versions";
    std::vector<std::uint16_t> indices(symbolCount, 0);
    for (std::size_t i = 0; i < symbolCount; ++i)
    {
        auto raw = readLe<std::uint16_t>(bytes, static_cast<std::size_t>(versym.offset) + 2 * i, what, path);
        if (!raw)
            return std::unexpected(raw.error());
        indices[i] = static_cast<std::uint16_t>(*raw & 0x7FFFu);
    }
    return indices;
}

// This file's own versions, from .gnu.version_d: vd_ndx -> the first auxiliary's vda_name (rule
// 10). An entry with VER_FLG_BASE (vd_flags & 1) names the file itself, not a symbol version, and is
// not recorded (its index already means "no version" to every caller). Bounded by
// verdef.info and by each entry's vd_next advancing; the "does not advance"
// error is not exercised by any fixture, whose chains are short and well formed (as the PE reader's
// RVA-overflow check in resolveRva is similarly untested).
std::expected<std::unordered_map<std::uint16_t, std::string>, std::string> readElfVerdef(
    std::span<const ElfSection> sections, std::string_view bytes, const ElfSection& verdef, std::string_view path)
{
    constexpr std::string_view what = "version definitions";
    if (verdef.link >= sections.size())
        return std::unexpected("version definitions name a string table past the end of the section headers: " + std::string(path));
    const ElfSection& strings = sections[verdef.link];

    std::unordered_map<std::uint16_t, std::string> names;
    std::size_t offset = static_cast<std::size_t>(verdef.offset);
    for (std::uint32_t i = 0; i < verdef.info; ++i)
    {
        auto flags = readLe<std::uint16_t>(bytes, offset + 2, what, path);
        if (!flags)
            return std::unexpected(flags.error());
        auto ndx = readLe<std::uint16_t>(bytes, offset + 4, what, path);
        if (!ndx)
            return std::unexpected(ndx.error());
        auto aux = readLe<std::uint32_t>(bytes, offset + 12, what, path);
        if (!aux)
            return std::unexpected(aux.error());
        auto next = readLe<std::uint32_t>(bytes, offset + 16, what, path);
        if (!next)
            return std::unexpected(next.error());

        if ((*flags & 1u) == 0)
        {
            auto nameOffset = readLe<std::uint32_t>(bytes, offset + *aux, what, path);
            if (!nameOffset)
                return std::unexpected(nameOffset.error());
            auto name = readString(bytes, static_cast<std::size_t>(strings.offset) + *nameOffset, path);
            if (!name)
                return std::unexpected(name.error());
            names[*ndx] = std::move(*name);
        }
        if (*next == 0)
            break;
        std::size_t nextOffset = offset + *next;
        if (nextOffset <= offset)
            return std::unexpected("version definitions do not advance: " + std::string(path));
        offset = nextOffset;
    }
    return names;
}

// Every (file, version) pair .gnu.version_r requires, in file order, and the same pairs
// keyed by vna_other, the version index an imported symbol's .gnu.version entry names.
struct ElfVerneedResult
{
    std::vector<RequiredVersion> requiredVersions;
    std::unordered_map<std::uint16_t, RequiredVersion> byIndex;
};

// Walks .gnu.version_r's vn_next chain, each bounded by vn_cnt chained vna_next auxiliary entries
//, bounded overall by verneed.info with the same advance check as readElfVerdef
// (also untested, for the same reason).
std::expected<ElfVerneedResult, std::string> readElfVerneed(std::span<const ElfSection> sections, std::string_view bytes,
                                                             const ElfSection& verneed, std::string_view path)
{
    constexpr std::string_view what = "version requirements";
    if (verneed.link >= sections.size())
        return std::unexpected("version requirements name a string table past the end of the section headers: " + std::string(path));
    const ElfSection& strings = sections[verneed.link];

    ElfVerneedResult result;
    std::size_t offset = static_cast<std::size_t>(verneed.offset);
    for (std::uint32_t i = 0; i < verneed.info; ++i)
    {
        auto cnt = readLe<std::uint16_t>(bytes, offset + 2, what, path);
        if (!cnt)
            return std::unexpected(cnt.error());
        auto file = readLe<std::uint32_t>(bytes, offset + 4, what, path);
        if (!file)
            return std::unexpected(file.error());
        auto aux = readLe<std::uint32_t>(bytes, offset + 8, what, path);
        if (!aux)
            return std::unexpected(aux.error());
        auto next = readLe<std::uint32_t>(bytes, offset + 12, what, path);
        if (!next)
            return std::unexpected(next.error());

        auto libraryName = readString(bytes, static_cast<std::size_t>(strings.offset) + *file, path);
        if (!libraryName)
            return std::unexpected(libraryName.error());

        std::size_t auxOffset = offset + *aux;
        for (std::uint16_t a = 0; a < *cnt; ++a)
        {
            auto other = readLe<std::uint16_t>(bytes, auxOffset + 6, what, path);
            if (!other)
                return std::unexpected(other.error());
            auto nameOffset = readLe<std::uint32_t>(bytes, auxOffset + 8, what, path);
            if (!nameOffset)
                return std::unexpected(nameOffset.error());
            auto versionName = readString(bytes, static_cast<std::size_t>(strings.offset) + *nameOffset, path);
            if (!versionName)
                return std::unexpected(versionName.error());

            RequiredVersion requirement{*libraryName, *versionName};
            result.byIndex[*other] = requirement;
            result.requiredVersions.push_back(std::move(requirement));

            if (a + 1 == *cnt)
                break;
            auto auxNext = readLe<std::uint32_t>(bytes, auxOffset + 12, what, path);
            if (!auxNext)
                return std::unexpected(auxNext.error());
            std::size_t nextAuxOffset = auxOffset + *auxNext;
            if (*auxNext == 0 || nextAuxOffset <= auxOffset)
                return std::unexpected("version requirements do not advance: " + std::string(path));
            auxOffset = nextAuxOffset;
        }

        if (*next == 0)
            break;
        std::size_t nextOffset = offset + *next;
        if (nextOffset <= offset)
            return std::unexpected("version requirements do not advance: " + std::string(path));
        offset = nextOffset;
    }
    return result;
}

constexpr std::uint8_t elfStbGlobal = 1;
constexpr std::uint8_t elfStbWeak = 2;
constexpr std::uint8_t elfStbGnuUnique = 10;
constexpr std::uint8_t elfStvDefault = 0;
constexpr std::uint8_t elfStvProtected = 3;
constexpr std::uint8_t elfSttObject = 1;
constexpr std::uint8_t elfSttFunc = 2;
constexpr std::uint8_t elfSttTls = 6;
constexpr std::uint8_t elfSttGnuIfunc = 10;

// Binding a linker exports or imports: GLOBAL, WEAK or GNU_UNIQUE; LOCAL never crosses a
// shared object boundary.
bool elfIsExportableBinding(std::uint8_t binding)
{
    return binding == elfStbGlobal || binding == elfStbWeak || binding == elfStbGnuUnique;
}

// An export's kind from its symbol type: FUNC or GNU_IFUNC is a function, OBJECT is data,
// TLS is tls; anything else (a section or file symbol, say) reports no kind.
std::optional<std::string> elfSymbolKind(std::uint8_t type)
{
    if (type == elfSttFunc || type == elfSttGnuIfunc)
        return std::string("function");
    if (type == elfSttObject)
        return std::string("data");
    if (type == elfSttTls)
        return std::string("tls");
    return std::nullopt;
}

// Every symbol table result readElf needs from .dynsym, .gnu.version, .gnu.version_d and
// .gnu.version_r together. sections, bytes, path: as readElf has them.
struct ElfSymbolsResult
{
    std::vector<ExportedSymbol> exports;
    std::vector<ImportedSymbol> imports;
    std::vector<RequiredVersion> requiredVersions;
};

std::expected<ElfSymbolsResult, std::string> readElfDynamicSymbolsAndVersions(std::span<const ElfSection> sections,
                                                                              std::string_view bytes, std::string_view path)
{
    ElfSymbolsResult result;
    const ElfSection* dynsym = nullptr;
    const ElfSection* versym = nullptr;
    const ElfSection* verdefSection = nullptr;
    const ElfSection* verneedSection = nullptr;
    for (const ElfSection& section : sections)
    {
        if (section.type == elfShtDynsym)
            dynsym = &section;
        else if (section.type == elfShtGnuVersym)
            versym = &section;
        else if (section.type == elfShtGnuVerdef)
            verdefSection = &section;
        else if (section.type == elfShtGnuVerneed)
            verneedSection = &section;
    }
    if (dynsym == nullptr)
        return result; // no .dynsym: nothing to report, as a statically linked file

    auto symbols = readElfDynamicSymbols(sections, bytes, *dynsym, path);
    if (!symbols)
        return std::unexpected(symbols.error());

    std::vector<std::uint16_t> versionIndices(symbols->size(), 0);
    if (versym != nullptr)
    {
        auto indices = readElfVersym(bytes, *versym, symbols->size(), path);
        if (!indices)
            return std::unexpected(indices.error());
        versionIndices = std::move(*indices);
    }

    std::unordered_map<std::uint16_t, std::string> verdefNames;
    if (verdefSection != nullptr)
    {
        auto names = readElfVerdef(sections, bytes, *verdefSection, path);
        if (!names)
            return std::unexpected(names.error());
        verdefNames = std::move(*names);
    }

    ElfVerneedResult verneed;
    if (verneedSection != nullptr)
    {
        auto parsed = readElfVerneed(sections, bytes, *verneedSection, path);
        if (!parsed)
            return std::unexpected(parsed.error());
        verneed = std::move(*parsed);
    }
    result.requiredVersions = std::move(verneed.requiredVersions);

    for (std::size_t i = 1; i < symbols->size(); ++i)
    {
        const ElfSymbol& symbol = (*symbols)[i];
        std::uint16_t versionIndex = versionIndices[i]; // 0 (local) and 1 (global/base) mean no version

        if (symbol.shndx != elfShnUndef && elfIsExportableBinding(symbol.binding) &&
            (symbol.visibility == elfStvDefault || symbol.visibility == elfStvProtected))
        {
            std::optional<std::string> version;
            if (versionIndex > 1)
            {
                auto found = verdefNames.find(versionIndex);
                if (found != verdefNames.end())
                    version = found->second;
            }
            result.exports.push_back(ExportedSymbol{symbol.name, elfSymbolKind(symbol.type), std::nullopt, std::move(version)});
        }
        else if (symbol.shndx == elfShnUndef && elfIsExportableBinding(symbol.binding))
        {
            std::optional<std::string> library;
            std::optional<std::string> version;
            if (versionIndex > 1)
            {
                auto found = verneed.byIndex.find(versionIndex);
                if (found != verneed.byIndex.end())
                {
                    library = found->second.library;
                    version = found->second.version;
                }
            }
            result.imports.push_back(ImportedSymbol{std::move(library), symbol.name, std::move(version)});
        }
    }
    return result;
}

// Every occurrence of from in text replaced with to (Resolution: $ORIGIN and ${ORIGIN} substitution
// in a needed library's runpath/rpath entry).
std::string elfReplaceAll(std::string text, std::string_view from, std::string_view to)
{
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos)
    {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

// dir with '.' components dropped and '..' components collapsed against the segment before them,
// lexically and without touching the file system (Resolution). A leading '..' in a relative path is
// kept, since there is nothing above the start to collapse it against; one at the root of an
// absolute path is dropped, since there is nothing above the root either.
std::string elfNormalizeLexicalPath(std::string_view dir)
{
    bool absolute = !dir.empty() && dir.front() == '/';
    std::vector<std::string> stack;
    std::size_t start = 0;
    while (start <= dir.size())
    {
        std::size_t slash = dir.find('/', start);
        std::string_view part = dir.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part == "..")
        {
            if (!stack.empty() && stack.back() != "..")
                stack.pop_back();
            else if (!absolute)
                stack.push_back("..");
        }
        else if (!part.empty() && part != ".")
        {
            stack.push_back(std::string(part));
        }
        if (slash == std::string_view::npos)
            break;
        start = slash + 1;
    }
    std::string result = absolute ? "/" : "";
    for (std::size_t i = 0; i < stack.size(); ++i)
        result += (i == 0 ? std::string() : "/") + stack[i];
    if (result.empty())
        result = absolute ? "/" : ".";
    return result;
}

// --- The JSON writer (the inspect design, "Output"). ---

// value as a string, or null when it has none. json: the writer, with a value due.
void writeOptionalString(JsonWriter& json, const std::optional<std::string>& value)
{
    if (value)
        json.string(*value);
    else
        json.null();
}

// values as an array of strings. json: the writer, with a value due.
void writeStringArray(JsonWriter& json, const std::vector<std::string>& values)
{
    json.beginArray();
    for (const std::string& value : values)
        json.string(value);
    json.endArray();
}

// --- The directory walk and the command (the inspect design, "Command"). ---

// argument with every '\' turned into '/' on Windows (POSIX leaves it: '\' is a file-name
// character there), and a single trailing '/' removed so a later "dir + \"/\" + name" join never
// doubles it (design "Command": "not doubled if the argument ends in /"). Used for both the report
// path and, since Windows file APIs accept '/' as a separator, the path opened on disk.
std::string toReportPath(std::string_view argument)
{
    std::string result(argument);
#ifdef _WIN32
    result = slashes(std::move(result));
#endif
    if (result.size() > 1 && result.back() == '/')
        result.pop_back();
    return result;
}

#ifdef _WIN32
bool isDirectoryPath(const std::string& path)
{
    DWORD attributes = GetFileAttributesW(utf8ToUtf16(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}
#else
bool isDirectoryPath(const std::string& path)
{
    struct stat info{};
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}
#endif

// A file found while walking a directory argument: its report path, which this run also opens it
// by (design "Command": Windows file APIs accept '/', so no separate on-disk spelling is needed).
struct FoundFile
{
    std::string reportPath;
};

#ifdef _WIN32
// Appends every regular file (and link to one) below dir to found, recursively; a link to a
// directory is not followed (design "Command"). dir: report path, also opened as-is. Returns the
// "cannot list <dir>: <reason>" error on a directory that cannot be listed.
std::expected<void, std::string> walkDirectory(const std::string& dir, std::vector<FoundFile>& found)
{
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW(utf8ToUtf16(dir + "/*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE)
        return std::unexpected("cannot list " + dir + ": Windows error " + std::to_string(GetLastError()));
    do
    {
        std::string name = utf16ToUtf8(data.cFileName);
        if (name == "." || name == "..")
            continue;
        std::string child = dir + "/" + name;
        bool isDir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        bool isLink = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        if (isDir && isLink)
            continue; // a link to a directory is not followed
        if (isDir)
        {
            auto ok = walkDirectory(child, found);
            if (!ok)
            {
                FindClose(handle);
                return ok;
            }
        }
        else
        {
            found.push_back(FoundFile{child});
        }
    } while (FindNextFileW(handle, &data));
    FindClose(handle);
    return {};
}
#else
std::expected<void, std::string> walkDirectory(const std::string& dir, std::vector<FoundFile>& found)
{
    DIR* handle = opendir(dir.c_str());
    if (handle == nullptr)
    {
        std::string error = "cannot list " + dir + ": " + std::strerror(errno);
        return std::unexpected(error);
    }
    dirent* entry;
    while ((entry = readdir(handle)) != nullptr)
    {
        std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        std::string child = dir + "/" + name;

        struct stat linkInfo{};
        if (lstat(child.c_str(), &linkInfo) != 0)
            continue; // vanished between readdir and lstat: nothing left to report

        if (S_ISLNK(linkInfo.st_mode))
        {
            struct stat targetInfo{};
            if (stat(child.c_str(), &targetInfo) != 0 || S_ISDIR(targetInfo.st_mode))
                continue; // a broken link, or a link to a directory that is not followed
            found.push_back(FoundFile{child});
        }
        else if (S_ISDIR(linkInfo.st_mode))
        {
            auto ok = walkDirectory(child, found);
            if (!ok)
            {
                closedir(handle);
                return ok;
            }
        }
        else
        {
            found.push_back(FoundFile{child});
        }
    }
    closedir(handle);
    return {};
}
#endif

// Reads one file already known to exist at path, which is either an argument the user named
// directly or one walkDirectory found. isDirectArgument: whether "neither magic" is the named "not
// a PE or ELF file" error (a direct argument) or a silent skip (found by walking a directory).
// Updates reports, counts and prints any error to err (design "Command").
void inspectOneFile(const std::string& path, bool isDirectArgument, std::vector<BinaryReport>& reports, int& readCount,
                    int& skipCount, int& errorCount, Sink err)
{
    auto mapped = mapFile(path);
    if (!mapped)
    {
        say(err, "forge inspect: " + mapped.error() + "\n");
        ++errorCount;
        return;
    }
    std::string_view bytes = mapped->bytes();
    if (bytes.size() >= 2 && bytes[0] == 'M' && bytes[1] == 'Z')
    {
        auto report = readPe(path, bytes);
        if (!report)
        {
            say(err, "forge inspect: " + report.error() + "\n");
            ++errorCount;
            return;
        }
        reports.push_back(std::move(*report));
        ++readCount;
        return;
    }
    if (bytes.size() >= 4 && bytes[0] == '\x7F' && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F')
    {
        auto report = readElf(path, bytes);
        if (!report)
        {
            say(err, "forge inspect: " + report.error() + "\n");
            ++errorCount;
            return;
        }
        reports.push_back(std::move(*report));
        ++readCount;
        return;
    }
    if (isDirectArgument)
    {
        say(err, "forge inspect: not a PE or ELF file: " + path + "\n");
        ++errorCount;
        return;
    }
    ++skipCount;
}
} // namespace

std::expected<BinaryReport, std::string> readPe(std::string_view path, std::string_view bytes)
{
    // readPe is called directly (by tests, and would be by an ELF-magic-checked caller too), so it
    // checks its own preconditions rather than trusting bytes really is a PE file: a caller's bug
    // must not be misreported as some downstream field being wrong.
    if (bytes.size() < 2 || bytes[0] != 'M' || bytes[1] != 'Z')
        return std::unexpected("not a PE file: " + std::string(path));

    auto lfanew = readLe<std::uint32_t>(bytes, 0x3C, "DOS header", path);
    if (!lfanew)
        return std::unexpected(lfanew.error());

    auto signature = readLe<std::uint32_t>(bytes, *lfanew, "PE header", path);
    if (!signature)
        return std::unexpected(signature.error());
    if (*signature != 0x00004550u) // "PE\0\0"
        return std::unexpected("PE signature not found at offset " + std::to_string(*lfanew) + ": " + std::string(path));

    std::size_t coff = static_cast<std::size_t>(*lfanew) + 4;

    auto machine = readLe<std::uint16_t>(bytes, coff + 0, "PE header", path);
    if (!machine)
        return std::unexpected(machine.error());
    auto numberOfSections = readLe<std::uint16_t>(bytes, coff + 2, "PE header", path);
    if (!numberOfSections)
        return std::unexpected(numberOfSections.error());
    auto sizeOfOptionalHeader = readLe<std::uint16_t>(bytes, coff + 16, "PE header", path);
    if (!sizeOfOptionalHeader)
        return std::unexpected(sizeOfOptionalHeader.error());
    auto characteristics = readLe<std::uint16_t>(bytes, coff + 18, "PE header", path);
    if (!characteristics)
        return std::unexpected(characteristics.error());

    BinaryReport report;
    report.path = std::string(path);
    report.format = "pe";
    if (*machine == 0x8664)
        report.machine = "x86-64";
    else if (*machine == 0xAA64)
        report.machine = "aarch64";
    else
        return std::unexpected("PE machine 0x" + hexPadded(*machine, 4) + " not supported: " + std::string(path));
    report.kind = (*characteristics & 0x2000u) != 0 ? "library" : "executable";

    std::size_t optOffset = coff + 20;
    auto magic = readLe<std::uint16_t>(bytes, optOffset, "optional header", path);
    if (!magic)
        return std::unexpected(magic.error());
    if (*magic == 0x10B)
        return std::unexpected("PE32 (32-bit) not supported: " + std::string(path));
    if (*magic != 0x20B)
        return std::unexpected("PE optional header magic 0x" + hexPadded(*magic, 4) + " not supported: " + std::string(path));

    auto numberOfRvaAndSizes = readLe<std::uint32_t>(bytes, optOffset + 108, "optional header", path);
    if (!numberOfRvaAndSizes)
        return std::unexpected(numberOfRvaAndSizes.error());

    std::size_t sectionTableOffset = optOffset + *sizeOfOptionalHeader;
    auto sections = readSectionTable(bytes, sectionTableOffset, *numberOfSections, path);
    if (!sections)
        return std::unexpected(sections.error());

    auto exportDir = readDataDirectory(bytes, optOffset, *numberOfRvaAndSizes, 0, path);
    if (!exportDir)
        return std::unexpected(exportDir.error());
    if (exportDir->rva != 0)
    {
        auto exportResult = readExports(*sections, bytes, exportDir->rva, exportDir->size, path);
        if (!exportResult)
            return std::unexpected(exportResult.error());
        report.name = std::move(exportResult->name);
        report.exports = std::move(exportResult->exports);
    }

    ImportsResult importsResult;
    auto importDir = readDataDirectory(bytes, optOffset, *numberOfRvaAndSizes, 1, path);
    if (!importDir)
        return std::unexpected(importDir.error());
    if (importDir->rva != 0)
    {
        auto ok = readImportDirectory(*sections, bytes, importDir->rva, path, importsResult);
        if (!ok)
            return std::unexpected(ok.error());
    }
    auto delayDir = readDataDirectory(bytes, optOffset, *numberOfRvaAndSizes, 13, path);
    if (!delayDir)
        return std::unexpected(delayDir.error());
    if (delayDir->rva != 0)
    {
        auto ok = readDelayLoadDirectory(*sections, bytes, delayDir->rva, path, importsResult);
        if (!ok)
            return std::unexpected(ok.error());
    }
    report.needed = std::move(importsResult.needed);
    report.imports = std::move(importsResult.imports);

    return report;
}

std::expected<BinaryReport, std::string> readElf(std::string_view path, std::string_view bytes)
{
    // readElf checks its own preconditions rather than trusting the caller (readPe does the same):
    // a caller's bug must not be misreported as some downstream field being wrong.
    if (bytes.size() < 4 || bytes[0] != '\x7F' || bytes[1] != 'E' || bytes[2] != 'L' || bytes[3] != 'F')
        return std::unexpected("not an ELF file: " + std::string(path));

    constexpr std::string_view header = "ELF header";
    auto eiClass = readLe<std::uint8_t>(bytes, 4, header, path);
    if (!eiClass)
        return std::unexpected(eiClass.error());
    if (*eiClass != 2)
        return std::unexpected("32-bit ELF not supported: " + std::string(path));
    auto eiData = readLe<std::uint8_t>(bytes, 5, header, path);
    if (!eiData)
        return std::unexpected(eiData.error());
    if (*eiData != 1)
        return std::unexpected("big-endian ELF not supported: " + std::string(path));

    auto eType = readLe<std::uint16_t>(bytes, 16, header, path);
    if (!eType)
        return std::unexpected(eType.error());
    auto eMachine = readLe<std::uint16_t>(bytes, 18, header, path);
    if (!eMachine)
        return std::unexpected(eMachine.error());
    auto eShoff = readLe<std::uint64_t>(bytes, 40, header, path);
    if (!eShoff)
        return std::unexpected(eShoff.error());
    auto eShentsize = readLe<std::uint16_t>(bytes, 58, header, path);
    if (!eShentsize)
        return std::unexpected(eShentsize.error());
    auto eShnum = readLe<std::uint16_t>(bytes, 60, header, path);
    if (!eShnum)
        return std::unexpected(eShnum.error());
    // e_shstrndx: read only for the header's own bounds check. forge finds every section by its
    // sh_type, never by name, so the string-table section index itself is never used.
    if (auto eShstrndx = readLe<std::uint16_t>(bytes, 62, header, path); !eShstrndx)
        return std::unexpected(eShstrndx.error());

    BinaryReport report;
    report.path = std::string(path);
    report.format = "elf";
    if (*eMachine == 62)
        report.machine = "x86-64";
    else if (*eMachine == 183)
        report.machine = "aarch64";
    else
        return std::unexpected("ELF machine " + std::to_string(*eMachine) + " not supported: " + std::string(path));

    if (*eType != 2 && *eType != 3)
        return std::unexpected("ELF type " + std::to_string(*eType) + " not supported: " + std::string(path));

    // Rule 4: e_shnum of 0 means either no section headers or a count kept in section 0's sh_size
    // (SHN_XINDEX). forge needs real section headers to find .dynamic, .dynsym and the version
    // sections, so both give the same error.
    if (*eShnum == 0)
        return std::unexpected("ELF without section headers not supported: " + std::string(path));
    if (*eShentsize < 64)
        return std::unexpected("ELF section header entry size " + std::to_string(*eShentsize) +
                               " not supported: " + std::string(path));

    auto sections = readElfSectionHeaders(bytes, static_cast<std::size_t>(*eShoff), *eShnum, *eShentsize, path);
    if (!sections)
        return std::unexpected(sections.error());

    const ElfSection* dynamic = nullptr;
    for (const ElfSection& section : *sections)
        if (section.type == elfShtDynamic)
        {
            dynamic = &section;
            break;
        }

    std::uint64_t flags1 = 0;
    if (dynamic != nullptr)
    {
        auto dynResult = readElfDynamicSection(*sections, bytes, *dynamic, path);
        if (!dynResult)
            return std::unexpected(dynResult.error());
        report.name = std::move(dynResult->soname);
        report.runpath = elfSplitSearchPath(dynResult->runpath);
        report.rpath = elfSplitSearchPath(dynResult->rpath);
        for (std::string& name : dynResult->needed)
            report.needed.push_back(NeededLibrary{std::move(name), false, false, std::nullopt});
        flags1 = dynResult->flags1;

        auto symbolsResult = readElfDynamicSymbolsAndVersions(*sections, bytes, path);
        if (!symbolsResult)
            return std::unexpected(symbolsResult.error());
        report.exports = std::move(symbolsResult->exports);
        report.imports = std::move(symbolsResult->imports);
        report.requiredVersions = std::move(symbolsResult->requiredVersions);
    }
    // No SHT_DYNAMIC section: a statically linked file, with no needed libraries, imports,
    // exports, required versions or name; kind still comes from e_type and flags1 (here always 0)
    // below.

    constexpr std::uint64_t df1Pie = 0x08000000ull;
    report.kind = (*eType == 2 || (flags1 & df1Pie) != 0) ? "executable" : "library";

    return report;
}

void resolveNeeded(std::span<BinaryReport> reports)
{
    auto directoryOf = [](std::string_view path) -> std::string_view
    {
        std::size_t slash = path.find_last_of('/');
        return slash == std::string_view::npos ? std::string_view() : path.substr(0, slash);
    };
    auto fileNameOf = [](std::string_view path) -> std::string_view
    {
        std::size_t slash = path.find_last_of('/');
        return slash == std::string_view::npos ? path : path.substr(slash + 1);
    };
    auto equalsIgnoreCase = [](std::string_view a, std::string_view b)
    {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                return false;
        return true;
    };

    for (BinaryReport& report : reports)
    {
        if (report.format == "pe")
        {
            std::string_view importerDirectory = directoryOf(report.path);
            for (NeededLibrary& lib : report.needed)
            {
                if (lib.apiSet)
                    continue;
                for (const BinaryReport& candidate : reports)
                {
                    if (candidate.format != "pe" || directoryOf(candidate.path) != importerDirectory)
                        continue;
                    if (equalsIgnoreCase(fileNameOf(candidate.path), lib.name))
                    {
                        lib.resolved = candidate.path;
                        break;
                    }
                }
            }
        }
        else if (report.format == "elf")
        {
            // Resolution (ELF): the importer's own directory ("." when its path has none, so
            // $ORIGIN still expands to something joinable), runpath in preference to rpath (the
            // loader ignores DT_RPATH when DT_RUNPATH exists), each directory's $ORIGIN/${ORIGIN}
            // expanded and normalised lexically, then matched against every ELF report's path
            // exactly -- never PATH, LD_LIBRARY_PATH or a system directory.
            std::string_view rawImporterDirectory = directoryOf(report.path);
            std::string importerDirectory = rawImporterDirectory.empty() ? "." : std::string(rawImporterDirectory);
            const std::vector<std::string>& searchDirs = !report.runpath.empty() ? report.runpath : report.rpath;
            for (NeededLibrary& lib : report.needed)
            {
                if (lib.name.find('/') != std::string::npos)
                    continue; // the loader takes a name with a slash as a path, never searching for it
                for (const std::string& rawDir : searchDirs)
                {
                    std::string expanded = elfReplaceAll(rawDir, "$ORIGIN", importerDirectory);
                    expanded = elfReplaceAll(std::move(expanded), "${ORIGIN}", importerDirectory);
                    std::string candidate = elfNormalizeLexicalPath(expanded) + "/" + lib.name;
                    bool found = false;
                    for (const BinaryReport& other : reports)
                    {
                        if (other.format == "elf" && other.path == candidate)
                        {
                            lib.resolved = other.path;
                            found = true;
                            break;
                        }
                    }
                    if (found)
                        break;
                }
            }
        }
    }
}

std::string inspectJson(std::span<const BinaryReport> reports)
{
    JsonWriter json;
    json.beginObject().key("files").beginArray();
    for (const BinaryReport& r : reports) {
        json.beginObject();
        json.key("path").string(r.path);
        json.key("format").string(r.format);
        json.key("machine").string(r.machine);
        json.key("kind").string(r.kind);
        json.key("name");
        writeOptionalString(json, r.name);
        json.key("needed").beginArray();
        for (const NeededLibrary& lib : r.needed) {
            json.beginObject().key("name").string(lib.name);
            json.key("delayLoad").boolean(lib.delayLoad);
            json.key("apiSet").boolean(lib.apiSet);
            json.key("resolved");
            writeOptionalString(json, lib.resolved);
            json.endObject();
        }
        json.endArray();
        json.key("runpath");
        writeStringArray(json, r.runpath);
        json.key("rpath");
        writeStringArray(json, r.rpath);
        json.key("exports").beginArray();
        for (const ExportedSymbol& symbol : r.exports) {
            json.beginObject().key("name").string(symbol.name);
            json.key("kind");
            writeOptionalString(json, symbol.kind);
            json.key("forwarder");
            writeOptionalString(json, symbol.forwarder);
            json.key("version");
            writeOptionalString(json, symbol.version);
            json.endObject();
        }
        json.endArray();
        json.key("imports").beginArray();
        for (const ImportedSymbol& symbol : r.imports) {
            json.beginObject().key("library");
            writeOptionalString(json, symbol.library);
            json.key("name").string(symbol.name);
            json.key("version");
            writeOptionalString(json, symbol.version);
            json.endObject();
        }
        json.endArray();
        json.key("requiredVersions").beginArray();
        for (const RequiredVersion& version : r.requiredVersions)
            json.beginObject().key("library").string(version.library).key("version").string(version.version).endObject();
        json.endArray();
        json.endObject();
    }
    json.endArray().endObject();
    return json.text() + "\n";
}

int inspectPaths(std::span<const std::string> paths, Sink out, Sink err)
{
    std::vector<BinaryReport> reports;
    int readCount = 0;
    int skipCount = 0;
    int errorCount = 0;

    for (const std::string& argument : paths)
    {
        std::string path = toReportPath(argument);
        auto validPath = validateUtf8(path);
        if (!validPath)
        {
            say(err, "forge inspect: path is not valid UTF-8: " + path + "\n");
            ++errorCount;
            continue;
        }

        if (isDirectoryPath(path))
        {
            std::vector<FoundFile> found;
            auto walked = walkDirectory(path, found);
            if (!walked)
            {
                say(err, "forge inspect: " + walked.error() + "\n");
                ++errorCount;
                continue;
            }
            std::sort(found.begin(), found.end(),
                     [](const FoundFile& a, const FoundFile& b) { return a.reportPath < b.reportPath; });
            for (const FoundFile& file : found)
            {
                // A file name found this way is not necessarily valid UTF-8 (possible on POSIX,
                // where a name is just bytes); an argument gets this same check above, and a file
                // found by walking a directory must not skip it and go into the JSON as raw bytes.
                auto validFilePath = validateUtf8(file.reportPath);
                if (!validFilePath)
                {
                    say(err, "forge inspect: path is not valid UTF-8: " + file.reportPath + "\n");
                    ++errorCount;
                    continue;
                }
                inspectOneFile(file.reportPath, false, reports, readCount, skipCount, errorCount, err);
            }
        }
        else
        {
            inspectOneFile(path, true, reports, readCount, skipCount, errorCount, err);
        }
    }

    resolveNeeded(reports);
    say(out, inspectJson(reports));
    say(err, "forge inspect: " + std::to_string(readCount) + " read, " + std::to_string(skipCount) + " skipped, " +
                std::to_string(errorCount) + " errors\n");
    return errorCount == 0 ? 0 : 2;
}

namespace {

constexpr std::string_view inspectUsage =
    "usage: forge inspect <path>...\n"
    "       forge inspect --resolve [--search-dir <dir>...] [--follow-system]\n"
    "                               [--text] <binary>...\n"
    "       forge inspect --path [--text] [<name>...]\n"
    "\n"
    "Read PE and ELF files, or every one under a directory, and print their needed\n"
    "libraries, exports and imports as JSON. `forge inspect --resolve --help` and\n"
    "`forge inspect --path --help` describe those two modes.\n"
    "\n"
    "PE32+ and little-endian ELF64 files (x86-64 and AArch64). A directory argument\n"
    "is walked recursively in sorted report-path order; other files there are\n"
    "skipped and counted, not errors. A PE needed library resolves to another file\n"
    "this run also read, beside the importer, matched by name ignoring case; an API\n"
    "set (\"api-ms-\" or \"ext-ms-\") never resolves. An ELF needed library resolves\n"
    "through the importer's DT_RUNPATH, or its DT_RPATH when there is no\n"
    "DT_RUNPATH, with $ORIGIN expanded to the importer's own directory. Report\n"
    "paths use \"/\", even on Windows.\n"
    "stdout: one compact JSON document, {\"files\":[...]}.\n"
    "stderr: each error, then a summary.\n"
    "Exit 0 when every path was read, 2 when any could not be (there is no exit 1).\n";

constexpr std::string_view inspectResolveUsage =
    "usage: forge inspect --resolve [--search-dir <dir>...] [--follow-system]\n"
    "                               [--text] <binary>...\n"
    "\n"
    "Trace live PE/ELF loader search order across transitive needed libraries,\n"
    "checking missing libraries (0xC0000135), 32/64-bit architecture mismatches\n"
    "(0xC000007B), missing imported symbols/ordinals (0xC0000139), ELF symbol\n"
    "versions, and shadowed DLLs. System libraries are verified as leaf providers\n"
    "unless --follow-system is passed.\n"
    "Exit 0 all eager dependencies and symbols resolved, 1 findings, 2 bad\n"
    "args/unreadable root.\n";

constexpr std::string_view inspectPathUsage =
    "usage: forge inspect --path [--text] [<name>...]\n"
    "\n"
    "Audit PATH directories (missing, non-directory, duplicate entries, Windows\n"
    "1024-char setx truncation warning) and locate or find shadowed\n"
    "executables/libraries on PATH.\n"
    "Exit 0 ok (or all named targets found), 1 named target missing, 2 bad args.\n";

} // namespace

namespace {
// The name forge uses for a code (a machine or file type), or the code itself as "0x" and at least
// four hex digits when the table does not name it. table: code and name pairs for one field.
std::string codeName(std::span<const std::pair<std::uint32_t, std::string_view>> table, std::uint32_t code)
{
    for (const auto& [value, name] : table)
        if (value == code)
            return std::string(name);
    return "0x" + hexPadded(code, code > 0xFFFF ? 8 : 4);
}

constexpr std::pair<std::uint32_t, std::string_view> peMachines[] = {
    { 0x014C, "x86" },
    { 0x8664, "x86-64" },
    { 0x01C0, "arm" },
    { 0x01C4, "arm" },
    { 0xAA64, "aarch64" },
};
constexpr std::pair<std::uint32_t, std::string_view> elfMachines[] = {
    { 3, "x86" },
    { 62, "x86-64" },
    { 40, "arm" },
    { 183, "aarch64" },
    { 243, "riscv" },
    { 8, "mips" },
    { 20, "ppc" },
    { 21, "ppc64" },
    { 22, "s390" },
    { 258, "loongarch" },
};
constexpr std::pair<std::uint32_t, std::string_view> machoMachines[] = {
    { 7, "x86" },
    { 0x01000007, "x86-64" },
    { 12, "arm" },
    { 0x0100000C, "aarch64" },
    { 18, "ppc" },
    { 0x01000012, "ppc64" },
};
constexpr std::pair<std::uint32_t, std::string_view> elfKinds[] = {
    { 1, "relocatable" },
    { 2, "executable" },
    { 3, "shared" },
    { 4, "core" },
};
constexpr std::pair<std::uint32_t, std::string_view> machoKinds[] = {
    { 1, "object" },
    { 2, "executable" },
    { 4, "core" },
    { 6, "dylib" },
    { 7, "dylinker" },
    { 8, "bundle" },
};

// The unsigned integer of size bytes at offset, in the given byte order, or nothing past the end.
std::optional<std::uint32_t> readUnsigned(std::string_view bytes, std::size_t offset, std::size_t size, bool bigEndian)
{
    if (offset > bytes.size() || size > bytes.size() - offset)
        return std::nullopt;
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < size; ++i) {
        auto b = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + (bigEndian ? i : size - 1 - i)]));
        value = (value << 8) | b;
    }
    return value;
}
} // namespace

std::optional<BinaryHeader> peekBinaryHeader(std::string_view bytes)
{
    if (bytes.starts_with("MZ")) {
        auto lfanew = readUnsigned(bytes, 0x3C, 4, false);
        if (!lfanew)
            return std::nullopt;
        std::size_t coff = static_cast<std::size_t>(*lfanew) + 4;
        auto signature = readUnsigned(bytes, *lfanew, 4, false);
        auto machine = readUnsigned(bytes, coff, 2, false);
        auto characteristics = readUnsigned(bytes, coff + 18, 2, false);
        auto magic = readUnsigned(bytes, coff + 20, 2, false);
        if (!signature || *signature != 0x00004550u || !machine || !characteristics || !magic)
            return std::nullopt;
        constexpr std::uint32_t imageFileDll = 0x2000;
        return BinaryHeader{ "pe", codeName(peMachines, *machine), (*characteristics & imageFileDll) != 0 ? "library" : "executable",
                             *magic == 0x10B ? 32 : *magic == 0x20B ? 64
                                                                    : 0,
                             false };
    }
    if (bytes.starts_with("\x7F"
                          "ELF")) {
        auto elfClass = readUnsigned(bytes, 4, 1, false);
        auto data = readUnsigned(bytes, 5, 1, false);
        if (!elfClass || !data || (*elfClass != 1 && *elfClass != 2) || (*data != 1 && *data != 2))
            return std::nullopt;
        bool bigEndian = *data == 2;
        auto type = readUnsigned(bytes, 16, 2, bigEndian);
        auto machine = readUnsigned(bytes, 18, 2, bigEndian);
        if (!type || !machine)
            return std::nullopt;
        return BinaryHeader{ "elf", codeName(elfMachines, *machine), codeName(elfKinds, *type), *elfClass == 1 ? 32 : 64, bigEndian };
    }
    auto magic = readUnsigned(bytes, 0, 4, true);
    if (!magic)
        return std::nullopt;
    if (*magic == 0xCAFEBABE) {
        // Java class files share this magic; their next four bytes are a class-file version (45 or
        // more), a universal binary's the count of architectures it holds (Mach-O has about 20 CPU
        // types, so a real count stays well below 45).
        auto count = readUnsigned(bytes, 4, 4, true);
        if (!count || *count == 0 || *count >= 45)
            return std::nullopt;
        return BinaryHeader{ "macho", "", "universal", 0, true };
    }
    bool bigEndian = *magic == 0xFEEDFACE || *magic == 0xFEEDFACF;
    bool littleEndian = *magic == 0xCEFAEDFE || *magic == 0xCFFAEDFE;
    if (!bigEndian && !littleEndian)
        return std::nullopt;
    auto cpu = readUnsigned(bytes, 4, 4, bigEndian);
    auto type = readUnsigned(bytes, 12, 4, bigEndian);
    if (!cpu || !type)
        return std::nullopt;
    int bits = (*magic == 0xFEEDFACF || *magic == 0xCFFAEDFE) ? 64 : 32;
    return BinaryHeader{ "macho", codeName(machoMachines, *cpu), codeName(machoKinds, *type), bits, bigEndian };
}

namespace {

std::vector<std::string> splitSearchList(std::string_view raw, char sep)
{
    std::vector<std::string> out;
    if (raw.empty())
        return out;
    std::size_t start = 0;
    while (start <= raw.size()) {
        std::size_t p = raw.find(sep, start);
        std::string_view item = p == std::string_view::npos ? raw.substr(start) : raw.substr(start, p - start);
        if (item.size() >= 2 && item.front() == '"' && item.back() == '"')
            item = item.substr(1, item.size() - 2);
        if (!item.empty())
            out.emplace_back(item);
        if (p == std::string_view::npos)
            break;
        start = p + 1;
    }
    return out;
}

std::string normalizeFsKey(std::string_view p, bool caseInsensitive)
{
    std::error_code ec;
    std::filesystem::path norm = std::filesystem::weakly_canonical(pathFromUtf8(p), ec);
    std::string s = ec ? slashes(pathToUtf8(pathFromUtf8(p).lexically_normal())) : pathToUtf8(norm);
    while (s.size() > 1 && s.back() == '/') {
        if (s.size() == 3 && s[1] == ':')
            break;
        s.pop_back();
    }
    if (caseInsensitive)
        s = lowered(s);
    return s;
}

std::optional<std::string> findFileInDir(std::string_view dirUtf8, std::string_view fileName, bool caseInsensitive)
{
    std::error_code ec;
    std::filesystem::path dirPath = pathFromUtf8(dirUtf8);
    if (!caseInsensitive) {
        std::filesystem::path cand = dirPath / pathFromUtf8(fileName);
        auto st = std::filesystem::status(cand, ec);
        if (!ec && std::filesystem::is_regular_file(st))
            return pathToUtf8(cand);
        return std::nullopt;
    }
    // Try direct OS open/status first (fast on Windows file systems), then case-insensitive
    // directory scan so PE resolution tests also work on case-sensitive Linux filesystems!
    {
        std::filesystem::path cand = dirPath / pathFromUtf8(fileName);
        auto st = std::filesystem::status(cand, ec);
        if (!ec && std::filesystem::is_regular_file(st))
            return pathToUtf8(cand);
    }
    std::string wantLower = lowered(fileName);
    for (std::filesystem::directory_iterator it(dirPath, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        std::string entryName = pathToUtf8(it->path().filename());
        if (lowered(entryName) == wantLower)
            return pathToUtf8(it->path());
    }
    return std::nullopt;
}

InspectEnv makeNativeInspectEnv()
{
    InspectEnv env;
#ifdef _WIN32
    auto getWideEnv = [](const wchar_t* name) -> std::string {
        DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
        if (needed == 0)
            return {};
        std::wstring buf(needed, L'\0');
        DWORD written = GetEnvironmentVariableW(name, buf.data(), needed);
        buf.resize(written);
        return utf16ToUtf8(buf);
    };
    env.pathEnv = getWideEnv(L"PATH");
    env.pathextEnv = getWideEnv(L"PATHEXT");
    if (env.pathextEnv.empty())
        env.pathextEnv = ".COM;.EXE;.BAT;.CMD";
    env.listSeparator = ';';
    env.caseInsensitiveFs = true;

    wchar_t sysBuf[MAX_PATH]{};
    if (UINT n = GetSystemDirectoryW(sysBuf, MAX_PATH); n > 0 && n < MAX_PATH)
        env.systemDirs.push_back(slashes(utf16ToUtf8(std::wstring_view(sysBuf, n))));
    wchar_t winBuf[MAX_PATH]{};
    if (UINT n = GetWindowsDirectoryW(winBuf, MAX_PATH); n > 0 && n < MAX_PATH) {
        std::string winDir = slashes(utf16ToUtf8(std::wstring_view(winBuf, n)));
        env.systemDirs.push_back(winDir + "/System");
        env.systemDirs.push_back(winDir);
    }
#else
    if (const char* p = std::getenv("PATH"))
        env.pathEnv = p;
    if (const char* ld = std::getenv("LD_LIBRARY_PATH"))
        env.ldLibraryPath = ld;
    env.listSeparator = ':';
    env.caseInsensitiveFs = false;
    env.systemDirs = { "/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu", "/lib/aarch64-linux-gnu",
                       "/usr/lib/aarch64-linux-gnu", "/lib64", "/usr/lib64", "/lib", "/usr/lib" };
#endif
    return env;
}

// Collects every valid `#<ordinal>` exported by a PE32+ image (including slots that also carry a
// symbolic name, since import libraries like WS2_32.lib and OLEAUT32.lib import named exports by
// ordinal).
void addPeExportedOrdinals(std::string_view bytes, std::unordered_set<std::string>& outSet)
{
    if (bytes.size() < 0x40 || bytes[0] != 'M' || bytes[1] != 'Z')
        return;
    auto lfanew = readLe<std::uint32_t>(bytes, 0x3C, "DOS", "");
    if (!lfanew)
        return;
    std::size_t coff = static_cast<std::size_t>(*lfanew) + 4;
    auto numSec = readLe<std::uint16_t>(bytes, coff + 2, "PE", "");
    auto optSize = readLe<std::uint16_t>(bytes, coff + 16, "PE", "");
    std::size_t optOff = coff + 20;
    auto magic = readLe<std::uint16_t>(bytes, optOff, "opt", "");
    auto numDirs = readLe<std::uint32_t>(bytes, optOff + 108, "opt", "");
    if (!numSec || !optSize || !magic || *magic != 0x20B || !numDirs || *numDirs < 1)
        return;
    auto expRva = readLe<std::uint32_t>(bytes, optOff + 112, "opt", "");
    auto expSz = readLe<std::uint32_t>(bytes, optOff + 116, "opt", "");
    auto sections = readSectionTable(bytes, optOff + *optSize, *numSec, "");
    if (!expRva || !expSz || *expRva == 0 || *expSz == 0 || !sections)
        return;
    auto dirOff = resolveRva(*sections, *expRva, 40, "exp", "");
    if (!dirOff)
        return;
    auto ordBase = readLe<std::uint32_t>(bytes, *dirOff + 16, "exp", "");
    auto numFuncs = readLe<std::uint32_t>(bytes, *dirOff + 20, "exp", "");
    auto addrFuncs = readLe<std::uint32_t>(bytes, *dirOff + 28, "exp", "");
    if (!ordBase || !numFuncs || !addrFuncs || *numFuncs == 0)
        return;
    if (!resolveRva(*sections, *addrFuncs, 4ull * *numFuncs, "eat", ""))
        return;
    for (std::uint32_t i = 0; i < *numFuncs; ++i) {
        auto off = resolveRva(*sections, static_cast<std::uint64_t>(*addrFuncs) + 4ull * i, 4, "eat", "");
        if (!off)
            break;
        auto val = readLe<std::uint32_t>(bytes, *off, "eat", "");
        if (val && *val != 0)
            outSet.insert("#" + std::to_string(*ordBase + i));
    }
}

} // namespace

int runInspectResolve(std::span<const std::string_view> args, Sink out, Sink err, const InspectEnv& env)
{
    std::vector<std::string> extraDirs;
    std::vector<std::string> roots;
    bool followSystem = false;
    bool textMode = false;
    bool endOfFlags = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view a = args[i];
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out, inspectResolveUsage);
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a == "--resolve")
            continue;
        if (!endOfFlags && a.size() > 1 && a.front() == '-') {
            if (a == "--text") {
                textMode = true;
                continue;
            }
            if (a == "--follow-system") {
                followSystem = true;
                continue;
            }
            if (a == "--search-dir") {
                if (i + 1 >= args.size() || args[i + 1].empty()) {
                    say(err, "forge inspect: missing value for --search-dir\n");
                    return 2;
                }
                extraDirs.push_back(slashes(std::string(args[++i])));
                continue;
            }
            say(err, "forge inspect: unknown option '" + std::string(a) + "' for --resolve\n");
            return 2;
        }
        roots.emplace_back(a);
    }

    if (roots.empty()) {
        say(err, "forge inspect: --resolve requires at least one binary path\n");
        return 2;
    }

    auto readBinaryAt = [&](const std::string& pathStr) -> std::expected<BinaryReport, std::string> {
        auto mapped = mapFile(pathStr);
        if (!mapped)
            return std::unexpected(mapped.error());
        std::string_view bytes = mapped->bytes();
        std::string repPath = slashes(pathStr);
        if (bytes.size() >= 2 && bytes[0] == 'M' && bytes[1] == 'Z')
            return readPe(repPath, bytes);
        if (bytes.size() >= 4 && bytes[0] == '\x7F' && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F')
            return readElf(repPath, bytes);
        return std::unexpected("not a PE or ELF file: " + repPath);
    };

    std::unordered_map<std::string, BinaryReport> parsedCache; // fsKey -> BinaryReport
    std::unordered_map<std::string, std::unordered_set<std::string>> peOrdinalCache;
    std::unordered_set<std::string> normSystemDirs;
    for (const std::string& sd : env.systemDirs)
        normSystemDirs.insert(normalizeFsKey(sd, env.caseInsensitiveFs));

    auto isSystemLibraryPath = [&](const std::string& fileUtf8) -> bool {
        if (normSystemDirs.empty())
            return false;
        std::size_t slash = fileUtf8.find_last_of('/');
        if (slash == std::string::npos)
            return false;
        std::string parentNorm = normalizeFsKey(fileUtf8.substr(0, slash), env.caseInsensitiveFs);
        return normSystemDirs.contains(parentNorm);
    };

    struct MissingLibFinding {
        std::string importer;
        std::string library;
        bool delayLoad = false;
    };
    struct ArchMismatchFinding {
        std::string importer;
        std::string library;
        std::string candidatePath;
        std::string expectedMachine;
        std::string actualMachine;
        std::optional<std::string> shadowedValidPath;
    };
    struct ShadowedLibFinding {
        std::string importer;
        std::string library;
        std::string winnerPath;
        std::vector<std::string> shadowedPaths;
    };
    struct MissingSymFinding {
        std::string importer;
        std::string library;
        std::string symbol;
        std::optional<std::string> version;
        std::string providerPath;
    };
    struct MissingVerFinding {
        std::string importer;
        std::string library;
        std::string version;
        std::string providerPath;
    };

    struct ResolvedEdge {
        std::string name;
        bool delayLoad = false;
        bool apiSet = false;
        std::string status; // "resolved", "api_set", "missing", "missing_delay_load", "machine_mismatch"
        std::optional<std::string> resolvedPath;
    };
    struct LoadedNode {
        std::string path;
        std::string format;
        std::string machine;
        std::string kind;
        std::vector<ResolvedEdge> dependencies;
    };

    std::vector<MissingLibFinding> missingEager;
    std::vector<MissingLibFinding> missingDelay;
    std::vector<ArchMismatchFinding> archMismatches;
    std::vector<ShadowedLibFinding> shadowedLibs;
    std::vector<MissingSymFinding> missingSymbols;
    std::vector<MissingVerFinding> missingVersions;
    std::vector<LoadedNode> allNodes;

    const auto pathDirs = splitSearchList(env.pathEnv, env.listSeparator);
    const auto ldDirs = splitSearchList(env.ldLibraryPath, ':');

    auto dirOf = [](std::string_view p) -> std::string {
        std::size_t s = p.find_last_of('/');
        return s == std::string_view::npos ? "." : std::string(p.substr(0, s));
    };

    for (const std::string& rawRoot : roots) {
        std::string rootPath = slashes(rawRoot);
        auto rootRepExp = readBinaryAt(rootPath);
        if (!rootRepExp) {
            say(err, "forge inspect: " + rootRepExp.error() + "\n");
            return 2;
        }
        std::string rootKey = normalizeFsKey(rootPath, env.caseInsensitiveFs);
        parsedCache.try_emplace(rootKey, *rootRepExp);
        const std::string rootDir = dirOf(rootRepExp->path);

        std::queue<std::string> bfs;
        std::unordered_set<std::string> visitedInClosure;
        std::vector<std::string> closureKeys;
        visitedInClosure.insert(rootKey);
        bfs.push(rootKey);

        bool anyMissingEagerInRoot = false;

        while (!bfs.empty()) {
            std::string curKey = bfs.front();
            bfs.pop();
            closureKeys.push_back(curKey);
            const BinaryReport importer = parsedCache.at(curKey);
            const std::string impDir = dirOf(importer.path);

            LoadedNode node;
            node.path = importer.path;
            node.format = importer.format;
            node.machine = importer.machine;
            node.kind = importer.kind;

            // Map lowercased (PE) or exact (ELF) needed library name -> resolved fsKey for symbol
            // checks.
            std::unordered_map<std::string, std::string> providerKeyByLibName;

            for (const NeededLibrary& lib : importer.needed) {
                ResolvedEdge edge;
                edge.name = lib.name;
                edge.delayLoad = lib.delayLoad;
                edge.apiSet = lib.apiSet;

                if (lib.apiSet) {
                    edge.status = "api_set";
                    node.dependencies.push_back(std::move(edge));
                    continue;
                }

                std::vector<std::string> searchDirs;
                bool caseInsensitiveLib = (importer.format == "pe") && env.caseInsensitiveFs;
                // Even on Linux testing PE fixtures, Windows DLL names are matched
                // case-insensitively!
                if (importer.format == "pe")
                    caseInsensitiveLib = true;

                std::vector<std::string> candidateFiles;
                std::unordered_set<std::string> seenCandKeys;
                auto pushCand = [&](const std::string& fileUtf8) {
                    std::string fk = normalizeFsKey(fileUtf8, env.caseInsensitiveFs);
                    if (seenCandKeys.insert(fk).second)
                        candidateFiles.push_back(slashes(fileUtf8));
                };

                if (importer.format == "pe") {
                    searchDirs.push_back(rootDir);
                    if (impDir != rootDir)
                        searchDirs.push_back(impDir);
                    for (const std::string& d : extraDirs)
                        searchDirs.push_back(d);
                    for (const std::string& d : env.systemDirs)
                        searchDirs.push_back(d);
                    for (const std::string& d : pathDirs)
                        searchDirs.push_back(slashes(d));

                    for (const std::string& d : searchDirs) {
                        if (auto hit = findFileInDir(d, lib.name, caseInsensitiveLib))
                            pushCand(*hit);
                    }
                } else {
                    if (lib.name.find('/') != std::string::npos) {
                        std::error_code ec;
                        if (std::filesystem::is_regular_file(pathFromUtf8(lib.name), ec))
                            pushCand(lib.name);
                    } else {
                        auto addExpandedDirs = [&](const std::vector<std::string>& rawList) {
                            for (const std::string& rawD : rawList) {
                                std::string exp = rawD;
                                for (std::string_view tok : { std::string_view("$ORIGIN"), std::string_view("${ORIGIN}") }) {
                                    for (std::size_t pos = 0; (pos = exp.find(tok, pos)) != std::string::npos;) {
                                        exp.replace(pos, tok.size(), impDir);
                                        pos += impDir.size();
                                    }
                                }
                                searchDirs.push_back(slashes(exp));
                            }
                        };
                        if (importer.runpath.empty())
                            addExpandedDirs(importer.rpath);
                        for (const std::string& d : ldDirs)
                            searchDirs.push_back(slashes(d));
                        addExpandedDirs(importer.runpath);
                        for (const std::string& d : extraDirs)
                            searchDirs.push_back(d);
                        for (const std::string& d : env.systemDirs)
                            searchDirs.push_back(d);

                        for (const std::string& d : searchDirs) {
                            if (auto hit = findFileInDir(d, lib.name, false))
                                pushCand(*hit);
                        }
                    }
                }

                if (candidateFiles.empty()) {
                    if (lib.delayLoad) {
                        edge.status = "missing_delay_load";
                        missingDelay.push_back({ importer.path, lib.name, true });
                    } else {
                        edge.status = "missing";
                        missingEager.push_back({ importer.path, lib.name, false });
                        anyMissingEagerInRoot = true;
                    }
                    node.dependencies.push_back(std::move(edge));
                    continue;
                }

                const std::string& firstFile = candidateFiles.front();
                auto firstMapped = mapFile(firstFile);
                std::optional<BinaryHeader> peeked;
                if (firstMapped)
                    peeked = peekBinaryHeader(firstMapped->bytes());

                if (!peeked || peeked->format != importer.format || peeked->machine != importer.machine) {
                    edge.status = "machine_mismatch";
                    std::optional<std::string> laterValid;
                    for (std::size_t k = 1; k < candidateFiles.size(); ++k) {
                        if (auto m2 = mapFile(candidateFiles[k])) {
                            if (auto p2 = peekBinaryHeader(m2->bytes());
                                p2 && p2->format == importer.format && p2->machine == importer.machine) {
                                laterValid = candidateFiles[k];
                                break;
                            }
                        }
                    }
                    archMismatches.push_back({ importer.path, lib.name, firstFile, importer.machine,
                                               peeked ? peeked->machine : "unrecognized", laterValid });
                    anyMissingEagerInRoot = true;
                    node.dependencies.push_back(std::move(edge));
                    continue;
                }

                std::string winKey = normalizeFsKey(firstFile, env.caseInsensitiveFs);
                if (!parsedCache.contains(winKey)) {
                    auto repExp = (importer.format == "pe") ? readPe(firstFile, firstMapped->bytes())
                                                            : readElf(firstFile, firstMapped->bytes());
                    if (!repExp) {
                        if (lib.delayLoad) {
                            edge.status = "missing_delay_load";
                            missingDelay.push_back({ importer.path, lib.name, true });
                        } else {
                            edge.status = "missing";
                            missingEager.push_back({ importer.path, lib.name, false });
                            anyMissingEagerInRoot = true;
                        }
                        node.dependencies.push_back(std::move(edge));
                        continue;
                    }
                    if (importer.format == "pe") {
                        std::unordered_set<std::string> ords;
                        addPeExportedOrdinals(firstMapped->bytes(), ords);
                        peOrdinalCache.emplace(winKey, std::move(ords));
                    }
                    parsedCache.emplace(winKey, std::move(*repExp));
                }

                edge.status = "resolved";
                edge.resolvedPath = firstFile;
                providerKeyByLibName[importer.format == "pe" ? lowered(lib.name) : lib.name] = winKey;

                if (candidateFiles.size() > 1) {
                    std::vector<std::string> rest(candidateFiles.begin() + 1, candidateFiles.end());
                    shadowedLibs.push_back({ importer.path, lib.name, firstFile, std::move(rest) });
                }

                if ((followSystem || !isSystemLibraryPath(firstFile)) && visitedInClosure.insert(winKey).second)
                    bfs.push(winKey);

                node.dependencies.push_back(std::move(edge));
            }

            // PE per-library symbol verification (names, ordinals, and forwarder stubs in
            // exports[]).
            if (importer.format == "pe") {
                std::unordered_map<std::string, std::unordered_set<std::string>> exportCache;
                for (const ImportedSymbol& sym : importer.imports) {
                    if (!sym.library)
                        continue;
                    std::string libKey = lowered(*sym.library);
                    auto pit = providerKeyByLibName.find(libKey);
                    if (pit == providerKeyByLibName.end())
                        continue; // API set or already reported as missing DLL
                    const std::string& provFsKey = pit->second;
                    const BinaryReport& prov = parsedCache.at(provFsKey);
                    auto [eit, inserted] = exportCache.try_emplace(provFsKey);
                    if (inserted) {
                        for (const ExportedSymbol& ex : prov.exports)
                            eit->second.insert(ex.name);
                        if (auto oit = peOrdinalCache.find(provFsKey); oit != peOrdinalCache.end())
                            eit->second.insert(oit->second.begin(), oit->second.end());
                    }
                    if (!eit->second.contains(sym.name))
                        missingSymbols.push_back({ importer.path, *sym.library, sym.name, std::nullopt, prov.path });
                }
            } else {
                // ELF .gnu.version_r verification against each directly needed provider.
                for (const RequiredVersion& rv : importer.requiredVersions) {
                    auto pit = providerKeyByLibName.find(rv.library);
                    if (pit == providerKeyByLibName.end())
                        continue;
                    const BinaryReport& prov = parsedCache.at(pit->second);
                    bool verFound = (prov.name && *prov.name == rv.version);
                    if (!verFound) {
                        for (const ExportedSymbol& ex : prov.exports) {
                            if (ex.version && *ex.version == rv.version) {
                                verFound = true;
                                break;
                            }
                        }
                    }
                    if (!verFound)
                        missingVersions.push_back({ importer.path, rv.library, rv.version, prov.path });
                }
            }

            allNodes.push_back(std::move(node));
        }

        // ELF global symbol scope check when all eager DT_NEEDED libraries in the closure resolved.
        const BinaryReport& rootRep = parsedCache.at(rootKey);
        if (rootRep.format == "elf" && !anyMissingEagerInRoot) {
            std::unordered_set<std::string> globalExports;
            for (const std::string& k : closureKeys) {
                const BinaryReport& r = parsedCache.at(k);
                for (const ExportedSymbol& ex : r.exports)
                    globalExports.insert(ex.name);
            }
            // Only check the root binary's imports against the loaded closure (system libc/ld-linux
            // share private GLIBC_PRIVATE loader symbols when ld-linux is implicit).
            for (const ImportedSymbol& imp : rootRep.imports) {
                if (!globalExports.contains(imp.name)) {
                    missingSymbols.push_back(
                        { rootRep.path, imp.library.value_or("<global>"), imp.name, imp.version, "<closure>" });
                }
            }
        }
    }

    const bool ok = missingEager.empty() && archMismatches.empty() && missingSymbols.empty() && missingVersions.empty();

    if (textMode) {
        std::string t = std::string("status: ") + (ok ? "ok" : "unresolved") +
                        " | binariesLoaded: " + std::to_string(allNodes.size()) +
                        " | missingLibraries: " + std::to_string(missingEager.size()) +
                        " | archMismatches: " + std::to_string(archMismatches.size()) +
                        " | missingSymbols: " + std::to_string(missingSymbols.size()) + "\n";
        for (const auto& m : missingEager)
            t += "  MISSING LIB: " + m.library + " (needed by " + m.importer + ")\n";
        for (const auto& mm : archMismatches) {
            t += "  ARCH MISMATCH: " + mm.library + " -> " + mm.candidatePath + " is " + mm.actualMachine +
                 ", expected " + mm.expectedMachine + " (needed by " + mm.importer + ")";
            if (mm.shadowedValidPath)
                t += " [valid copy shadowed at " + *mm.shadowedValidPath + "]";
            t += '\n';
        }
        for (const auto& ms : missingSymbols)
            t += "  MISSING SYMBOL: " + ms.symbol + " in " + ms.library + " (" + ms.providerPath +
                 ", needed by " + ms.importer + ")\n";
        for (const auto& mv : missingVersions)
            t += "  MISSING VERSION: " + mv.version + " in " + mv.library + " (" + mv.providerPath +
                 ", needed by " + mv.importer + ")\n";
        for (const auto& sh : shadowedLibs)
            t += "  SHADOWED: " + sh.library + " -> " + sh.winnerPath + " shadows " + sh.shadowedPaths.front() + "\n";
        say(out, t);
        return ok ? 0 : 1;
    }

    JsonWriter jw;
    jw.beginObject();
    jw.key("ok").boolean(ok);
    jw.key("loadedCount").integer(allNodes.size());
    jw.key("missingLibraries").beginArray();
    for (const auto& m : missingEager) {
        jw.beginObject().key("importer").string(m.importer).key("library").string(m.library).endObject();
    }
    jw.endArray();
    jw.key("missingDelayLoads").beginArray();
    for (const auto& m : missingDelay) {
        jw.beginObject().key("importer").string(m.importer).key("library").string(m.library).endObject();
    }
    jw.endArray();
    jw.key("machineMismatches").beginArray();
    for (const auto& mm : archMismatches) {
        jw.beginObject()
            .key("importer")
            .string(mm.importer)
            .key("library")
            .string(mm.library)
            .key("candidatePath")
            .string(mm.candidatePath)
            .key("expectedMachine")
            .string(mm.expectedMachine)
            .key("actualMachine")
            .string(mm.actualMachine)
            .key("shadowedValidPath");
        if (mm.shadowedValidPath)
            jw.string(*mm.shadowedValidPath);
        else
            jw.null();
        jw.endObject();
    }
    jw.endArray();
    jw.key("missingSymbols").beginArray();
    for (const auto& ms : missingSymbols) {
        jw.beginObject()
            .key("importer")
            .string(ms.importer)
            .key("library")
            .string(ms.library)
            .key("symbol")
            .string(ms.symbol)
            .key("version");
        if (ms.version)
            jw.string(*ms.version);
        else
            jw.null();
        jw.key("providerPath").string(ms.providerPath);
        jw.endObject();
    }
    jw.endArray();
    jw.key("missingVersions").beginArray();
    for (const auto& mv : missingVersions) {
        jw.beginObject()
            .key("importer")
            .string(mv.importer)
            .key("library")
            .string(mv.library)
            .key("version")
            .string(mv.version)
            .key("providerPath")
            .string(mv.providerPath)
            .endObject();
    }
    jw.endArray();
    jw.key("shadowedLibraries").beginArray();
    for (const auto& sh : shadowedLibs) {
        jw.beginObject()
            .key("importer")
            .string(sh.importer)
            .key("library")
            .string(sh.library)
            .key("winnerPath")
            .string(sh.winnerPath)
            .key("shadowedPaths")
            .beginArray();
        for (const std::string& sp : sh.shadowedPaths)
            jw.string(sp);
        jw.endArray().endObject();
    }
    jw.endArray();
    jw.key("binaries").beginArray();
    for (const LoadedNode& n : allNodes) {
        jw.beginObject()
            .key("path")
            .string(n.path)
            .key("format")
            .string(n.format)
            .key("machine")
            .string(n.machine)
            .key("kind")
            .string(n.kind)
            .key("dependencies")
            .beginArray();
        for (const ResolvedEdge& d : n.dependencies) {
            jw.beginObject()
                .key("name")
                .string(d.name)
                .key("delayLoad")
                .boolean(d.delayLoad)
                .key("apiSet")
                .boolean(d.apiSet)
                .key("status")
                .string(d.status)
                .key("resolvedPath");
            if (d.resolvedPath)
                jw.string(*d.resolvedPath);
            else
                jw.null();
            jw.endObject();
        }
        jw.endArray().endObject();
    }
    jw.endArray();
    jw.endObject();
    say(out, jw.text() + "\n");
    return ok ? 0 : 1;
}

int runInspectPath(std::span<const std::string_view> args, Sink out, Sink err, const InspectEnv& env)
{
    bool textMode = false;
    bool endOfFlags = false;
    std::vector<std::string> queries;

    for (std::string_view a : args) {
        if (!endOfFlags && (a == "--help" || a == "-h")) {
            sayHelp(out, inspectPathUsage);
            return 0;
        }
        if (!endOfFlags && a == "--") {
            endOfFlags = true;
            continue;
        }
        if (!endOfFlags && a == "--path")
            continue;
        if (!endOfFlags && a.size() > 1 && a.front() == '-') {
            if (a == "--text") {
                textMode = true;
                continue;
            }
            say(err, "forge inspect: unknown option '" + std::string(a) + "' for --path\n");
            return 2;
        }
        queries.emplace_back(a);
    }

    const auto rawDirs = splitSearchList(env.pathEnv, env.listSeparator);
    struct PathDirEntry {
        std::size_t index = 0;
        std::string raw;
        std::string normalized;
        std::string status; // "ok", "missing", "not_directory"
        std::optional<std::size_t> duplicateOf;
    };
    std::vector<PathDirEntry> entries;
    entries.reserve(rawDirs.size());
    std::unordered_map<std::string, std::size_t> firstSeenByNorm;
    std::size_t missingDirs = 0;
    std::size_t duplicateDirs = 0;

    for (std::size_t idx = 0; idx < rawDirs.size(); ++idx) {
        PathDirEntry e;
        e.index = idx;
        e.raw = slashes(rawDirs[idx]);
        std::error_code ec;
        std::filesystem::path fp = pathFromUtf8(rawDirs[idx]);
        auto st = std::filesystem::status(fp, ec);
        if (ec || !std::filesystem::exists(st)) {
            e.status = "missing";
            e.normalized = e.raw;
            ++missingDirs;
        } else if (!std::filesystem::is_directory(st)) {
            e.status = "not_directory";
            e.normalized = e.raw;
            ++missingDirs;
        } else {
            e.status = "ok";
            e.normalized = normalizeFsKey(rawDirs[idx], env.caseInsensitiveFs);
            auto [it, inserted] = firstSeenByNorm.emplace(e.normalized, idx);
            if (!inserted) {
                e.duplicateOf = it->second;
                ++duplicateDirs;
            }
        }
        entries.push_back(std::move(e));
    }

    const bool nearSetxLimit =
        (env.listSeparator == ';' && env.pathEnv.size() >= 1023 && env.pathEnv.size() <= 1025);

    std::vector<std::string> pathexts;
    if (env.caseInsensitiveFs) {
        for (std::string& ext : splitSearchList(env.pathextEnv.empty() ? ".COM;.EXE;.BAT;.CMD" : env.pathextEnv, ';'))
            pathexts.push_back(lowered(ext));
    }

    struct ResolvedMatch {
        std::string path;
        std::optional<std::string> machine;
        std::uint64_t sizeBytes = 0;
    };
    auto inspectMatchFile = [&](const std::string& pStr) -> ResolvedMatch {
        ResolvedMatch m;
        m.path = slashes(pStr);
        std::error_code ec;
        auto sz = std::filesystem::file_size(pathFromUtf8(pStr), ec);
        if (!ec)
            m.sizeBytes = sz;
        if (auto mapped = mapFile(pStr)) {
            if (auto pk = peekBinaryHeader(mapped->bytes()))
                m.machine = pk->machine;
        }
        return m;
    };

    struct QueryResult {
        std::string query;
        bool found = false;
        std::optional<ResolvedMatch> winner;
        std::vector<ResolvedMatch> shadowed;
    };
    std::vector<QueryResult> queryResults;
    bool allFound = true;

    struct ShadowGroup {
        std::string command;
        ResolvedMatch winner;
        std::vector<ResolvedMatch> shadowed;
    };
    std::vector<ShadowGroup> shadowedCommands;
    bool shadowedTruncated = false;

    if (!queries.empty()) {
        for (const std::string& q : queries) {
            QueryResult qr;
            qr.query = q;
            bool hasExt = q.find('.') != std::string::npos;
            std::vector<std::string> matches;
            std::unordered_set<std::string> seenFiles;

            for (const PathDirEntry& de : entries) {
                if (de.status != "ok" || de.duplicateOf.has_value())
                    continue;
                if (env.caseInsensitiveFs) {
                    if (hasExt) {
                        if (auto hit = findFileInDir(de.raw, q, true)) {
                            if (seenFiles.insert(normalizeFsKey(*hit, true)).second)
                                matches.push_back(*hit);
                        }
                    } else {
                        for (const std::string& ext : pathexts) {
                            if (auto hit = findFileInDir(de.raw, q + ext, true)) {
                                if (seenFiles.insert(normalizeFsKey(*hit, true)).second)
                                    matches.push_back(*hit);
                            }
                        }
                    }
                } else {
                    if (auto hit = findFileInDir(de.raw, q, false)) {
#ifndef _WIN32
                        bool okExec = hasExt || (access(hit->c_str(), X_OK) == 0);
#else
                        bool okExec = true;
#endif
                        if (okExec && seenFiles.insert(normalizeFsKey(*hit, false)).second)
                            matches.push_back(*hit);
                    }
                }
            }

            if (!matches.empty()) {
                qr.found = true;
                qr.winner = inspectMatchFile(matches.front());
                for (std::size_t k = 1; k < matches.size(); ++k)
                    qr.shadowed.push_back(inspectMatchFile(matches[k]));
            } else {
                allFound = false;
            }
            queryResults.push_back(std::move(qr));
        }
    } else {
        std::map<std::string, std::vector<std::string>> byCommand;
        std::map<std::string, std::unordered_set<std::string>> seenPerCommand;

        for (const PathDirEntry& de : entries) {
            if (de.status != "ok" || de.duplicateOf.has_value())
                continue;
            std::error_code ec;
            for (std::filesystem::directory_iterator it(pathFromUtf8(de.raw), ec), end; !ec && it != end;
                 it.increment(ec)) {
                if (!it->is_regular_file(ec))
                    continue;
                std::string fname = pathToUtf8(it->path().filename());
                std::string fullP = pathToUtf8(it->path());
                if (env.caseInsensitiveFs) {
                    std::string low = lowered(fname);
                    bool matchedExt = false;
                    std::string stem = low;
                    for (const std::string& ext : pathexts) {
                        if (low.size() > ext.size() && low.ends_with(ext)) {
                            matchedExt = true;
                            stem = low.substr(0, low.size() - ext.size());
                            break;
                        }
                    }
                    if (!matchedExt)
                        continue;
                    if (seenPerCommand[stem].insert(normalizeFsKey(fullP, true)).second)
                        byCommand[stem].push_back(fullP);
                } else {
#ifndef _WIN32
                    if (access(fullP.c_str(), X_OK) != 0)
                        continue;
#endif
                    if (seenPerCommand[fname].insert(normalizeFsKey(fullP, false)).second)
                        byCommand[fname].push_back(fullP);
                }
            }
        }

        for (auto& [cmd, paths] : byCommand) {
            if (paths.size() < 2)
                continue;
            ShadowGroup sg;
            sg.command = cmd;
            sg.winner = inspectMatchFile(paths.front());
            for (std::size_t k = 1; k < paths.size(); ++k)
                sg.shadowed.push_back(inspectMatchFile(paths[k]));
            shadowedCommands.push_back(std::move(sg));
        }
        if (shadowedCommands.size() > 100) {
            shadowedCommands.resize(100);
            shadowedTruncated = true;
        }
    }

    int exitCode = (!queries.empty() && !allFound) ? 1 : 0;

    if (textMode) {
        std::string t = "pathLength: " + std::to_string(env.pathEnv.size()) +
                        " | entries: " + std::to_string(entries.size()) +
                        " | missingDirs: " + std::to_string(missingDirs) +
                        " | duplicateDirs: " + std::to_string(duplicateDirs);
        if (nearSetxLimit)
            t += " | WARNING: PATH length near 1024-char Windows setx truncation limit";
        t += '\n';
        for (const auto& de : entries) {
            if (de.status != "ok")
                t += "  [" + std::to_string(de.index) + "] " + de.status + ": " + de.raw + "\n";
            else if (de.duplicateOf)
                t += "  [" + std::to_string(de.index) + "] duplicate of [" + std::to_string(*de.duplicateOf) +
                     "]: " + de.raw + "\n";
        }
        for (const auto& qr : queryResults) {
            if (!qr.found) {
                t += "  " + qr.query + ": NOT FOUND\n";
            } else {
                t += "  " + qr.query + ": " + qr.winner->path +
                     (qr.winner->machine ? " (" + *qr.winner->machine + ")" : "") + "\n";
                for (const auto& sh : qr.shadowed)
                    t += "    shadowed: " + sh.path + (sh.machine ? " (" + *sh.machine + ")" : "") + "\n";
            }
        }
        for (const auto& sg : shadowedCommands) {
            t += "  shadowed '" + sg.command + "': " + sg.winner.path + " -> " + sg.shadowed.front().path + "\n";
        }
        say(out, t);
        return exitCode;
    }

    auto writeMatchJson = [&](JsonWriter& jw, const ResolvedMatch& m) {
        jw.beginObject().key("path").string(m.path).key("machine");
        if (m.machine)
            jw.string(*m.machine);
        else
            jw.null();
        jw.key("sizeBytes").integer(m.sizeBytes).endObject();
    };

    JsonWriter jw;
    jw.beginObject();
    jw.key("pathLength").integer(env.pathEnv.size());
    jw.key("nearSetxTruncationLimit").boolean(nearSetxLimit);
    jw.key("entryCount").integer(entries.size());
    jw.key("missingDirCount").integer(missingDirs);
    jw.key("duplicateDirCount").integer(duplicateDirs);
    jw.key("entries").beginArray();
    for (const auto& de : entries) {
        jw.beginObject()
            .key("index")
            .integer(de.index)
            .key("path")
            .string(de.raw)
            .key("status")
            .string(de.status)
            .key("duplicateOf");
        if (de.duplicateOf)
            jw.integer(*de.duplicateOf);
        else
            jw.null();
        jw.endObject();
    }
    jw.endArray();

    if (!queries.empty()) {
        jw.key("queries").beginArray();
        for (const auto& qr : queryResults) {
            jw.beginObject().key("query").string(qr.query).key("found").boolean(qr.found).key("winner");
            if (qr.winner)
                writeMatchJson(jw, *qr.winner);
            else
                jw.null();
            jw.key("shadowed").beginArray();
            for (const auto& sh : qr.shadowed)
                writeMatchJson(jw, sh);
            jw.endArray().endObject();
        }
        jw.endArray();
    } else {
        jw.key("shadowedTruncated").boolean(shadowedTruncated);
        jw.key("shadowedCommands").beginArray();
        for (const auto& sg : shadowedCommands) {
            jw.beginObject().key("command").string(sg.command).key("winner");
            writeMatchJson(jw, sg.winner);
            jw.key("shadowed").beginArray();
            for (const auto& sh : sg.shadowed)
                writeMatchJson(jw, sh);
            jw.endArray().endObject();
        }
        jw.endArray();
    }

    jw.endObject();
    say(out, jw.text() + "\n");
    return exitCode;
}

int inspectCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    bool wantResolve = false;
    bool wantPath = false;
    bool wantHelp = false;
    for (std::string_view a : args) {
        if (a == "--")
            break;
        if (a == "--resolve")
            wantResolve = true;
        else if (a == "--path")
            wantPath = true;
        else if (a == "--help" || a == "-h")
            wantHelp = true;
    }
    if (wantResolve && wantPath) {
        say(err, "forge inspect: cannot combine --resolve and --path\n");
        return 2;
    }
    if (wantResolve)
        return runInspectResolve(args, out, err, makeNativeInspectEnv());
    if (wantPath)
        return runInspectPath(args, out, err, makeNativeInspectEnv());
    if (wantHelp) {
        sayHelp(out, inspectUsage);
        return 0;
    }
    if (args.empty()) {
        say(err, "forge inspect: give at least one file or directory\n");
        return 2;
    }
    std::vector<std::string> paths;
    paths.reserve(args.size());
    for (std::string_view a : args)
        paths.emplace_back(a);
    return inspectPaths(paths, out, err);
}
