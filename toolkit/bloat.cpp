// forge bloat: deterministic PE32+ and ELF64 size attribution and comparison.
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <mutex>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
std::mutex& forgeDbgHelpMutex()
{
    static std::mutex mutex;
    return mutex;
}
#endif

namespace
{
constexpr std::uint32_t peCode = 0x00000020u;
constexpr std::uint32_t peInitializedData = 0x00000040u;
constexpr std::uint32_t peUninitializedData = 0x00000080u;
constexpr std::uint32_t peMemExecute = 0x20000000u;
constexpr std::uint32_t peMemWrite = 0x80000000u;

constexpr std::uint32_t elfShtSymtab = 2;
constexpr std::uint32_t elfShtStrtab = 3;
constexpr std::uint32_t elfShtNobits = 8;
constexpr std::uint32_t elfShtDynsym = 11;
constexpr std::uint64_t elfShfWrite = 0x1;
constexpr std::uint64_t elfShfAlloc = 0x2;
constexpr std::uint64_t elfShfExecInstr = 0x4;
constexpr std::uint8_t elfStbLocal = 0;
constexpr std::uint8_t elfStbGlobal = 1;
constexpr std::uint8_t elfStbWeak = 2;
constexpr std::uint8_t elfSttObject = 1;
constexpr std::uint8_t elfSttFunc = 2;
constexpr std::uint8_t elfSttFile = 4;

template <typename T>
std::expected<T, std::string> readLe(std::string_view bytes, std::size_t offset, std::string_view what)
{
    if (offset > bytes.size() || sizeof(T) > bytes.size() - offset)
        return std::unexpected(std::string(what) + " at offset " + std::to_string(offset) +
                               " is past end of file (" + std::to_string(bytes.size()) + " bytes)");
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + i])) << (8u * i);
    return static_cast<T>(value);
}

std::expected<std::string, std::string> readCString(std::string_view bytes, std::size_t offset, std::string_view what)
{
    if (offset >= bytes.size())
        return std::unexpected(std::string(what) + " is past end of string table");
    const std::size_t end = bytes.find('\0', offset);
    if (end == std::string_view::npos)
        return std::unexpected(std::string(what) + " is not NUL-terminated");
    return std::string(bytes.substr(offset, end - offset));
}

bool rangeWithin(std::uint64_t offset, std::uint64_t size, std::size_t total)
{
    return offset <= static_cast<std::uint64_t>(total) && size <= static_cast<std::uint64_t>(total) - offset;
}

std::uint64_t saturatingAdd(std::uint64_t left, std::uint64_t right)
{
    if (right > std::numeric_limits<std::uint64_t>::max() - left)
        return std::numeric_limits<std::uint64_t>::max();
    return left + right;
}

struct BloatSection
{
    std::string name;
    std::uint64_t virtualAddress = 0;
    std::uint64_t virtualSize = 0;
    std::uint64_t fileBytes = 0;
    std::string kind;
};

struct BloatSymbol
{
    std::string rawName;
    std::string name;
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    std::string kind;
    std::string tag;
    std::string binding;
    std::string section;
    std::string unit;
    std::uint32_t flags = 0;
    bool data = false;
    bool local = false;
    bool pdbFileStatic = false;
    std::uint32_t pdbCompiland = 0;
};

struct BloatTemplate
{
    std::string family;
    std::size_t instantiations = 0;
    std::uint64_t bytes = 0;
    std::string largestSymbol;
    std::uint64_t largestBytes = 0;
};

struct BloatDuplicate
{
    std::string name;
    std::size_t copies = 0;
    std::uint64_t totalBytes = 0;
    std::uint64_t wastedBytes = 0;
    std::vector<std::string> units;
};

struct BloatUnit
{
    std::string name;
    std::uint64_t bytes = 0;
    std::size_t symbols = 0;
};

struct BloatReport
{
    std::string path;
    std::string format;
    std::string machine;
    std::uint64_t fileBytes = 0;
    std::uint64_t virtualBytes = 0;
    std::string symbolsSource = "none";
    std::string pdbPath;
    std::string pdbGuid;
    std::uint32_t pdbAge = 0;
    std::vector<BloatSection> sections;
    std::vector<BloatSymbol> symbols;
    std::vector<BloatUnit> units;
    std::vector<BloatTemplate> templates;
    std::vector<BloatDuplicate> duplicateStatics;
    std::vector<BloatSymbol> startupInitializers;
    std::uint64_t attributedBytes = 0;
    std::uint64_t unattributedBytes = 0;
    std::uint64_t templateBytes = 0;
    std::uint64_t duplicateStaticWastedBytes = 0;
    std::uint64_t startupInitializerBytes = 0;
};

bool isOperatorAngle(std::string_view name, std::size_t pos)
{
    std::size_t token = name.rfind("operator", pos);
    if (token == std::string_view::npos)
        return false;
    std::size_t after = token + 8;
    while (after < name.size() && std::isspace(static_cast<unsigned char>(name[after])))
        ++after;
    return after == pos || after == pos - 1;
}

std::string normalizeTemplateFamily(std::string_view name)
{
    std::string result;
    std::size_t pos = 0;
    while (pos < name.size())
    {
        if (name[pos] == '<' && !isOperatorAngle(name, pos))
        {
            int depth = 1;
            std::size_t end = pos + 1;
            for (; end < name.size() && depth != 0; ++end)
            {
                if (name[end] == '<' && !isOperatorAngle(name, end))
                    ++depth;
                else if (name[end] == '>')
                    --depth;
            }
            if (depth == 0)
            {
                result += "<...>";
                pos = end;
                continue;
            }
        }
        result.push_back(name[pos++]);
    }
    return result;
}

bool hasTemplateArguments(std::string_view name)
{
    return normalizeTemplateFamily(name) != name && normalizeTemplateFamily(name).find("<...>") != std::string::npos;
}

std::string normalizeStaticName(std::string_view name)
{
    std::string result(name);
    auto removeBackticks = result.find('`');
    if (removeBackticks != std::string::npos)
        result.resize(removeBackticks);
    const std::string anon1 = "(anonymous namespace)::";
    for (;;)
    {
        const std::size_t at = result.find(anon1);
        if (at == std::string::npos)
            break;
        result.erase(at, anon1.size());
    }
    return normalizeTemplateFamily(result);
}

class ItaniumDemangler
{
public:
    explicit ItaniumDemangler(std::string_view text) : text_(text)
    {
    }

    std::string demangle()
    {
        if (!text_.starts_with("_Z"))
            return std::string(text_);
        pos_ = 2;
        const bool nested = take('N');
        std::vector<std::string> parts;
        while (pos_ < text_.size())
        {
            while (nested && pos_ < text_.size() &&
                   (text_[pos_] == 'K' || text_[pos_] == 'V' || text_[pos_] == 'r'))
                ++pos_;
            if (nested && take('E'))
                break;
            if (take('S'))
            {
                if (take('t') || take('s') || take('o'))
                    parts.push_back("std");
                else if (take('a'))
                    parts.push_back("std::allocator");
                else if (take('b'))
                    parts.push_back("std::basic_string");
                else
                    --pos_;
                continue;
            }
            if (std::isdigit(static_cast<unsigned char>(text_[pos_])) != 0)
            {
                std::size_t length = 0;
                while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_])) != 0)
                {
                    length = length * 10 + static_cast<std::size_t>(text_[pos_] - '0');
                    ++pos_;
                }
                if (length > text_.size() - pos_)
                    return std::string(text_);
                std::string component(text_.substr(pos_, length));
                pos_ += length;
                if (take('I'))
                {
                    component += '<';
                    bool first = true;
                    while (pos_ < text_.size() && text_[pos_] != 'E')
                    {
                        std::string argument = parseTemplateArgument();
                        if (argument.empty())
                            break;
                        if (!first)
                            component += ", ";
                        first = false;
                        component += argument;
                    }
                    take('E');
                    component += '>';
                }
                parts.push_back(std::move(component));
                continue;
            }
            if (nested && text_.size() - pos_ >= 2)
            {
                const std::string_view code = text_.substr(pos_, 2);
                std::string operatorName;
                if (code == "pl")
                    operatorName = "operator+";
                else if (code == "ls")
                    operatorName = "operator<<";
                else if (code == "rs")
                    operatorName = "operator>>";
                else if (code == "C1" || code == "C2")
                    operatorName = "constructor";
                else if (code == "D1" || code == "D2")
                    operatorName = "destructor";
                if (!operatorName.empty())
                {
                    pos_ += 2;
                    parts.push_back(std::move(operatorName));
                    continue;
                }
            }
            if (!nested)
                break;
            break;
        }
        if (parts.empty())
            return std::string(text_);
        std::string result;
        for (std::size_t i = 0; i < parts.size(); ++i)
        {
            if (i != 0)
                result += "::";
            result += parts[i];
        }
        return result;
    }

private:
    bool take(char value)
    {
        if (pos_ < text_.size() && text_[pos_] == value)
        {
            ++pos_;
            return true;
        }
        return false;
    }

    std::string parseTemplateArgument()
    {
        if (take('i'))
            return "int";
        if (take('c'))
            return "char";
        if (take('l'))
            return "long";
        if (take('b'))
            return "bool";
        if (take('d'))
            return "double";
        if (take('v'))
            return "void";
        if (take('S'))
        {
            std::string result;
            if (take('t') || take('s'))
                result = "std";
            else if (take('b'))
                result = "std::basic_string";
            else if (take('a'))
                result = "std::allocator";
            else if (take('_'))
                result = "substitution";
            else
            {
                while (pos_ < text_.size() && text_[pos_] != 'E' && text_[pos_] != '_')
                    ++pos_;
                take('_');
                result = "substitution";
            }
            if (take('I'))
            {
                result += '<';
                bool first = true;
                while (pos_ < text_.size() && text_[pos_] != 'E')
                {
                    const std::string argument = parseTemplateArgument();
                    if (argument.empty())
                        break;
                    if (!first)
                        result += ", ";
                    first = false;
                    result += argument;
                }
                take('E');
                result += '>';
            }
            return result;
        }
        if (take('L'))
        {
            const std::string type = parseTemplateArgument();
            std::size_t begin = pos_;
            while (pos_ < text_.size() && text_[pos_] != 'E')
                ++pos_;
            take('E');
            return type + "(" + std::string(text_.substr(begin, pos_ - begin - (pos_ > begin ? 1u : 0u))) + ")";
        }
        if (std::isdigit(static_cast<unsigned char>(text_[pos_])) != 0)
        {
            std::size_t length = 0;
            while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_])) != 0)
            {
                length = length * 10 + static_cast<std::size_t>(text_[pos_] - '0');
                ++pos_;
            }
            if (length <= text_.size() - pos_)
            {
                std::string result(text_.substr(pos_, length));
                pos_ += length;
                return result;
            }
        }
        if (pos_ < text_.size())
            ++pos_;
        return {};
    }

    std::string_view text_;
    std::size_t pos_ = 0;
};

std::string demangleName(std::string_view name)
{
    return ItaniumDemangler(name).demangle();
}

const BloatSection* sectionForAddress(const BloatReport& report, std::uint64_t address)
{
    for (const BloatSection& section : report.sections)
    {
        const std::uint64_t span = std::max(section.virtualSize, section.fileBytes);
        if (address >= section.virtualAddress && address - section.virtualAddress < span)
            return &section;
    }
    return nullptr;
}

bool isStartupInitializer(std::string_view name)
{
    return name.find("__cxx_global_var_init") != std::string_view::npos ||
           name.find("_GLOBAL__sub_I_") != std::string_view::npos ||
           name.find("dynamic initializer for ") != std::string_view::npos ||
           name.find("dynamic atexit destructor for ") != std::string_view::npos;
}

