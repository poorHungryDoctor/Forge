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

#include <cerrno>
#include <cstring>
#endif

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <unordered_map>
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
    // usual "not in the file" error, not an attempt at a many-GB allocation (32-bit length * 4 would
    // itself overflow first).
    auto addressTableExtent = resolveRva(sections, *addressOfFunctions, 4ull * *numberOfFunctions, "export address table", path);
    if (!addressTableExtent)
        return std::unexpected(addressTableExtent.error());
    std::vector<std::uint32_t> addressTable(*numberOfFunctions);
    for (std::uint32_t i = 0; i < *numberOfFunctions; ++i)
    {
        auto entryOffset = resolveRva(sections, static_cast<std::uint64_t>(*addressOfFunctions) + 4ull * i, 4,
                                      "export address table", path);
        if (!entryOffset)
            return std::unexpected(entryOffset.error());
        auto value = readLe<std::uint32_t>(bytes, *entryOffset, "export address table", path);
        if (!value)
            return std::unexpected(value.error());
        addressTable[i] = *value;
    }

    auto nameTableExtent = resolveRva(sections, *addressOfNames, 4ull * *numberOfNames, "export name table", path);
    if (!nameTableExtent)
        return std::unexpected(nameTableExtent.error());
    std::vector<std::string> names(*numberOfNames);
    for (std::uint32_t j = 0; j < *numberOfNames; ++j)
    {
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
    std::vector<std::uint16_t> ordinalTable(*numberOfNames);
    for (std::uint32_t j = 0; j < *numberOfNames; ++j)
    {
        auto entryOffset = resolveRva(sections, static_cast<std::uint64_t>(*addressOfNameOrdinals) + 2ull * j, 2,
                                      "export ordinal table", path);
        if (!entryOffset)
            return std::unexpected(entryOffset.error());
        auto value = readLe<std::uint16_t>(bytes, *entryOffset, "export ordinal table", path);
        if (!value)
            return std::unexpected(value.error());
        ordinalTable[j] = *value;
    }

    for (std::uint32_t i = 0; i < *numberOfFunctions; ++i)
    {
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