void finalizeReport(BloatReport& report)
{
    std::map<std::string, BloatUnit> unitMap;
    std::map<std::string, BloatTemplate> templateMap;
    std::map<std::string, std::vector<const BloatSymbol*>> duplicateMap;
    const bool pe = report.format == "pe";
    std::uint64_t attributed = 0;
    for (const BloatSymbol& symbol : report.symbols)
    {
        attributed = saturatingAdd(attributed, symbol.size);
        if (!symbol.unit.empty())
        {
            BloatUnit& unit = unitMap[symbol.unit];
            unit.name = symbol.unit;
            unit.bytes = saturatingAdd(unit.bytes, symbol.size);
            ++unit.symbols;
        }
        if (hasTemplateArguments(symbol.name))
        {
            const std::string family = normalizeTemplateFamily(symbol.name);
            BloatTemplate& item = templateMap[family];
            item.family = family;
            ++item.instantiations;
            item.bytes = saturatingAdd(item.bytes, symbol.size);
            if (symbol.size >= item.largestBytes)
            {
                item.largestBytes = symbol.size;
                item.largestSymbol = symbol.name;
            }
        }
        if (isStartupInitializer(symbol.name) || symbol.section == ".init_array" || symbol.section.starts_with(".CRT$XCU"))
        {
            report.startupInitializers.push_back(symbol);
            report.startupInitializerBytes = saturatingAdd(report.startupInitializerBytes, symbol.size);
        }
        if (pe)
        {
            if (symbol.pdbFileStatic && !symbol.name.empty())
                duplicateMap[symbol.name].push_back(&symbol);
        }
        else if (symbol.data)
            duplicateMap[normalizeStaticName(symbol.name)].push_back(&symbol);
    }
    report.attributedBytes = attributed;
    const std::uint64_t virtualBytes = [&]
    {
        std::uint64_t sum = 0;
        for (const BloatSection& section : report.sections)
        {
            if (section.kind != "other")
                sum = saturatingAdd(sum, section.virtualSize);
        }
        return sum;
    }();
    report.virtualBytes = virtualBytes;
    report.unattributedBytes = virtualBytes > attributed ? virtualBytes - attributed : 0;

    for (auto& [name, item] : unitMap)
    {
        (void)name;
        report.units.push_back(std::move(item));
    }
    for (auto& [name, item] : templateMap)
    {
        (void)name;
        report.templateBytes = saturatingAdd(report.templateBytes, item.bytes);
        report.templates.push_back(std::move(item));
    }
    for (const auto& [name, copies] : duplicateMap)
    {
        std::set<std::uint64_t> addresses;
        std::set<std::uint32_t> compilands;
        // PDB names alone cannot prove equal contents. Require matching recorded sizes and
        // count each allocation once, not repeated records or copies in the same known TU.
        if (pe && std::any_of(copies.begin(), copies.end(), [&](const BloatSymbol* symbol)
            { return symbol->size != copies.front()->size; }))
            continue;
        std::uint64_t total = 0;
        std::uint64_t largest = 0;
        bool internal = pe;
        BloatDuplicate item;
        item.name = name;
        for (const BloatSymbol* symbol : copies)
        {
            if (pe && (addresses.contains(symbol->address) ||
                       (symbol->pdbCompiland != 0 && compilands.contains(symbol->pdbCompiland))))
                continue;
            addresses.insert(symbol->address);
            if (pe && symbol->pdbCompiland != 0)
                compilands.insert(symbol->pdbCompiland);
            ++item.copies;
            total = saturatingAdd(total, symbol->size);
            largest = std::max(largest, symbol->size);
            internal = internal || symbol->local || symbol->name.find("(anonymous namespace)") != std::string::npos;
            const std::string where = symbol->unit.empty() ? symbol->section : symbol->unit;
            if (std::find(item.units.begin(), item.units.end(), where) == item.units.end() && item.units.size() < 4)
                item.units.push_back(where);
        }
        if (item.copies < 2 || addresses.size() < 2)
            continue;
        if (!internal)
        {
            std::set<std::string> units;
            for (const BloatSymbol* symbol : copies)
                if (!symbol->unit.empty())
                    units.insert(symbol->unit);
            internal = units.size() > 1;
        }
        if (!internal)
            continue;
        item.totalBytes = total;
        item.wastedBytes = total > largest ? total - largest : 0;
        report.duplicateStaticWastedBytes = saturatingAdd(report.duplicateStaticWastedBytes, item.wastedBytes);
        report.duplicateStatics.push_back(std::move(item));
    }
    auto descendingBytes = [](const auto& left, const auto& right)
    {
        if (left.bytes != right.bytes)
            return left.bytes > right.bytes;
        return left.name < right.name;
    };
    std::sort(report.units.begin(), report.units.end(), descendingBytes);
    std::sort(report.templates.begin(), report.templates.end(), [](const BloatTemplate& left, const BloatTemplate& right)
    {
        if (left.bytes != right.bytes)
            return left.bytes > right.bytes;
        return left.family < right.family;
    });
    std::sort(report.symbols.begin(), report.symbols.end(), [](const BloatSymbol& left, const BloatSymbol& right)
    {
        if (left.size != right.size)
            return left.size > right.size;
        return left.name < right.name;
    });
    std::sort(report.duplicateStatics.begin(), report.duplicateStatics.end(), [](const BloatDuplicate& left,
                                                                                const BloatDuplicate& right)
    {
        if (left.wastedBytes != right.wastedBytes)
            return left.wastedBytes > right.wastedBytes;
        return left.name < right.name;
    });
    std::sort(report.startupInitializers.begin(), report.startupInitializers.end(),
              [](const BloatSymbol& left, const BloatSymbol& right)
    {
        if (left.size != right.size)
            return left.size > right.size;
        return left.name < right.name;
    });
}

struct ElfRawSection
{
    std::string name;
    std::uint64_t flags = 0;
    std::uint64_t address = 0;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
    std::uint64_t alignment = 0;
    std::uint64_t entrySize = 0;
    std::uint32_t type = 0;
    std::uint32_t link = 0;
};

std::expected<BloatReport, std::string> analyzeElf(std::string_view bytes, std::string path)
{
    if (bytes.size() < 64 || bytes.substr(0, 4) != "\x7f""ELF")
        return std::unexpected("invalid ELF header: " + path);
    if (static_cast<unsigned char>(bytes[4]) != 2 || static_cast<unsigned char>(bytes[5]) != 1 ||
        static_cast<unsigned char>(bytes[6]) != 1)
        return std::unexpected("unsupported ELF (expected ELF64 little-endian): " + path);
    auto machine = readLe<std::uint16_t>(bytes, 18, "ELF machine");
    auto sectionOffset = readLe<std::uint64_t>(bytes, 40, "ELF section table");
    auto sectionEntrySize = readLe<std::uint16_t>(bytes, 58, "ELF section entry size");
    auto sectionCount = readLe<std::uint16_t>(bytes, 60, "ELF section count");
    auto stringIndex = readLe<std::uint16_t>(bytes, 62, "ELF section string index");
    if (!machine || !sectionOffset || !sectionEntrySize || !sectionCount || !stringIndex)
        return std::unexpected(machine ? sectionOffset ? sectionEntrySize ? sectionCount ? stringIndex.error()
                                                                                       : sectionCount.error()
                                                                       : sectionEntrySize.error()
                                                       : sectionOffset.error()
                                       : machine.error());
    if (*sectionEntrySize < 64)
        return std::unexpected("ELF section entry size is too small: " + path);
    if (*stringIndex >= *sectionCount || *sectionCount == 0)
        return std::unexpected("invalid ELF section name table index: " + path);
    if (!rangeWithin(*sectionOffset, static_cast<std::uint64_t>(*sectionEntrySize) * *sectionCount, bytes.size()))
        return std::unexpected("ELF section table is past end of file: " + path);

    std::vector<ElfRawSection> rawSections;
    rawSections.reserve(*sectionCount);
    for (std::uint16_t index = 0; index < *sectionCount; ++index)
    {
        const std::size_t entry = static_cast<std::size_t>(*sectionOffset) +
                                  static_cast<std::size_t>(*sectionEntrySize) * index;
        auto name = readLe<std::uint32_t>(bytes, entry, "ELF section name");
        auto type = readLe<std::uint32_t>(bytes, entry + 4, "ELF section type");
        auto flags = readLe<std::uint64_t>(bytes, entry + 8, "ELF section flags");
        auto address = readLe<std::uint64_t>(bytes, entry + 16, "ELF section address");
        auto offset = readLe<std::uint64_t>(bytes, entry + 24, "ELF section offset");
        auto size = readLe<std::uint64_t>(bytes, entry + 32, "ELF section size");
        auto link = readLe<std::uint32_t>(bytes, entry + 40, "ELF section link");
        auto alignment = readLe<std::uint64_t>(bytes, entry + 48, "ELF section alignment");
        auto entrySize = readLe<std::uint64_t>(bytes, entry + 56, "ELF section entry size");
        if (!name || !type || !flags || !address || !offset || !size || !link || !alignment || !entrySize)
            return std::unexpected("truncated ELF section header: " + path);
        if (*type != elfShtNobits && !rangeWithin(*offset, *size, bytes.size()))
            return std::unexpected("ELF section data is past end of file: " + path);
        rawSections.push_back(ElfRawSection{ .name = {},
                                             .flags = *flags,
                                             .address = *address,
                                             .offset = *offset,
                                             .size = *size,
                                             .alignment = *alignment,
                                             .entrySize = *entrySize,
                                             .type = *type,
                                             .link = *link });
    }
    const ElfRawSection& names = rawSections[*stringIndex];
    if (names.type != elfShtStrtab || !rangeWithin(names.offset, names.size, bytes.size()))
        return std::unexpected("invalid ELF section name string table: " + path);
    const std::string_view sectionStrings = bytes.substr(static_cast<std::size_t>(names.offset),
                                                          static_cast<std::size_t>(names.size));
    for (std::uint16_t index = 0; index < *sectionCount; ++index)
    {
        const auto nameOffset = readLe<std::uint32_t>(bytes,
            static_cast<std::size_t>(*sectionOffset) + static_cast<std::size_t>(*sectionEntrySize) * index,
            "ELF section name");
        if (!nameOffset)
            return std::unexpected(nameOffset.error());
        auto text = readCString(sectionStrings, *nameOffset, "ELF section name");
        if (!text)
            return std::unexpected(text.error() + ": " + path);
        rawSections[index].name = std::move(*text);
    }

    BloatReport report;
    report.path = slashes(std::move(path));
    report.format = "elf";
    report.machine = *machine == 62 ? "x86-64" : *machine == 183 ? "aarch64" : "unknown";
    report.fileBytes = bytes.size();
    report.sections.reserve(rawSections.size());
    for (const ElfRawSection& section : rawSections)
    {
        if (section.name.empty())
            continue;
        std::string kind;
        if ((section.flags & elfShfExecInstr) != 0)
            kind = "code";
        else if (section.type == elfShtNobits)
            kind = "bss";
        else if ((section.flags & elfShfWrite) != 0)
            kind = "data";
        else if ((section.flags & elfShfAlloc) != 0)
            kind = "rodata";
        else
            kind = "other";
        report.sections.push_back(BloatSection{
            section.name, section.address, section.size, section.type == elfShtNobits ? 0 : section.size, std::move(kind) });
    }

    const ElfRawSection* symbolTable = nullptr;
    for (const ElfRawSection& section : rawSections)
    {
        if (section.type == elfShtSymtab && section.name == ".symtab")
        {
            symbolTable = &section;
            break;
        }
    }
    if (symbolTable != nullptr)
        report.symbolsSource = "symtab";
    else
    {
        for (const ElfRawSection& section : rawSections)
        {
            if (section.type == elfShtDynsym && section.name == ".dynsym")
            {
                symbolTable = &section;
                report.symbolsSource = "dynsym";
                break;
            }
        }
    }
    if (symbolTable != nullptr)
    {
        if (symbolTable->link >= rawSections.size() || rawSections[symbolTable->link].type != elfShtStrtab)
            return std::unexpected("ELF symbol table has an invalid string table link: " + report.path);
        if (symbolTable->entrySize < 24 || symbolTable->size % symbolTable->entrySize != 0)
            return std::unexpected("ELF symbol table has invalid entry size: " + report.path);
        const ElfRawSection& strings = rawSections[symbolTable->link];
        const std::string_view symbolStrings = bytes.substr(static_cast<std::size_t>(strings.offset),
                                                             static_cast<std::size_t>(strings.size));
        std::string currentUnit;
        const std::uint64_t count = symbolTable->size / symbolTable->entrySize;
        for (std::uint64_t symbolIndex = 0; symbolIndex < count; ++symbolIndex)
        {
            const std::size_t entry = static_cast<std::size_t>(symbolTable->offset +
                symbolIndex * symbolTable->entrySize);
            auto nameOffset = readLe<std::uint32_t>(bytes, entry, "ELF symbol name");
            auto info = readLe<std::uint8_t>(bytes, entry + 4, "ELF symbol info");
            auto other = readLe<std::uint8_t>(bytes, entry + 5, "ELF symbol visibility");
            auto sectionIndex = readLe<std::uint16_t>(bytes, entry + 6, "ELF symbol section");
            auto value = readLe<std::uint64_t>(bytes, entry + 8, "ELF symbol value");
            auto size = readLe<std::uint64_t>(bytes, entry + 16, "ELF symbol size");
            if (!nameOffset || !info || !other || !sectionIndex || !value || !size)
                return std::unexpected("truncated ELF symbol table: " + report.path);
            auto rawName = readCString(symbolStrings, *nameOffset, "ELF symbol name");
            if (!rawName)
                return std::unexpected(rawName.error() + ": " + report.path);
            const std::uint8_t binding = static_cast<std::uint8_t>(static_cast<unsigned>(*info) >> 4u);
            const std::uint8_t type = static_cast<std::uint8_t>(static_cast<unsigned>(*info) & 0xfu);
            if (type == elfSttFile)
            {
                currentUnit = *rawName;
                continue;
            }
            if (type != elfSttFunc && type != elfSttObject)
                continue;
            if (*sectionIndex == 0)
                continue;
            BloatSymbol symbol;
            symbol.rawName = std::move(*rawName);
            symbol.name = demangleName(symbol.rawName);
            symbol.address = *value;
            symbol.size = *size;
            symbol.kind = type == elfSttFunc ? "function" : "data";
            symbol.tag = type == elfSttFunc ? "function" : "data";
            symbol.binding = binding == elfStbLocal ? "local" :
                             binding == elfStbWeak ? "weak" : "global";
            symbol.local = binding == elfStbLocal;
            symbol.unit = binding == elfStbLocal ? currentUnit : std::string();
            symbol.data = type == elfSttObject;
            if (*sectionIndex != 0 && *sectionIndex < rawSections.size())
                symbol.section = rawSections[*sectionIndex].name;
            if (binding == elfStbGlobal || binding == elfStbWeak)
                symbol.flags = 1;
            report.symbols.push_back(std::move(symbol));
        }
    }
    finalizeReport(report);
    return report;
}

struct PeHeaderSection
{
    BloatSection publicFields;
    std::uint32_t pointerToRawData = 0;
    std::uint32_t characteristics = 0;
};

const PeHeaderSection* peSectionForRva(std::span<const PeHeaderSection> sections, std::uint64_t rva)
{
    for (const PeHeaderSection& section : sections)
    {
        const std::uint64_t span = std::max<std::uint64_t>(section.publicFields.virtualSize,
                                                            section.publicFields.fileBytes);
        if (rva >= section.publicFields.virtualAddress &&
            rva - section.publicFields.virtualAddress < span)
            return &section;
    }
    return nullptr;
}

std::expected<std::size_t, std::string> resolvePeRva(std::span<const PeHeaderSection> sections,
                                                      std::uint64_t rva, std::uint64_t length)
{
    const PeHeaderSection* section = peSectionForRva(sections, rva);
    if (section == nullptr)
        return std::unexpected("RVA is in no PE section");
    const std::uint64_t within = rva - section->publicFields.virtualAddress;
    if (within > section->publicFields.fileBytes || length > section->publicFields.fileBytes - within)
        return std::unexpected("RVA is not in file-backed PE data");
    return static_cast<std::size_t>(section->pointerToRawData + within);
}

std::expected<BloatReport, std::string> analyzePe(std::string_view bytes, std::string path,
                                                    std::string pdbOverride)
{
    if (bytes.size() < 64 || bytes[0] != 'M' || bytes[1] != 'Z')
        return std::unexpected("invalid PE DOS header: " + path);
    auto peHeader32 = readLe<std::int32_t>(bytes, 60, "PE header offset");
    if (!peHeader32)
        return std::unexpected(peHeader32.error() + ": " + path);
    if (*peHeader32 < 64)
        return std::unexpected("invalid PE header offset: " + path);
    const std::size_t peOffset = static_cast<std::size_t>(*peHeader32);
    if (peOffset > bytes.size() || bytes.size() - peOffset < 24 ||
        bytes.substr(peOffset, 4) != std::string_view("PE\0\0", 4))
        return std::unexpected("invalid PE signature: " + path);
    const std::size_t coff = peOffset + 4;
    auto machine = readLe<std::uint16_t>(bytes, coff, "PE machine");
    auto sectionCount = readLe<std::uint16_t>(bytes, coff + 2, "PE section count");
    auto symbolTableOffset = readLe<std::uint32_t>(bytes, coff + 8, "PE symbol table offset");
    auto symbolCount = readLe<std::uint32_t>(bytes, coff + 12, "PE symbol count");
    auto optionalSize = readLe<std::uint16_t>(bytes, coff + 16, "PE optional header size");
    if (!machine || !sectionCount || !symbolTableOffset || !symbolCount || !optionalSize)
        return std::unexpected("truncated PE COFF header: " + path);
    if (*optionalSize < 112)
        return std::unexpected("PE optional header is too small: " + path);
    const std::size_t optional = coff + 20;
    if (*optionalSize > bytes.size() - optional)
        return std::unexpected("PE optional header is past end of file: " + path);
    auto optionalMagic = readLe<std::uint16_t>(bytes, optional, "PE optional magic");
    auto imageBase = readLe<std::uint64_t>(bytes, optional + 24, "PE image base");
    auto imageSize = readLe<std::uint32_t>(bytes, optional + 56, "PE image size");
    auto directoryCount = readLe<std::uint32_t>(bytes, optional + 108, "PE data directory count");
    if (!optionalMagic || !imageBase || !imageSize || !directoryCount)
        return std::unexpected("truncated PE optional header: " + path);
    if (*optionalMagic != 0x20b)
        return std::unexpected("unsupported PE (expected PE32+): " + path);
    if (*directoryCount > (static_cast<std::size_t>(*optionalSize) - 112) / 8)
        return std::unexpected("PE data directory count exceeds optional header: " + path);
    if (*machine != 0x8664 && *machine != 0xaa64)
        return std::unexpected("unsupported PE machine: " + path);

    const std::size_t sectionTable = optional + *optionalSize;
    const std::uint64_t sectionTableBytes = static_cast<std::uint64_t>(*sectionCount) * 40;
    if (!rangeWithin(sectionTable, sectionTableBytes, bytes.size()))
        return std::unexpected("PE section table is past end of file: " + path);

    std::vector<PeHeaderSection> rawSections;
    rawSections.reserve(*sectionCount);
    for (std::uint16_t index = 0; index < *sectionCount; ++index)
    {
        const std::size_t entry = sectionTable + static_cast<std::size_t>(index) * 40;
        auto virtualSize = readLe<std::uint32_t>(bytes, entry + 8, "PE section virtual size");
        auto virtualAddress = readLe<std::uint32_t>(bytes, entry + 12, "PE section virtual address");
        auto rawSize = readLe<std::uint32_t>(bytes, entry + 16, "PE section raw size");
        auto rawOffset = readLe<std::uint32_t>(bytes, entry + 20, "PE section raw offset");
        auto characteristics = readLe<std::uint32_t>(bytes, entry + 36, "PE section characteristics");
        if (!virtualSize || !virtualAddress || !rawSize || !rawOffset || !characteristics)
            return std::unexpected("truncated PE section header: " + path);
        if (*rawSize != 0 && !rangeWithin(*rawOffset, *rawSize, bytes.size()))
            return std::unexpected("PE section data is past end of file: " + path);
        std::string sectionName;
        const std::string_view rawName = bytes.substr(entry, 8);
        const std::size_t nul = rawName.find('\0');
        sectionName = std::string(rawName.substr(0, nul == std::string_view::npos ? rawName.size() : nul));
        if (sectionName.starts_with('/') && *symbolTableOffset != 0)
        {
            std::uint64_t parsedOffset = 0;
            const std::string_view digits = std::string_view(sectionName).substr(1);
            auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), parsedOffset);
            const std::uint64_t stringTableOffset = static_cast<std::uint64_t>(*symbolTableOffset) +
                                                    static_cast<std::uint64_t>(*symbolCount) * 18;
            if (error == std::errc() && end == digits.data() + digits.size())
            {
                const std::uint64_t absolute = stringTableOffset + parsedOffset;
                if (rangeWithin(absolute, 1, bytes.size()))
                {
                    auto longName = readCString(bytes, static_cast<std::size_t>(absolute), "PE section long name");
                    if (!longName)
                        return std::unexpected(longName.error() + ": " + path);
                    sectionName = std::move(*longName);
                }
            }
        }
        std::string kind;
        if ((*characteristics & peMemExecute) != 0 || (*characteristics & peCode) != 0)
            kind = "code";
        else if ((*characteristics & peUninitializedData) != 0 && *rawSize == 0)
            kind = "bss";
        else if ((*characteristics & peMemWrite) != 0)
            kind = "data";
        else if ((*characteristics & peInitializedData) != 0)
            kind = "rodata";
        else
            kind = "other";
        rawSections.push_back(PeHeaderSection{
            BloatSection{std::move(sectionName), *virtualAddress, *virtualSize, *rawSize, std::move(kind)},
            *rawOffset, *characteristics });
    }

    BloatReport report;
    report.path = slashes(std::move(path));
    report.format = "pe";
    report.machine = *machine == 0x8664 ? "x86-64" : "aarch64";
    report.fileBytes = bytes.size();
    for (const PeHeaderSection& section : rawSections)
        report.sections.push_back(section.publicFields);

    std::string discoveredPdb;
    if (*directoryCount > 0)
    {
        const std::size_t directory = optional + 112;
        auto exportRva = readLe<std::uint32_t>(bytes, directory, "PE export directory");
        auto exportSize = readLe<std::uint32_t>(bytes, directory + 4, "PE export directory size");
        if (!exportRva || !exportSize)
            return std::unexpected("truncated PE export directory: " + report.path);
        if (*exportRva != 0 && *exportSize != 0)
        {
            auto offset = resolvePeRva(rawSections, *exportRva, std::min<std::uint32_t>(*exportSize, 40));
            if (offset)
            {
                auto addressOfFunctions = readLe<std::uint32_t>(bytes, *offset + 28, "PE export functions");
                auto numberOfFunctions = readLe<std::uint32_t>(bytes, *offset + 20, "PE export function count");
                auto numberOfNames = readLe<std::uint32_t>(bytes, *offset + 24, "PE export name count");
                auto addressOfNames = readLe<std::uint32_t>(bytes, *offset + 32, "PE export names");
                auto addressOfOrdinals = readLe<std::uint32_t>(bytes, *offset + 36, "PE export ordinals");
                if (numberOfFunctions && numberOfNames && addressOfNames && addressOfFunctions && addressOfOrdinals)
                {
                    auto namesOffset = resolvePeRva(rawSections, *addressOfNames, static_cast<std::uint64_t>(*numberOfNames) * 4);
                    auto ordinalsOffset = resolvePeRva(rawSections, *addressOfOrdinals,
                                                       static_cast<std::uint64_t>(*numberOfNames) * 2);
                    if (namesOffset && ordinalsOffset && *numberOfNames <= 2000000)
                    {
                        for (std::uint32_t index = 0; index < *numberOfNames; ++index)
                        {
                            auto nameRva = readLe<std::uint32_t>(bytes, *namesOffset + static_cast<std::size_t>(index) * 4,
                                                                 "PE export name RVA");
                            auto ordinal = readLe<std::uint16_t>(bytes, *ordinalsOffset +
                                                                  static_cast<std::size_t>(index) * 2,
                                                                  "PE export ordinal");
                            if (!nameRva || !ordinal || *ordinal >= *numberOfFunctions)
                                break;
                            auto nameOffset = resolvePeRva(rawSections, *nameRva, 1);
                            if (!nameOffset)
                                continue;
                            auto name = readCString(bytes, *nameOffset, "PE export name");
                            if (!name)
                                continue;
                            BloatSymbol symbol;
                            symbol.rawName = *name;
                            symbol.name = std::move(*name);
                            auto functionOffset = resolvePeRva(rawSections,
                                *addressOfFunctions + static_cast<std::uint64_t>(*ordinal) * 4, 4);
                            if (functionOffset)
                            {
                                auto functionRva = readLe<std::uint32_t>(bytes, *functionOffset, "PE export function");
                                if (functionRva)
                                {
                                    symbol.address = *functionRva;
                                    if (const BloatSection* section = sectionForAddress(report, symbol.address))
                                        symbol.section = section->name;
                                }
                            }
                            symbol.kind = "function";
                            symbol.tag = "export";
                            symbol.binding = "global";
                            symbol.flags = 2;
                            report.symbols.push_back(std::move(symbol));
                        }
                        std::sort(report.symbols.begin(), report.symbols.end(),
                            [](const BloatSymbol& left, const BloatSymbol& right)
                        {
                            return left.address < right.address;
                        });
                        for (std::size_t index = 0; index < report.symbols.size(); ++index)
                        {
                            if (report.symbols[index].size != 0)
                                continue;
                            const BloatSection* section = sectionForAddress(report, report.symbols[index].address);
                            std::uint64_t end = section == nullptr ? report.symbols[index].address :
                                section->virtualAddress + std::max(section->virtualSize, section->fileBytes);
                            if (index + 1 < report.symbols.size() &&
                                report.symbols[index + 1].address > report.symbols[index].address)
                                end = std::min(end, report.symbols[index + 1].address);
                            if (end > report.symbols[index].address)
                                report.symbols[index].size = end - report.symbols[index].address;
                        }
                    }
                }
            }
        }
    }
    if (*directoryCount > 6)
    {
        const std::size_t directory = optional + 112u + 48u;
        auto debugRva = readLe<std::uint32_t>(bytes, directory, "PE debug directory");
        auto debugSize = readLe<std::uint32_t>(bytes, directory + 4, "PE debug directory size");
        if (debugRva && debugSize && *debugRva != 0 && *debugSize >= 28)
        {
            auto debugOffset = resolvePeRva(rawSections, *debugRva, *debugSize);
            if (debugOffset)
            {
                for (std::size_t entry = 0; entry + 28 <= *debugSize; entry += 28)
                {
                    auto type = readLe<std::uint32_t>(bytes, *debugOffset + entry + 12, "PE debug type");
                    auto dataSize = readLe<std::uint32_t>(bytes, *debugOffset + entry + 16, "PE debug data size");
                    auto dataOffset = readLe<std::uint32_t>(bytes, *debugOffset + entry + 24, "PE debug data offset");
                    if (type && dataSize && dataOffset && *type == 2 && *dataSize >= 25 &&
                        rangeWithin(*dataOffset, *dataSize, bytes.size()) &&
                        bytes.substr(*dataOffset, 4) == "RSDS")
                    {
                        constexpr char hex[] = "0123456789abcdef";
                        report.pdbGuid.clear();
                        for (std::size_t byte = 0; byte < 16; ++byte)
                        {
                            const unsigned value = static_cast<unsigned char>(bytes[*dataOffset + 4 + byte]);
                            report.pdbGuid.push_back(hex[value >> 4u]);
                            report.pdbGuid.push_back(hex[value & 15u]);
                        }
                        auto age = readLe<std::uint32_t>(bytes, static_cast<std::size_t>(*dataOffset) + 20,
                                                         "PE PDB age");
                        if (age)
                            report.pdbAge = *age;
                        auto pdbText = readCString(bytes, static_cast<std::size_t>(*dataOffset) + 24, "PE PDB path");
                        if (pdbText)
                            discoveredPdb = std::move(*pdbText);
                        break;
                    }
                }
            }
        }
    }

    std::string candidate = std::move(pdbOverride);
    if (candidate.empty() && !discoveredPdb.empty())
    {
        std::filesystem::path embedded = pathFromUtf8(discoveredPdb);
        std::error_code embeddedError;
        if (std::filesystem::is_regular_file(embedded, embeddedError) && !embeddedError)
            candidate = discoveredPdb;
    }
    if (candidate.empty())
    {
        std::filesystem::path adjacent = pathFromUtf8(report.path);
        adjacent.replace_extension(".pdb");
        std::error_code ec;
        if (std::filesystem::is_regular_file(adjacent, ec) && !ec)
            candidate = pathToUtf8(adjacent);
        else if (!discoveredPdb.empty())
        {
            std::filesystem::path relative = pathFromUtf8(discoveredPdb).filename();
            adjacent = pathFromUtf8(report.path).parent_path() / relative;
            if (std::filesystem::is_regular_file(adjacent, ec) && !ec)
                candidate = pathToUtf8(adjacent);
        }
    }

#ifdef _WIN32
    if (!candidate.empty())
    {
        std::mutex& dbghelpMutex = forgeDbgHelpMutex();
        std::lock_guard<std::mutex> lock(dbghelpMutex);
        const HANDLE process = static_cast<HANDLE>(&dbghelpMutex);
        struct SymbolContext
        {
            HANDLE process = nullptr;
            DWORD64 base = 0;
            BloatReport* report = nullptr;
            std::vector<BloatSymbol> symbols;
            std::map<std::uint64_t, std::string> lineCache;
        };
        struct PdbCleanup
        {
            HANDLE process;
            bool initialized;
            ~PdbCleanup()
            {
                if (initialized)
                    SymCleanup(process);
            }
        };
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                      SYMOPT_IGNORE_NT_SYMPATH | SYMOPT_DISABLE_SYMSRV_AUTODETECT |
                      SYMOPT_NO_IMAGE_SEARCH | SYMOPT_LOAD_LINES);
        SymbolContext context{ process, 0x100000000ULL, &report, {}, {} };
        PdbCleanup cleanup{ process, SymInitializeW(process,
            pathFromUtf8(candidate).parent_path().wstring().c_str(), FALSE) != FALSE };
        if (cleanup.initialized &&
            SymLoadModuleExW(process, nullptr, utf8ToUtf16(candidate).c_str(), nullptr, context.base,
                             *imageSize, nullptr, 0) != 0)
        {
            auto callback = [](PSYMBOL_INFOW info, ULONG, PVOID userData) -> BOOL
            {
                SymbolContext* ctx = static_cast<SymbolContext*>(userData);
                if (info->Address < ctx->base)
                    return TRUE;
                std::wstring_view wideName(info->Name, info->NameLen);
                while (!wideName.empty() && wideName.back() == L'\0')
                    wideName.remove_suffix(1);
                BloatSymbol symbol;
                symbol.rawName = utf16ToUtf8(wideName);
                symbol.name = symbol.rawName;
                symbol.address = static_cast<std::uint64_t>(info->Address - ctx->base);
                symbol.size = info->Size;
                symbol.flags = info->Flags;
                symbol.local = (info->Flags & SYMFLAG_LOCAL) != 0;
                switch (info->Tag)
                {
                case 5: // SymTagFunction
                    symbol.kind = "function";
                    symbol.tag = "function";
                    break;
                case 7: // SymTagData
                    symbol.kind = "data";
                    symbol.tag = "data";
                    symbol.data = true;
                    break;
                case 10: // SymTagPublicSymbol
                    symbol.kind = "function";
                    symbol.tag = "public";
                    break;
                default:
                    symbol.tag = "symbol";
                    symbol.kind = "other";
                    break;
                }
                if (const BloatSection* section = sectionForAddress(*ctx->report, symbol.address))
                {
                    symbol.section = section->name;
                    if (info->Tag == 10 && section->kind != "code")
                    {
                        symbol.kind = "data";
                        symbol.data = true;
                    }
                    // File-scope data usually has no SYMFLAG_LOCAL; that flag marks lexical locals.
                    constexpr DWORD dataIsFileStatic = 5; // CodeView DataKind
                    constexpr DWORD symTagCompiland = 2;
                    DWORD dataKind = 0;
                    if (info->Tag == 7 && (section->kind == "data" || section->kind == "rodata" ||
                                           section->kind == "bss") &&
                        symbol.size != 0 && symbol.address - section->virtualAddress < section->virtualSize &&
                        symbol.size <= section->virtualSize - (symbol.address - section->virtualAddress) &&
                        SymGetTypeInfo(ctx->process, ctx->base, info->Index, TI_GET_DATAKIND, &dataKind) &&
                        dataKind == dataIsFileStatic)
                    {
                        DWORD parent = 0, parentTag = 0;
                        if (SymGetTypeInfo(ctx->process, ctx->base, info->Index, TI_GET_LEXICALPARENT, &parent) &&
                            SymGetTypeInfo(ctx->process, ctx->base, parent, TI_GET_SYMTAG, &parentTag))
                        {
                            symbol.pdbFileStatic = parentTag == symTagCompiland;
                            if (symbol.pdbFileStatic)
                                symbol.pdbCompiland = parent;
                        }
                        else
                            symbol.pdbFileStatic = true;
                        symbol.local = symbol.local || symbol.pdbFileStatic;
                    }
                }
                symbol.binding = symbol.local ? "local" : "global";
                if (symbol.kind == "function")
                {
                    auto cached = ctx->lineCache.find(info->Address);
                    if (cached != ctx->lineCache.end())
                        symbol.unit = cached->second;
                    else
                    {
                        IMAGEHLP_LINEW64 line{};
                        line.SizeOfStruct = sizeof(line);
                        DWORD displacement = 0;
                        if (SymGetLineFromAddrW64(ctx->process, info->Address, &displacement, &line) &&
                            line.FileName != nullptr)
                            symbol.unit = slashes(utf16ToUtf8(line.FileName));
                        ctx->lineCache[info->Address] = symbol.unit;
                    }
                }
                ctx->symbols.push_back(std::move(symbol));
                return TRUE;
            };
            if (SymEnumSymbolsW(process, context.base, L"*", callback, &context))
            {
                std::vector<BloatSymbol> deduped;
                std::sort(context.symbols.begin(), context.symbols.end(),
                          [](const BloatSymbol& left, const BloatSymbol& right)
                {
                    if (left.address != right.address)
                        return left.address < right.address;
                    const bool leftPreferred = left.tag != "public";
                    const bool rightPreferred = right.tag != "public";
                    if (leftPreferred != rightPreferred)
                        return leftPreferred;
                    if (left.pdbFileStatic != right.pdbFileStatic)
                        return left.pdbFileStatic;
                    if (left.size != right.size)
                        return left.size > right.size;
                    return left.name < right.name;
                });
                for (const BloatSymbol& symbol : context.symbols)
                {
                    if (!deduped.empty() && deduped.back().address == symbol.address)
                    {
                        if (deduped.back().name == symbol.name)
                            continue;
                        if (symbol.tag == "public" && deduped.back().size > 0)
                            continue;
                    }
                    deduped.push_back(symbol);
                }
                for (std::size_t index = 0; index < deduped.size(); ++index)
                {
                    if (deduped[index].size != 0)
                        continue;
                    const BloatSection* section = sectionForAddress(report, deduped[index].address);
                    std::uint64_t end = section == nullptr ? deduped[index].address :
                        section->virtualAddress + std::max(section->virtualSize, section->fileBytes);
                    for (std::size_t next = index + 1; next < deduped.size(); ++next)
                    {
                        if (deduped[next].address > deduped[index].address)
                        {
                            end = std::min(end, deduped[next].address);
                            break;
                        }
                    }
                    if (end > deduped[index].address)
                        deduped[index].size = end - deduped[index].address;
                }
                report.symbols = std::move(deduped);
                report.symbolsSource = "pdb";
                report.pdbPath = slashes(candidate);
            }
        }
    }
#else
    (void)imageBase;
    (void)imageSize;
    (void)candidate;
#endif
    if (report.symbolsSource != "pdb")
        report.symbolsSource = "exports-only";
    finalizeReport(report);
    return report;
}

std::expected<BloatReport, std::string> analyzeBloatFile(std::string_view bytes, std::string path,
                                                           std::string pdbOverride)
{
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 'M' &&
        static_cast<unsigned char>(bytes[1]) == 'Z')
        return analyzePe(bytes, std::move(path), std::move(pdbOverride));
    if (bytes.size() >= 4 && bytes.substr(0, 4) == "\x7f""ELF")
        return analyzeElf(bytes, std::move(path));
    return std::unexpected("unsupported binary (expected PE32+ or ELF64): " + path);
}

std::expected<BloatReport, std::string> readBloatReport(std::string_view path, std::string_view pdbOverride)
{
    auto mapped = mapFile(path);
    if (!mapped)
        return std::unexpected(mapped.error());
    return analyzeBloatFile(mapped->bytes(), std::string(path), std::string(pdbOverride));
}

enum class BloatBy : std::uint8_t
{
    all,
    sections,
    units,
    templates,
    symbols,
    statics
};

struct BloatOptions
{
    std::string before;
    std::string after;
    std::string pdb;
    std::string pdbAfter;
    std::size_t top = 25;
    std::uint64_t minBytes = 1;
    BloatBy by = BloatBy::all;
    bool help = false;
    bool text = false;
    bool diff = false;
    bool diffBeforePositionals = true;
};

std::string bloatHelp()
{
    return "usage: forge bloat <binary> [--diff <after>] [--pdb <path>] [--pdb-after <path>]\n"
           "                   [--top <N>] [--min-bytes <N>]\n"
           "                   [--by <all|sections|units|templates|symbols|statics>]\n"
           "                   [--text]\n"
           "\n"
           "Analyze PE32+ (+PDB) and little-endian ELF64 binary sizes and optional\n"
           "differences.\n"
           "\n"
           "  --diff <after>        Compare two binaries (also: <before> --diff <after>).\n"
           "  --pdb <path>          Override the PDB used for the before input on Windows.\n"
           "  --pdb-after <path>    Override the PDB used for the after input on Windows.\n"
           "  --top <N>             Maximum rows per category (default: 25).\n"
           "  --min-bytes <N>       Minimum item bytes, or absolute delta (default: 1).\n"
           "  --by <mode>           Limit output category (default: all).\n"
           "  --text                Print aligned human-readable tables instead of JSON.\n"
           "  -h, --help            Show this help.\n";
}

std::expected<BloatOptions, std::string> parseBloatArgs(std::span<const std::string_view> args)
{
    BloatOptions options;
    bool sawDiff = false;
    std::string diffOperand;
    std::vector<std::string> positionals;
    for (std::size_t index = 0; index < args.size(); ++index)
    {
        const std::string_view arg = args[index];
        if (arg == "-h" || arg == "--help")
        {
            options.help = true;
            return options;
        }
        auto valueFor = [&](std::string_view flag) -> std::expected<std::string_view, std::string>
        {
            if (index + 1 >= args.size() || args[index + 1].empty())
                return std::unexpected(std::string(flag) + " requires a value");
            return args[++index];
        };
        if (arg == "--diff")
        {
            if (sawDiff)
                return std::unexpected("--diff may only be specified once");
            auto value = valueFor("--diff");
            if (!value)
                return std::unexpected(value.error());
            options.diffBeforePositionals = positionals.empty();
            diffOperand = std::string(*value);
            sawDiff = true;
        }
        else if (arg == "--pdb")
        {
            auto value = valueFor("--pdb");
            if (!value)
                return std::unexpected(value.error());
            options.pdb = std::string(*value);
        }
        else if (arg == "--pdb-after")
        {
            auto value = valueFor("--pdb-after");
            if (!value)
                return std::unexpected(value.error());
            options.pdbAfter = std::string(*value);
        }
        else if (arg == "--top")
        {
            auto value = valueFor("--top");
            if (!value)
                return std::unexpected(value.error());
            auto number = parseUnsignedInt64(*value);
            if (!number || *number == 0 || *number > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
                return std::unexpected("--top requires an integer >= 1, got '" + std::string(*value) + "'");
            options.top = static_cast<std::size_t>(*number);
        }
        else if (arg == "--min-bytes")
        {
            auto value = valueFor("--min-bytes");
            if (!value)
                return std::unexpected(value.error());
            auto number = parseUnsignedInt64(*value);
            if (!number)
                return std::unexpected("--min-bytes requires a non-negative integer, got '" +
                                       std::string(*value) + "'");
            options.minBytes = *number;
        }
        else if (arg == "--by")
        {
            auto value = valueFor("--by");
            if (!value)
                return std::unexpected(value.error());
            if (*value == "all")
                options.by = BloatBy::all;
            else if (*value == "sections")
                options.by = BloatBy::sections;
            else if (*value == "units")
                options.by = BloatBy::units;
            else if (*value == "templates")
                options.by = BloatBy::templates;
            else if (*value == "symbols")
                options.by = BloatBy::symbols;
            else if (*value == "statics")
                options.by = BloatBy::statics;
            else
                return std::unexpected("unknown --by mode '" + std::string(*value) + "'");
        }
        else if (arg == "--text")
            options.text = true;
        else if (arg.starts_with('-'))
            return std::unexpected("unknown option '" + std::string(arg) + "'");
        else
            positionals.emplace_back(arg);
    }
    if (!sawDiff)
    {
        if (positionals.size() != 1)
            return std::unexpected("expected exactly one binary path");
        options.before = std::move(positionals[0]);
        return options;
    }
    options.diff = true;
    if (options.diffBeforePositionals)
    {
        if (positionals.size() != 1)
            return std::unexpected("--diff requires exactly two binary paths");
        options.before = std::move(diffOperand);
        options.after = std::move(positionals[0]);
    }
    else
    {
        if (positionals.size() != 1)
            return std::unexpected("--diff requires exactly two binary paths");
        options.before = std::move(positionals[0]);
        options.after = std::move(diffOperand);
    }
    return options;
}

bool bloatIncludes(BloatBy mode, BloatBy item)
{
    return mode == BloatBy::all || mode == item;
}

void jsonIntegerToken(JsonWriter& json, std::string digits)
{
    digits.insert(digits.begin(), '\0');
    digits.insert(1, "bloat-number:");
    json.string(digits);
}

void jsonNumber(JsonWriter& json, std::int64_t value)
{
    jsonIntegerToken(json, std::to_string(value));
}

void jsonNumber(JsonWriter& json, std::uint64_t value)
{
    jsonIntegerToken(json, std::to_string(value));
}

std::string finishBloatJson(std::string_view encoded)
{
    constexpr std::string_view prefix = "\"\\u0000bloat-number:";
    std::string result(encoded);
    for (std::size_t marker = result.find(prefix); marker != std::string::npos; marker = result.find(prefix, marker))
    {
        const std::size_t number = marker + prefix.size();
        const std::size_t end = result.find('"', number);
        if (end == std::string::npos)
            break;
        const std::string digits = result.substr(number, end - number);
        result.replace(marker, end - marker + 1, digits);
        marker += digits.size();
    }
    return result;
}

void jsonStringArray(JsonWriter& json, const std::vector<std::string>& values)
{
    json.beginArray();
    for (const std::string& value : values)
        json.string(value);
    json.endArray();
}

std::string singleJson(const BloatReport& report, const BloatOptions& options)
{
    JsonWriter json;
    json.beginObject();
    json.key("path").string(report.path);
    json.key("format").string(report.format);
    json.key("machine").string(report.machine);
    jsonNumber(json.key("fileBytes"), report.fileBytes);
    jsonNumber(json.key("virtualBytes"), report.virtualBytes);
    json.key("symbolsSource").string(report.symbolsSource);
    json.key("pdbPath").string(report.pdbPath);
    json.key("summary").beginObject();
    jsonNumber(json.key("sectionCount"), report.sections.size());
    jsonNumber(json.key("symbolCount"), report.symbols.size());
    jsonNumber(json.key("attributedBytes"), report.attributedBytes);
    jsonNumber(json.key("unattributedBytes"), report.unattributedBytes);
    jsonNumber(json.key("templateFamilies"), report.templates.size());
    jsonNumber(json.key("templateBytes"), report.templateBytes);
    jsonNumber(json.key("duplicateStaticGroups"), report.duplicateStatics.size());
    jsonNumber(json.key("duplicateStaticWastedBytes"), report.duplicateStaticWastedBytes);
    jsonNumber(json.key("startupInitializerCount"), report.startupInitializers.size());
    jsonNumber(json.key("startupInitializerBytes"), report.startupInitializerBytes);
    json.endObject();

    json.key("sections").beginArray();
    if (bloatIncludes(options.by, BloatBy::sections))
    {
        std::size_t count = 0;
        for (const BloatSection& section : report.sections)
        {
            if (section.virtualSize < options.minBytes || count++ >= options.top)
                continue;
            json.beginObject();
            json.key("name").string(section.name);
            jsonNumber(json.key("virtualAddress"), section.virtualAddress);
            jsonNumber(json.key("virtualSize"), section.virtualSize);
            jsonNumber(json.key("fileBytes"), section.fileBytes);
            json.key("kind").string(section.kind);
            json.endObject();
        }
    }
    json.endArray();
    json.key("units").beginArray();
    if (bloatIncludes(options.by, BloatBy::units))
    {
        std::size_t count = 0;
        for (const BloatUnit& unit : report.units)
        {
            if (unit.bytes < options.minBytes || count++ >= options.top)
                continue;
            json.beginObject();
            json.key("name").string(unit.name);
            jsonNumber(json.key("bytes"), unit.bytes);
            jsonNumber(json.key("symbols"), unit.symbols);
            json.endObject();
        }
    }
    json.endArray();
    json.key("templates").beginArray();
    if (bloatIncludes(options.by, BloatBy::templates))
    {
        std::size_t count = 0;
        for (const BloatTemplate& item : report.templates)
        {
            if (item.bytes < options.minBytes || count++ >= options.top)
                continue;
            json.beginObject();
            json.key("family").string(item.family);
            jsonNumber(json.key("instantiations"), item.instantiations);
            jsonNumber(json.key("bytes"), item.bytes);
            json.key("largestSymbol").string(item.largestSymbol);
            jsonNumber(json.key("largestBytes"), item.largestBytes);
            json.endObject();
        }
    }
    json.endArray();
    json.key("symbols").beginArray();
    if (bloatIncludes(options.by, BloatBy::symbols))
    {
        std::size_t count = 0;
        for (const BloatSymbol& symbol : report.symbols)
        {
            if (symbol.size < options.minBytes || count++ >= options.top)
                continue;
            json.beginObject();
            json.key("name").string(symbol.name);
            jsonNumber(json.key("address"), symbol.address);
            jsonNumber(json.key("bytes"), symbol.size);
            json.key("kind").string(symbol.kind);
            json.key("tag").string(symbol.tag);
            jsonNumber(json.key("flags"), static_cast<std::uint64_t>(symbol.flags));
            json.key("section").string(symbol.section);
            json.key("unit").string(symbol.unit);
            json.key("binding").string(symbol.binding);
            json.endObject();
        }
    }
    json.endArray();
    json.key("duplicateStatics").beginArray();
    if (bloatIncludes(options.by, BloatBy::statics))
    {
        std::size_t count = 0;
        for (const BloatDuplicate& item : report.duplicateStatics)
        {
            if (item.wastedBytes < options.minBytes || count++ >= options.top)
                continue;
            json.beginObject();
            json.key("name").string(item.name);
            jsonNumber(json.key("copies"), item.copies);
            jsonNumber(json.key("totalBytes"), item.totalBytes);
            jsonNumber(json.key("wastedBytes"), item.wastedBytes);
            json.key("units");
            jsonStringArray(json, item.units);
            json.key("suggestion").string("consider C++17 inline constexpr or std::string_view");
            json.endObject();
        }
    }
    json.endArray();
    json.key("startupInitializers").beginArray();
    if (bloatIncludes(options.by, BloatBy::statics) || options.by == BloatBy::all)
    {
        std::size_t count = 0;
        for (const BloatSymbol& symbol : report.startupInitializers)
        {
            if (symbol.size < options.minBytes || count++ >= options.top)
                continue;
            json.beginObject();
            json.key("name").string(symbol.name);
            jsonNumber(json.key("bytes"), symbol.size);
            json.key("unit").string(symbol.unit);
            json.endObject();
        }
    }
    json.endArray();
    json.endObject();
    return finishBloatJson(json.text());
}

template <typename T, typename Key>
std::map<std::string, std::pair<const T*, const T*>> indexPairs(
    const std::vector<T>& before, const std::vector<T>& after, Key key)
{
    std::map<std::string, std::pair<const T*, const T*>> result;
    for (const T& item : before)
        result[std::string(key(item))].first = &item;
    for (const T& item : after)
        result[std::string(key(item))].second = &item;
    return result;
}

std::int64_t signedDelta(std::uint64_t after, std::uint64_t before)
{
    if (after >= before)
    {
        const std::uint64_t value = after - before;
        return value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ?
               std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>(value);
    }
    const std::uint64_t value = before - after;
    return value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ?
           std::numeric_limits<std::int64_t>::min() : -static_cast<std::int64_t>(value);
}

std::uint64_t absDelta(std::int64_t value)
{
    return value >= 0 ? static_cast<std::uint64_t>(value) :
           static_cast<std::uint64_t>(-(value + 1)) + 1;
}

struct DiffItem
{
    std::string name;
    std::uint64_t before = 0;
    std::uint64_t after = 0;
    std::int64_t delta = 0;
    std::size_t beforeCount = 0;
    std::size_t afterCount = 0;
    std::string largestSymbol;
    std::string kind;
};

std::vector<DiffItem> sectionDiff(const BloatReport& before, const BloatReport& after)
{
    auto pairs = indexPairs(before.sections, after.sections,
                            [](const BloatSection& item) { return std::string_view(item.name); });
    std::vector<DiffItem> result;
    for (const auto& [name, pair] : pairs)
    {
        const std::uint64_t oldSize = pair.first == nullptr ? 0 : pair.first->virtualSize;
        const std::uint64_t newSize = pair.second == nullptr ? 0 : pair.second->virtualSize;
        result.push_back(DiffItem{ name, oldSize, newSize, signedDelta(newSize, oldSize), 0, 0, {},
            pair.first == nullptr ? "added" : pair.second == nullptr ? "removed" : "changed" });
    }
    std::sort(result.begin(), result.end(), [](const DiffItem& left, const DiffItem& right)
    {
        if (absDelta(left.delta) != absDelta(right.delta))
            return absDelta(left.delta) > absDelta(right.delta);
        return left.name < right.name;
    });
    return result;
}

std::vector<DiffItem> unitDiff(const BloatReport& before, const BloatReport& after)
{
    auto pairs = indexPairs(before.units, after.units,
                            [](const BloatUnit& item) { return std::string_view(item.name); });
    std::vector<DiffItem> result;
    for (const auto& [name, pair] : pairs)
    {
        const std::uint64_t oldSize = pair.first == nullptr ? 0 : pair.first->bytes;
        const std::uint64_t newSize = pair.second == nullptr ? 0 : pair.second->bytes;
        result.push_back(DiffItem{ name, oldSize, newSize, signedDelta(newSize, oldSize), 0, 0, {}, {} });
    }
    std::sort(result.begin(), result.end(), [](const DiffItem& left, const DiffItem& right)
    {
        if (absDelta(left.delta) != absDelta(right.delta))
            return absDelta(left.delta) > absDelta(right.delta);
        return left.name < right.name;
    });
    return result;
}

std::vector<DiffItem> templateDiff(const BloatReport& before, const BloatReport& after)
{
    auto pairs = indexPairs(before.templates, after.templates,
                            [](const BloatTemplate& item) { return std::string_view(item.family); });
    std::vector<DiffItem> result;
    for (const auto& [name, pair] : pairs)
    {
        const std::uint64_t oldSize = pair.first == nullptr ? 0 : pair.first->bytes;
        const std::uint64_t newSize = pair.second == nullptr ? 0 : pair.second->bytes;
        result.push_back(DiffItem{ name, oldSize, newSize, signedDelta(newSize, oldSize),
            pair.first == nullptr ? 0 : pair.first->instantiations,
            pair.second == nullptr ? 0 : pair.second->instantiations,
            pair.second == nullptr ? (pair.first == nullptr ? "" : pair.first->largestSymbol) :
                                     pair.second->largestSymbol, {} });
    }
    std::sort(result.begin(), result.end(), [](const DiffItem& left, const DiffItem& right)
    {
        if (absDelta(left.delta) != absDelta(right.delta))
            return absDelta(left.delta) > absDelta(right.delta);
        return left.name < right.name;
    });
    return result;
}

std::vector<DiffItem> symbolDiff(const BloatReport& before, const BloatReport& after)
{
    std::map<std::string, std::uint64_t> oldValues;
    std::map<std::string, std::uint64_t> newValues;
    for (const BloatSymbol& symbol : before.symbols)
        oldValues[symbol.name] = saturatingAdd(oldValues[symbol.name], symbol.size);
    for (const BloatSymbol& symbol : after.symbols)
        newValues[symbol.name] = saturatingAdd(newValues[symbol.name], symbol.size);
    std::vector<DiffItem> result;
    std::set<std::string> names;
    for (const auto& [name, value] : oldValues)
    {
        (void)value;
        names.insert(name);
    }
    for (const auto& [name, value] : newValues)
    {
        (void)value;
        names.insert(name);
    }
    for (const std::string& name : names)
    {
        const std::uint64_t oldSize = oldValues[name];
        const std::uint64_t newSize = newValues[name];
        result.push_back(DiffItem{ name, oldSize, newSize, signedDelta(newSize, oldSize), 0, 0, {}, {} });
    }
    std::sort(result.begin(), result.end(), [](const DiffItem& left, const DiffItem& right)
    {
        if (absDelta(left.delta) != absDelta(right.delta))
            return absDelta(left.delta) > absDelta(right.delta);
        return left.name < right.name;
    });
    return result;
}

std::vector<DiffItem> duplicateDiff(const BloatReport& before, const BloatReport& after)
{
    auto pairs = indexPairs(before.duplicateStatics, after.duplicateStatics,
                            [](const BloatDuplicate& item) { return std::string_view(item.name); });
    std::vector<DiffItem> result;
    for (const auto& [name, pair] : pairs)
    {
        const std::uint64_t oldSize = pair.first == nullptr ? 0 : pair.first->wastedBytes;
        const std::uint64_t newSize = pair.second == nullptr ? 0 : pair.second->wastedBytes;
        result.push_back(DiffItem{ name, oldSize, newSize, signedDelta(newSize, oldSize),
            pair.first == nullptr ? 0 : pair.first->copies,
            pair.second == nullptr ? 0 : pair.second->copies, {}, {} });
    }
    std::sort(result.begin(), result.end(), [](const DiffItem& left, const DiffItem& right)
    {
        if (absDelta(left.delta) != absDelta(right.delta))
            return absDelta(left.delta) > absDelta(right.delta);
        return left.name < right.name;
    });
    return result;
}

void writeDiffItems(JsonWriter& json, const std::vector<DiffItem>& items, const BloatOptions& options,
                    bool sections, bool templates, bool statics)
{
    json.beginArray();
    std::size_t count = 0;
    for (const DiffItem& item : items)
    {
        if (absDelta(item.delta) < options.minBytes)
            continue;
        if (count++ >= options.top)
            break;
        json.beginObject();
        json.key(templates ? "family" : "name").string(item.name);
        jsonNumber(json.key("beforeBytes"), item.before);
        jsonNumber(json.key("afterBytes"), item.after);
        jsonNumber(json.key("deltaBytes"), item.delta);
        if (sections)
            json.key("change").string(item.kind);
        if (templates)
        {
            jsonNumber(json.key("beforeInstantiations"), item.beforeCount);
            jsonNumber(json.key("afterInstantiations"), item.afterCount);
            json.key("largestSymbol").string(item.largestSymbol);
        }
        if (statics)
        {
            jsonNumber(json.key("beforeCopies"), item.beforeCount);
            jsonNumber(json.key("afterCopies"), item.afterCount);
        }
        json.endObject();
    }
    json.endArray();
}

std::string diffJson(const BloatReport& before, const BloatReport& after, const BloatOptions& options)
{
    JsonWriter json;
    json.beginObject();
    json.key("mode").string("diff");
    json.key("before").beginObject();
    json.key("path").string(before.path);
    json.key("format").string(before.format);
    jsonNumber(json.key("fileBytes"), before.fileBytes);
    jsonNumber(json.key("virtualBytes"), before.virtualBytes);
    json.key("symbolsSource").string(before.symbolsSource);
    json.endObject();
    json.key("after").beginObject();
    json.key("path").string(after.path);
    json.key("format").string(after.format);
    jsonNumber(json.key("fileBytes"), after.fileBytes);
    jsonNumber(json.key("virtualBytes"), after.virtualBytes);
    json.key("symbolsSource").string(after.symbolsSource);
    json.endObject();
    json.key("delta").beginObject();
    jsonNumber(json.key("fileBytes"), signedDelta(after.fileBytes, before.fileBytes));
    jsonNumber(json.key("virtualBytes"), signedDelta(after.virtualBytes, before.virtualBytes));
    jsonNumber(json.key("duplicateStaticWastedBytes"),
               signedDelta(after.duplicateStaticWastedBytes, before.duplicateStaticWastedBytes));
    jsonNumber(json.key("startupInitializerBytes"),
               signedDelta(after.startupInitializerBytes, before.startupInitializerBytes));
    json.endObject();
    json.key("sections");
    if (bloatIncludes(options.by, BloatBy::sections))
        writeDiffItems(json, sectionDiff(before, after), options, true, false, false);
    else
        json.beginArray().endArray();
    json.key("units");
    if (bloatIncludes(options.by, BloatBy::units))
        writeDiffItems(json, unitDiff(before, after), options, false, false, false);
    else
        json.beginArray().endArray();
    json.key("templates");
    if (bloatIncludes(options.by, BloatBy::templates))
        writeDiffItems(json, templateDiff(before, after), options, false, true, false);
    else
        json.beginArray().endArray();
    json.key("symbols");
    if (bloatIncludes(options.by, BloatBy::symbols))
        writeDiffItems(json, symbolDiff(before, after), options, false, false, false);
    else
        json.beginArray().endArray();
    json.key("duplicateStatics");
    if (bloatIncludes(options.by, BloatBy::statics))
        writeDiffItems(json, duplicateDiff(before, after), options, false, false, true);
    else
        json.beginArray().endArray();
    json.endObject();
    return finishBloatJson(json.text());
}

void appendTextTable(std::ostringstream& text, std::string_view title,
                     std::initializer_list<std::string_view> headings,
                     const std::vector<std::vector<std::string>>& rows)
{
    text << title << '\n';
    std::vector<std::size_t> widths;
    for (std::string_view heading : headings)
        widths.push_back(heading.size());
    for (const std::vector<std::string>& row : rows)
    {
        for (std::size_t column = 0; column < row.size() && column < widths.size(); ++column)
            widths[column] = std::max(widths[column], row[column].size());
    }
    std::size_t column = 0;
    for (std::string_view heading : headings)
    {
        text << std::left << std::setw(static_cast<int>(widths[column] + 2)) << heading;
        ++column;
    }
    text << '\n';
    for (const std::vector<std::string>& row : rows)
    {
        for (std::size_t index = 0; index < row.size() && index < widths.size(); ++index)
            text << std::left << std::setw(static_cast<int>(widths[index] + 2)) << row[index];
        text << '\n';
    }
}

std::string singleText(const BloatReport& report, const BloatOptions& options)
{
    std::ostringstream text;
    text << report.path << " (" << report.format << ' ' << report.machine << ")\n"
         << "file bytes: " << report.fileBytes << "  virtual bytes: " << report.virtualBytes
         << "  symbols: " << report.symbolsSource << "\n";
    auto rows = [&options](const auto& source, auto formatter)
    {
        std::vector<std::vector<std::string>> result;
        for (const auto& item : source)
        {
            if (formatter.second(item) < options.minBytes || result.size() >= options.top)
                continue;
            result.push_back(formatter.first(item));
        }
        return result;
    };
    if (bloatIncludes(options.by, BloatBy::sections))
        appendTextTable(text, "SECTIONS", { "name", "bytes", "file", "kind" }, rows(report.sections,
            std::pair{ [](const BloatSection& value) {
                return std::vector<std::string>{ value.name, std::to_string(value.virtualSize),
                    std::to_string(value.fileBytes), value.kind };
            }, [](const BloatSection& value) { return value.virtualSize; } }));
    if (bloatIncludes(options.by, BloatBy::units))
        appendTextTable(text, "COMPILE UNITS", { "unit", "bytes", "symbols" }, rows(report.units,
            std::pair{ [](const BloatUnit& value) {
                return std::vector<std::string>{ value.name, std::to_string(value.bytes),
                    std::to_string(value.symbols) };
            }, [](const BloatUnit& value) { return value.bytes; } }));
    if (bloatIncludes(options.by, BloatBy::templates))
        appendTextTable(text, "TEMPLATES", { "family", "bytes", "instances", "largest" }, rows(report.templates,
            std::pair{ [](const BloatTemplate& value) {
                return std::vector<std::string>{ value.family, std::to_string(value.bytes),
                    std::to_string(value.instantiations), value.largestSymbol };
            }, [](const BloatTemplate& value) { return value.bytes; } }));
    if (bloatIncludes(options.by, BloatBy::symbols))
        appendTextTable(text, "SYMBOLS", { "symbol", "bytes", "section", "unit" }, rows(report.symbols,
            std::pair{ [](const BloatSymbol& value) {
                return std::vector<std::string>{ value.name, std::to_string(value.size), value.section, value.unit };
            }, [](const BloatSymbol& value) { return value.size; } }));
    if (bloatIncludes(options.by, BloatBy::statics))
    {
        appendTextTable(text, "DUPLICATE STATICS", { "name", "copies", "wasted", "units" }, rows(report.duplicateStatics,
            std::pair{ [](const BloatDuplicate& value) {
                std::string units;
                for (const std::string& unit : value.units)
                    units += (units.empty() ? "" : ",") + unit;
                return std::vector<std::string>{ value.name, std::to_string(value.copies),
                    std::to_string(value.wastedBytes), std::move(units) };
            }, [](const BloatDuplicate& value) { return value.wastedBytes; } }));
        appendTextTable(text, "STARTUP INITIALIZERS", { "name", "bytes", "unit" }, rows(report.startupInitializers,
            std::pair{ [](const BloatSymbol& value) {
                return std::vector<std::string>{ value.name, std::to_string(value.size), value.unit };
            }, [](const BloatSymbol& value) { return value.size; } }));
    }
    return text.str();
}

std::string signedText(std::int64_t value)
{
    return value >= 0 ? "+" + std::to_string(value) : std::to_string(value);
}

std::vector<std::vector<std::string>> diffTextRows(const std::vector<DiffItem>& items, const BloatOptions& options)
{
    std::vector<std::vector<std::string>> rows;
    for (const DiffItem& item : items)
    {
        if (absDelta(item.delta) < options.minBytes || rows.size() >= options.top)
            continue;
        rows.push_back({ item.name, signedText(item.delta), std::to_string(item.before),
                         std::to_string(item.after) });
    }
    return rows;
}

std::string diffText(const BloatReport& before, const BloatReport& after, const BloatOptions& options)
{
    std::ostringstream text;
    text << "before: " << before.path << "\nafter:  " << after.path << "\n"
         << "file bytes: " << signedText(signedDelta(after.fileBytes, before.fileBytes))
         << "  virtual bytes: " << signedText(signedDelta(after.virtualBytes, before.virtualBytes)) << "\n";
    if (bloatIncludes(options.by, BloatBy::sections))
        appendTextTable(text, "SECTIONS", { "name", "delta", "before", "after" },
                        diffTextRows(sectionDiff(before, after), options));
    if (bloatIncludes(options.by, BloatBy::units))
        appendTextTable(text, "COMPILE UNITS", { "name", "delta", "before", "after" },
                        diffTextRows(unitDiff(before, after), options));
    if (bloatIncludes(options.by, BloatBy::templates))
        appendTextTable(text, "TEMPLATES", { "family", "delta", "before", "after" },
                        diffTextRows(templateDiff(before, after), options));
    if (bloatIncludes(options.by, BloatBy::symbols))
        appendTextTable(text, "SYMBOLS", { "symbol", "delta", "before", "after" },
                        diffTextRows(symbolDiff(before, after), options));
    if (bloatIncludes(options.by, BloatBy::statics))
    {
        appendTextTable(text, "DUPLICATE STATICS", { "name", "delta", "before", "after" },
                        diffTextRows(duplicateDiff(before, after), options));
        text << "startup initializer bytes: "
             << signedText(signedDelta(after.startupInitializerBytes, before.startupInitializerBytes)) << '\n';
    }
    return text.str();
}

} // namespace

int bloatCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto parsed = parseBloatArgs(args);
    if (!parsed)
    {
        say(err, "forge bloat: " + parsed.error() + "\n");
        return 2;
    }
    if (parsed->help)
    {
        sayHelp(out, bloatHelp());
        return 0;
    }
    auto before = readBloatReport(parsed->before, parsed->pdb);
    if (!before)
    {
        say(err, "forge bloat: " + before.error() + "\n");
        return 2;
    }
    if (!parsed->diff)
    {
        say(out, parsed->text ? singleText(*before, *parsed) : singleJson(*before, *parsed));
        say(out, "\n");
        return 0;
    }
    auto after = readBloatReport(parsed->after, parsed->pdbAfter);
    if (!after)
    {
        say(err, "forge bloat: " + after.error() + "\n");
        return 2;
    }
    say(out, parsed->text ? diffText(*before, *after, *parsed) : diffJson(*before, *after, *parsed));
    say(out, "\n");
    return 0;
}

    #ifdef FORGE_TESTS
    namespace
    {
    int bloatChecks = 0;
    int bloatFailures = 0;

    #define CHECK_BLOAT(condition)                                                                                         \
        do                                                                                                                 \
        {                                                                                                                  \
            ++bloatChecks;                                                                                                  \
            if (!(condition))                                                                                              \
            {                                                                                                              \
                ++bloatFailures;                                                                                            \
                std::fprintf(stderr, "bloat test failure line %d: %s\n", __LINE__, #condition);                          \
            }                                                                                                              \
        } while (false)

    struct BloatCapture
    {
        std::string text;

        static void write(void* context, std::string_view value)
        {
            static_cast<BloatCapture*>(context)->text.append(value);
        }

        Sink sink()
        {
            return Sink{ this, &BloatCapture::write, false };
        }
    };

    void appendLe(std::vector<unsigned char>& bytes, std::uint64_t value, std::size_t width)
    {
        for (std::size_t index = 0; index < width; ++index)
            bytes.push_back(static_cast<unsigned char>((value >> (8 * index)) & 0xffu));
    }

    void putLe(std::vector<unsigned char>& bytes, std::size_t offset, std::uint64_t value, std::size_t width)
    {
        for (std::size_t index = 0; index < width; ++index)
            bytes[offset + index] = static_cast<unsigned char>((value >> (8 * index)) & 0xffu);
    }

    void alignBytes(std::vector<unsigned char>& bytes, std::size_t alignment)
    {
        while ((bytes.size() % alignment) != 0)
            bytes.push_back(0);
    }

    std::uint32_t addString(std::string& strings, std::string_view text)
    {
        const std::uint32_t offset = static_cast<std::uint32_t>(strings.size());
        strings.append(text);
        strings.push_back('\0');
        return offset;
    }

    void appendElfSymbol(std::vector<unsigned char>& symbols, std::uint32_t name, std::uint8_t binding,
                         std::uint8_t type, std::uint16_t section, std::uint64_t value, std::uint64_t size)
    {
        appendLe(symbols, name, 4);
        symbols.push_back(static_cast<unsigned char>((binding << 4) | type));
        symbols.push_back(0);
        appendLe(symbols, section, 2);
        appendLe(symbols, value, 8);
        appendLe(symbols, size, 8);
    }

    std::vector<unsigned char> makeElfFixture(bool after)
    {
        const std::uint64_t textSize = after ? 192 : 128;
        constexpr std::uint64_t rodataSize = 32;
        const std::uint64_t dataSize = after ? 80 : 64;
        constexpr std::uint64_t bssSize = 48;

        std::string symbolStrings(1, '\0');
        const std::uint32_t fileA = addString(symbolStrings, "a.cpp");
        const std::uint32_t fileB = addString(symbolStrings, "b.cpp");
        const std::uint32_t table = addString(symbolStrings, "shared_table");
        const std::uint32_t initializer = addString(symbolStrings, "__cxx_global_var_init_a");
        const std::uint32_t vectorInt = addString(symbolStrings, "std::vector<int>::push_back");
        const std::uint32_t vectorLong = addString(symbolStrings, "std::vector<long>::push_back");
        const std::uint32_t extra = addString(symbolStrings, "other_function");
        std::vector<unsigned char> symbols;
        appendElfSymbol(symbols, 0, 0, 0, 0, 0, 0);
        appendElfSymbol(symbols, fileA, 0, elfSttFile, 0, 0, 0);
        appendElfSymbol(symbols, table, elfStbLocal, elfSttObject, 3, 0x3000, 16);
        appendElfSymbol(symbols, initializer, elfStbLocal, elfSttFunc, 1, 0x1040, 24);
        appendElfSymbol(symbols, fileB, 0, elfSttFile, 0, 0, 0);
        appendElfSymbol(symbols, table, elfStbLocal, elfSttObject, 3, 0x3030, 16);
        if (after)
            appendElfSymbol(symbols, table, elfStbLocal, elfSttObject, 3, 0x3060, 16);
        appendElfSymbol(symbols, vectorInt, elfStbGlobal, elfSttFunc, 1, 0x1000, 48);
        if (after)
            appendElfSymbol(symbols, vectorLong, elfStbGlobal, elfSttFunc, 1, 0x1080, 40);
        appendElfSymbol(symbols, extra, elfStbGlobal, elfSttFunc, 1, 0x1058, 8);

        std::string sectionStrings(1, '\0');
        const std::uint32_t nText = addString(sectionStrings, ".text");
        const std::uint32_t nRodata = addString(sectionStrings, ".rodata");
        const std::uint32_t nData = addString(sectionStrings, ".data");
        const std::uint32_t nBss = addString(sectionStrings, ".bss");
        const std::uint32_t nSymtab = addString(sectionStrings, ".symtab");
        const std::uint32_t nStrtab = addString(sectionStrings, ".strtab");
        const std::uint32_t nShstrtab = addString(sectionStrings, ".shstrtab");

        std::vector<unsigned char> bytes(64, 0);
        auto addData = [&](std::uint64_t size)
        {
            alignBytes(bytes, 8);
            const std::size_t offset = bytes.size();
            bytes.insert(bytes.end(), static_cast<std::size_t>(size), 0);
            return static_cast<std::uint64_t>(offset);
        };
        const std::uint64_t textOffset = addData(textSize);
        const std::uint64_t rodataOffset = addData(rodataSize);
        const std::uint64_t dataOffset = addData(dataSize);
        alignBytes(bytes, 8);
        const std::uint64_t symtabOffset = bytes.size();
        bytes.insert(bytes.end(), symbols.begin(), symbols.end());
        alignBytes(bytes, 8);
        const std::uint64_t strtabOffset = bytes.size();
        bytes.insert(bytes.end(), symbolStrings.begin(), symbolStrings.end());
        alignBytes(bytes, 8);
        const std::uint64_t shstrtabOffset = bytes.size();
        bytes.insert(bytes.end(), sectionStrings.begin(), sectionStrings.end());
        alignBytes(bytes, 8);
        const std::uint64_t sectionOffset = bytes.size();

        struct FixtureSection
        {
            std::uint32_t name;
            std::uint32_t type;
            std::uint64_t flags;
            std::uint64_t address;
            std::uint64_t offset;
            std::uint64_t size;
            std::uint32_t link;
            std::uint32_t alignment;
            std::uint64_t entrySize;
        };
        const std::vector<FixtureSection> sections = {
            { 0, 0, 0, 0, 0, 0, 0, 0, 0 },
            { nText, 1, elfShfAlloc | elfShfExecInstr, 0x1000, textOffset, textSize, 0, 16, 0 },
            { nRodata, 1, elfShfAlloc, 0x2000, rodataOffset, rodataSize, 0, 16, 0 },
            { nData, 1, elfShfAlloc | elfShfWrite, 0x3000, dataOffset, dataSize, 0, 16, 0 },
            { nBss, elfShtNobits, elfShfAlloc | elfShfWrite, 0x4000, 0, bssSize, 0, 16, 0 },
            { nSymtab, elfShtSymtab, 0, 0, symtabOffset, symbols.size(), 6, 8, 24 },
            { nStrtab, elfShtStrtab, 0, 0, strtabOffset, symbolStrings.size(), 0, 1, 0 },
            { nShstrtab, elfShtStrtab, 0, 0, shstrtabOffset, sectionStrings.size(), 0, 1, 0 },
        };
        for (const FixtureSection& section : sections)
        {
            appendLe(bytes, section.name, 4);
            appendLe(bytes, section.type, 4);
            appendLe(bytes, section.flags, 8);
            appendLe(bytes, section.address, 8);
            appendLe(bytes, section.offset, 8);
            appendLe(bytes, section.size, 8);
            appendLe(bytes, section.link, 4);
            appendLe(bytes, 0, 4);
            appendLe(bytes, section.alignment, 8);
            appendLe(bytes, section.entrySize, 8);
        }

        bytes[0] = 0x7f;
        bytes[1] = 'E';
        bytes[2] = 'L';
        bytes[3] = 'F';
        bytes[4] = 2;
        bytes[5] = 1;
        bytes[6] = 1;
        putLe(bytes, 16, 1, 2);
        putLe(bytes, 18, 62, 2);
        putLe(bytes, 20, 1, 4);
        putLe(bytes, 40, sectionOffset, 8);
        putLe(bytes, 52, 64, 2);
        putLe(bytes, 58, 64, 2);
        putLe(bytes, 60, sections.size(), 2);
        putLe(bytes, 62, 7, 2);
        return bytes;
    }

    struct BloatTempFile
    {
        std::filesystem::path path;

        BloatTempFile(std::string name, std::span<const unsigned char> bytes)
            : path(std::filesystem::current_path() / pathFromUtf8(name))
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }

        ~BloatTempFile()
        {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
    };

    void testBloatOptionsAndNames()
    {
        const std::array<std::string_view, 1> helpArgs{ "--help" };
        const auto help = parseBloatArgs(helpArgs);
        CHECK_BLOAT(help && help->help);
        const std::array<std::string_view, 1> invalid{ "--wat" };
        CHECK_BLOAT(!parseBloatArgs(invalid));
        const std::array<std::string_view, 6> diffArgs{ "before", "--diff", "after", "--top", "2", "--text" };
        const auto diff = parseBloatArgs(diffArgs);
        CHECK_BLOAT(diff && diff->diff && diff->before == "before" && diff->after == "after" && diff->top == 2 && diff->text);
        const std::array<std::string_view, 3> prefixDiff{ "--diff", "before", "after" };
        const auto prefix = parseBloatArgs(prefixDiff);
        CHECK_BLOAT(prefix && prefix->before == "before" && prefix->after == "after");

        CHECK_BLOAT(normalizeTemplateFamily("std::map<std::string, std::vector<int>>::insert") ==
                    "std::map<...>::insert");
        CHECK_BLOAT(normalizeTemplateFamily("std::operator<<") == "std::operator<<");
        CHECK_BLOAT(normalizeTemplateFamily("class std::basic_string<char, std::char_traits<char> >") ==
                    "class std::basic_string<...>");
        CHECK_BLOAT(normalizeTemplateFamily("plain_function") == "plain_function");
        CHECK_BLOAT(normalizeTemplateFamily("std::vector<int,class std::allocator<int> >::push_back") ==
                    "std::vector<...>::push_back");
        CHECK_BLOAT(normalizeTemplateFamily(demangleName("_ZNSt6vectorIiSaIiEE9push_backERKi")) ==
                    "std::vector<...>::push_back");
    }

    void testBloatElfFixture()
    {
        const std::vector<unsigned char> fixture = makeElfFixture(false);
        const std::string_view bytes(reinterpret_cast<const char*>(fixture.data()), fixture.size());
        auto report = analyzeBloatFile(bytes, "fixture.elf", {});
        CHECK_BLOAT(report);
        if (!report)
            return;
        CHECK_BLOAT(report->format == "elf" && report->machine == "x86-64");
        CHECK_BLOAT(report->symbolsSource == "symtab");
        CHECK_BLOAT(report->sections.size() == 7);
        const auto text = std::find_if(report->sections.begin(), report->sections.end(),
            [](const BloatSection& section) { return section.name == ".text"; });
        const auto bss = std::find_if(report->sections.begin(), report->sections.end(),
            [](const BloatSection& section) { return section.name == ".bss"; });
        CHECK_BLOAT(text != report->sections.end() && text->virtualSize == 128 && text->fileBytes == 128);
        CHECK_BLOAT(bss != report->sections.end() && bss->virtualSize == 48 && bss->fileBytes == 0);
        CHECK_BLOAT(report->virtualBytes == 272);
        CHECK_BLOAT(report->units.size() == 2);
        CHECK_BLOAT(report->units[0].bytes == 40 && report->units[0].name == "a.cpp");
        CHECK_BLOAT(report->templates.size() == 1 && report->templates[0].bytes == 48);
        CHECK_BLOAT(report->duplicateStatics.size() == 1);
        CHECK_BLOAT(report->duplicateStatics[0].copies == 2 && report->duplicateStatics[0].wastedBytes == 16);
        CHECK_BLOAT(report->startupInitializers.size() == 1 && report->startupInitializerBytes == 24);

        const std::vector<unsigned char> afterBytes = makeElfFixture(true);
        const std::string_view afterView(reinterpret_cast<const char*>(afterBytes.data()), afterBytes.size());
        auto after = analyzeBloatFile(afterView, "fixture-after.elf", {});
        CHECK_BLOAT(after);
        if (!after)
            return;
        BloatOptions options;
        const std::string json = diffJson(*report, *after, options);
        CHECK_BLOAT(json.find("\"fileBytes\":") != std::string::npos);
        CHECK_BLOAT(json.find("\"deltaBytes\":+40") != std::string::npos ||
                    json.find("\"deltaBytes\":40") != std::string::npos);
        CHECK_BLOAT(json.find("\"duplicateStaticWastedBytes\":16") != std::string::npos);
        CHECK_BLOAT(json.find("\"startupInitializerBytes\":0") != std::string::npos);
        const std::string textOutput = diffText(*report, *after, options);
        CHECK_BLOAT(textOutput.find("+40") != std::string::npos);
        CHECK_BLOAT(textOutput.find("+64") != std::string::npos);
    }

    void testBloatCommandFiles()
    {
        const std::vector<unsigned char> beforeBytes = makeElfFixture(false);
        const std::vector<unsigned char> afterBytes = makeElfFixture(true);
        const std::vector<unsigned char> corruptPe{ 'M', 'Z', 0, 0 };
        const std::vector<unsigned char> corruptElf{ 0x7f, 'E', 'L', 'F' };
        BloatTempFile beforeFile("forge_bloat_before.elf", beforeBytes);
        BloatTempFile afterFile("forge_bloat_after.elf", afterBytes);
        BloatTempFile corruptPeFile("forge_bloat_corrupt.exe", corruptPe);
        BloatTempFile corruptElfFile("forge_bloat_corrupt.elf", corruptElf);
        const std::string beforeName = pathToUtf8(beforeFile.path);
        const std::string afterName = pathToUtf8(afterFile.path);
        const std::string corruptPeName = pathToUtf8(corruptPeFile.path);
        const std::string corruptElfName = pathToUtf8(corruptElfFile.path);
        BloatCapture out;
        BloatCapture err;

        const std::array<std::string_view, 1> help{ "--help" };
        CHECK_BLOAT(bloatCommand(help, out.sink(), err.sink()) == 0 && out.text.starts_with("usage: forge bloat"));
        out.text.clear();
        err.text.clear();
        const std::array<std::string_view, 1> missing{ "forge_bloat_missing.elf" };
        CHECK_BLOAT(bloatCommand(missing, out.sink(), err.sink()) == 2);
        CHECK_BLOAT(err.text.starts_with("forge bloat:"));
        out.text.clear();
        err.text.clear();
        const std::array<std::string_view, 3> diff{ beforeName, "--diff", afterName };
        CHECK_BLOAT(bloatCommand(diff, out.sink(), err.sink()) == 0);
        CHECK_BLOAT(out.text.find("\"mode\":\"diff\"") != std::string::npos);
        CHECK_BLOAT(out.text.find("\"duplicateStaticWastedBytes\":16") != std::string::npos);
        CHECK_BLOAT(err.text.empty());

        for (const std::string& path : { corruptPeName, corruptElfName })
        {
            const std::array<std::string_view, 1> invalidFile{ path };
            out.text.clear();
            err.text.clear();
            CHECK_BLOAT(bloatCommand(invalidFile, out.sink(), err.sink()) == 2);
            CHECK_BLOAT(err.text.starts_with("forge bloat:") &&
                        (err.text.find("PE") != std::string::npos || err.text.find("ELF") != std::string::npos));
        }
    }

#ifdef _WIN32
    void testBloatRealPdb()
    {
        std::array<wchar_t, 32768> buffer{};
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0 || length >= buffer.size())
            return;
        const std::string executable = utf16ToUtf8(std::wstring_view(buffer.data(), length));
        std::filesystem::path pdbPath = pathFromUtf8(executable);
        pdbPath.replace_extension(".pdb");
        std::error_code error;
        if (!std::filesystem::is_regular_file(pdbPath, error) || error)
            return;
        auto report = readBloatReport(executable, pathToUtf8(pdbPath));
        CHECK_BLOAT(report && report->format == "pe" && report->symbolsSource == "pdb");
        if (report)
        {
            CHECK_BLOAT(!report->sections.empty());
            CHECK_BLOAT(!report->symbols.empty());
            CHECK_BLOAT(!report->templates.empty());
            CHECK_BLOAT(report->symbols.front().name.find('\0') == std::string::npos);
        }
    }

    void testBloatPdbFileStatics()
    {
        const auto clang = selectTool("clang-cl", findToolCandidates("clang-cl"));
        CHECK_BLOAT(clang.has_value());
        if (!clang)
            return;

        struct FixtureDirectory
        {
            std::filesystem::path path;
            ~FixtureDirectory()
            {
                std::error_code error;
                std::filesystem::remove_all(path, error);
            }
        };
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto path = std::filesystem::current_path() /
            ("forge-bloat-pdb-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(stamp));
        std::error_code ec;
        const bool created = std::filesystem::create_directory(path, ec);
        CHECK_BLOAT(created && !ec);
        if (!created)
            return;
        FixtureDirectory fixture{ path };
        std::ofstream(path / "a.cpp") << R"(
            static const volatile int duplicate[] = {1, 2, 3, 4};
            static volatile int writable = 5;
            static volatile int zero;
            static volatile int different_size[2] = {1, 2};
            static volatile int public_alias = 7;
            extern "C" int other();
            int main() {
                static volatile int hidden = 3;
                return duplicate[0] + writable + zero + hidden + different_size[1] + public_alias + other();
            })";
        std::ofstream(path / "b.cpp") << R"(
            static const volatile int duplicate[] = {4, 3, 2, 1};
            static volatile int writable = 6;
            static volatile int zero;
            static volatile int different_size[3] = {1, 2, 3};
            extern "C" { volatile int public_alias = 8; }
            extern "C" int other() {
                static volatile int hidden = 4;
                return duplicate[0] + writable + zero + hidden + different_size[1] + public_alias;
            })";
        const std::vector<std::string> flags{
            "/nologo", "/Z7", "/Od", "/MT", "/GS-", "/GR-", "a.cpp", "b.cpp", "/Fefixture.exe",
            "/clang:-fuse-ld=lld", "/link", "/DEBUG:FULL", "/NODEFAULTLIB", "/ENTRY:main",
            "/SUBSYSTEM:CONSOLE", "/OPT:NOREF", "/OPT:NOICF"
        };
        const auto result = runProcess(*clang, flags, "", pathToUtf8(path));
        CHECK_BLOAT(result && result->exitCode == 0);
        if (!result || result->exitCode != 0)
        {
            std::fprintf(stderr, "bloat PDB fixture: %s\n", result ? result->err.c_str() : result.error().c_str());
            return;
        }
        const auto report = readBloatReport(pathToUtf8(path / "fixture.exe"), pathToUtf8(path / "fixture.pdb"));
        CHECK_BLOAT(report && report->symbolsSource == "pdb");
        if (!report)
            return;
        CHECK_BLOAT(report->duplicateStatics.size() == 3 && report->duplicateStaticWastedBytes == 24);
        for (const auto& [name, size] : std::array<std::pair<std::string_view, std::uint64_t>, 3>{
            { { "duplicate", 16 }, { "writable", 4 }, { "zero", 4 } } })
        {
            const auto group = std::find_if(report->duplicateStatics.begin(), report->duplicateStatics.end(),
                [&](const BloatDuplicate& item) { return item.name == name; });
            CHECK_BLOAT(group != report->duplicateStatics.end() && group->copies == 2 &&
                        group->totalBytes == 2 * size && group->wastedBytes == size);
        }
    }
#endif

#undef CHECK_BLOAT
} // namespace
#endif

#ifdef FORGE_TESTS
int runBloatTests()
{
    bloatChecks = 0;
    bloatFailures = 0;
    testBloatOptionsAndNames();
    testBloatElfFixture();
    testBloatCommandFiles();
#ifdef _WIN32
    testBloatRealPdb();
    testBloatPdbFileStatics();
#endif
    std::fprintf(stderr, "bloat: %d checks, %d failures\n", bloatChecks, bloatFailures);
    return bloatFailures;
}
#endif
