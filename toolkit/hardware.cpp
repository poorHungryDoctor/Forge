#include "forge.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#define FORGE_MEASURE_X86 1
#include <immintrin.h>
#ifndef _WIN32
#include <cpuid.h>
#endif
#endif

#ifndef _WIN32
#include <pthread.h>
#include <sched.h>
#endif

namespace
{
std::uint16_t readLe16(std::span<const std::uint8_t> data, std::size_t offset)
{
    std::uint16_t value = 0;
    std::memcpy(&value, data.data() + offset, sizeof(value));
    return value;
}

std::uint32_t readLe32(std::span<const std::uint8_t> data, std::size_t offset)
{
    std::uint32_t value = 0;
    std::memcpy(&value, data.data() + offset, sizeof(value));
    return value;
}

std::uint64_t readLe64(std::span<const std::uint8_t> data, std::size_t offset)
{
    std::uint64_t value = 0;
    std::memcpy(&value, data.data() + offset, sizeof(value));
    return value;
}

std::string trimCopy(std::string_view text)
{
    return std::string(trim(text));
}

bool isHexDigit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

std::string lowerHexToken(std::string_view text, std::string_view prefix, std::size_t exactDigits)
{
    std::string lower = lowered(text);
    std::size_t pos = lower.find(prefix);
    if (pos == std::string::npos)
        return {};
    pos += prefix.size();
    if (pos + exactDigits > lower.size())
        return {};
    std::string_view digits = std::string_view(lower).substr(pos, exactDigits);
    for (char c : digits)
        if (!isHexDigit(c))
            return {};
    if (pos + exactDigits < lower.size() && isHexDigit(lower[pos + exactDigits]))
        return {};
    return "0x" + std::string(digits);
}

std::string smbiosStringAt(const std::uint8_t* start, const std::uint8_t* end, std::uint8_t index)
{
    if (index == 0)
        return {};
    const std::uint8_t* cursor = start;
    std::uint8_t current = 1;
    while (cursor < end && *cursor != 0)
    {
        const std::uint8_t* finish = cursor;
        while (finish < end && *finish != 0)
            ++finish;
        if (current == index)
            return trimCopy(std::string_view(reinterpret_cast<const char*>(cursor), static_cast<std::size_t>(finish - cursor)));
        cursor = finish;
        if (cursor < end)
            ++cursor;
        ++current;
    }
    return {};
}

std::string smbiosChassisTypeName(std::uint8_t code)
{
    switch (code)
    {
    case 3: return "desktop";
    case 4: return "low_profile_desktop";
    case 5: return "pizza_box";
    case 6: return "mini_tower";
    case 7: return "tower";
    case 8: return "portable";
    case 9: return "laptop";
    case 10: return "notebook";
    case 11: return "hand_held";
    case 13: return "all_in_one";
    case 14: return "sub_notebook";
    case 17: return "main_server_chassis";
    case 23: return "rack_mount";
    case 30: return "tablet";
    case 31: return "convertible";
    case 32: return "detachable";
    case 35: return "mini_pc";
    case 36: return "stick_pc";
    default: return "other(" + std::to_string(code) + ")";
    }
}

std::string smbiosEccName(std::uint8_t code)
{
    switch (code)
    {
    case 3: return "none";
    case 4: return "parity";
    case 5: return "single_bit_ecc";
    case 6: return "multi_bit_ecc";
    case 7: return "crc";
    default: return "unknown";
    }
}

std::string smbiosFormFactorName(std::uint8_t code)
{
    switch (code)
    {
    case 9: return "DIMM";
    case 11: return "Row of Chips";
    case 12: return "SIMM";
    case 13: return "SODIMM";
    case 15: return "FB-DIMM";
    case 16: return "Die";
    default: return "unknown";
    }
}

std::string smbiosMemoryTypeName(std::uint8_t code)
{
    switch (code)
    {
    case 18: return "DDR";
    case 19: return "DDR2";
    case 20: return "DDR2 FB-DIMM";
    case 24: return "DDR3";
    case 26: return "DDR4";
    case 27: return "LPDDR";
    case 28: return "LPDDR2";
    case 29: return "LPDDR3";
    case 30: return "LPDDR4";
    case 32: return "HBM";
    case 33: return "HBM2";
    case 34: return "DDR5";
    case 35: return "LPDDR5";
    case 36: return "HBM3";
    default: return "unknown";
    }
}

// Encodes UTF-16LE bytes (up to NUL) into UTF-8 without Windows APIs so PerfLib parsing runs on Linux CI too.
std::string decodeUtf16LeToUtf8(std::span<const std::uint8_t> bytes)
{
    std::string out;
    std::size_t units = bytes.size() / 2;
    for (std::size_t i = 0; i < units; ++i)
    {
        std::uint16_t u = readLe16(bytes, i * 2);
        if (u == 0)
            break;
        std::uint32_t cp = u;
        if (u >= 0xD800u && u <= 0xDBFFu && i + 1 < units)
        {
            std::uint16_t low = readLe16(bytes, (i + 1) * 2);
            if (low >= 0xDC00u && low <= 0xDFFFu)
            {
                cp = 0x10000u + ((static_cast<std::uint32_t>(u - 0xD800u) << 10) | static_cast<std::uint32_t>(low - 0xDC00u));
                ++i;
            }
        }
        if (cp <= 0x7Fu)
            out.push_back(static_cast<char>(cp));
        else if (cp <= 0x7FFu)
        {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else if (cp <= 0xFFFFu)
        {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

std::optional<std::uint32_t> sectionBitForName(std::string_view name)
{
    if (name == "system") return HARDWARE_SECTION_SYSTEM;
    if (name == "cpu") return HARDWARE_SECTION_CPU;
    if (name == "memory") return HARDWARE_SECTION_MEMORY;
    if (name == "gpu") return HARDWARE_SECTION_GPU;
    if (name == "displays") return HARDWARE_SECTION_DISPLAYS;
    if (name == "storage") return HARDWARE_SECTION_STORAGE;
    if (name == "network") return HARDWARE_SECTION_NETWORK;
    if (name == "pci") return HARDWARE_SECTION_PCI;
    if (name == "usb") return HARDWARE_SECTION_USB;
    if (name == "power") return HARDWARE_SECTION_POWER;
    if (name == "problems") return HARDWARE_SECTION_PROBLEMS;
    if (name == "thermals") return HARDWARE_SECTION_THERMALS;
    return std::nullopt;
}
} // namespace

std::string_view hardwareUsage()
{
    return "usage: forge hardware [section...] [--all] [--help]\n"
           "       forge hardware measure [--quick] [--text] [--out FILE]\n"
           "\n"
           "Fast, unelevated Windows hardware inspection printed as one compact JSON\n"
           "document. Default (no arguments) collects all fast sections; pass `--all` or\n"
           "`thermals` for ACPI thermal zones (~314 ms via PerfLib v2).\n"
           "\n"
           "sections:\n"
           "  system     SMBIOS system, motherboard, chassis, BIOS, and UEFI/BIOS\n"
           "             firmware type\n"
           "  cpu        CPUID brand/ISA, cores, groups, packages, NUMA, caches,\n"
           "             and per-CPU clocks\n"
           "  memory     physical RAM totals plus SMBIOS memory array and DIMM slot details\n"
           "  gpu        DXGI 1.4 adapters (VRAM budget/usage, shared memory) and optional\n"
           "             CUDA devices\n"
           "  displays   active displays: resolution, refresh rate, preferred mode, EDID,\n"
           "             HDR, adapter LUID\n"
           "  storage    physical disks, SSD/TRIM, GPT/MBR partitions, drive temps, NVMe\n"
           "             SMART, and volumes\n"
           "  network    adapters (MAC, MTU, link speed, IPs, gateways, DNS) and active\n"
           "             Wi-Fi radio info\n"
           "  pci        present PCI/PCIe devices with vendor/device IDs, driver version,\n"
           "             and PCIe link gen/width\n"
           "  usb        present USB devices with VID/PID, class, and driver version\n"
           "  power      AC state, active power plan, and battery health (design/full mWh,\n"
           "             wear %, cycles, voltage)\n"
           "  problems   all present PnP devices with non-zero Device Manager problem codes\n"
           "  thermals   ACPI thermal zones via PerfLib v2 (0.1 K resolution;\n"
           "             excluded from default)\n"
           "\n"
           "options:\n"
           "  --all      include all sections, including thermals\n"
           "  --help     print this usage message\n"
           "\n"
           "Exit 0 on success, 1 on runtime error or unsupported platform, 2 on invalid\n"
           "arguments.\n";
}

std::expected<HardwareOptions, std::string> parseHardwareArgs(std::span<const std::string_view> args)
{
    HardwareOptions options;
    bool sawAll = false;
    std::uint32_t selected = 0;
    for (std::string_view arg : args)
    {
        if (arg == "--help" || arg == "-h")
        {
            options.help = true;
            return options;
        }
        if (arg == "--all")
        {
            sawAll = true;
            continue;
        }
        if (auto bit = sectionBitForName(arg))
        {
            selected |= *bit;
            continue;
        }
        return std::unexpected("forge hardware: unknown option or section '" + std::string(arg) + "'");
    }
    if (sawAll)
    {
        options.sections = HARDWARE_SECTION_ALL;
        options.explicitSections = true;
    }
    else if (selected != 0)
    {
        options.sections = selected;
        options.explicitSections = true;
    }
    else
    {
        options.sections = HARDWARE_SECTION_FAST_DEFAULT;
        options.explicitSections = false;
    }
    return options;
}

std::expected<SmbiosData, std::string> parseSmbiosTable(std::span<const std::uint8_t> raw)
{
    if (raw.size() < 8)
        return std::unexpected("SMBIOS table shorter than 8-byte header");
    SmbiosData data;
    data.version = std::to_string(raw[1]) + "." + std::to_string(raw[2]);
    std::uint32_t tableLen = readLe32(raw, 4);
    std::size_t available = raw.size() - 8;
    std::size_t limit = std::min<std::size_t>(available, tableLen);
    const std::uint8_t* p = raw.data() + 8;
    const std::uint8_t* end = p + limit;

    while (p + 4 <= end)
    {
        std::uint8_t type = p[0];
        std::uint8_t len = p[1];
        if (len < 4 || static_cast<std::size_t>(end - p) < len)
            return std::unexpected("SMBIOS structure truncated or malformed");
        const std::uint8_t* strStart = p + len;
        const std::uint8_t* next = strStart;
        while (next + 1 < end && !(next[0] == 0 && next[1] == 0))
            ++next;
        if (next + 1 >= end)
            return std::unexpected("SMBIOS string table unterminated");
        const std::uint8_t* strEnd = next + 1;
        const std::uint8_t* after = next + 2;
        std::span<const std::uint8_t> rec(p, len);

        if (type == 0 && len >= 0x12)
        {
            data.bios.vendor = smbiosStringAt(strStart, strEnd, rec[0x04]);
            data.bios.version = smbiosStringAt(strStart, strEnd, rec[0x05]);
            data.bios.releaseDate = smbiosStringAt(strStart, strEnd, rec[0x08]);
        }
        else if (type == 1 && len >= 0x08)
        {
            data.manufacturer = smbiosStringAt(strStart, strEnd, rec[0x04]);
            data.product = smbiosStringAt(strStart, strEnd, rec[0x05]);
            data.systemVersion = smbiosStringAt(strStart, strEnd, rec[0x06]);
            if (len > 0x19)
                data.sku = smbiosStringAt(strStart, strEnd, rec[0x19]);
            if (len > 0x1A)
                data.family = smbiosStringAt(strStart, strEnd, rec[0x1A]);
        }
        else if (type == 2 && len >= 0x08)
        {
            data.board.manufacturer = smbiosStringAt(strStart, strEnd, rec[0x04]);
            data.board.product = smbiosStringAt(strStart, strEnd, rec[0x05]);
            data.board.version = smbiosStringAt(strStart, strEnd, rec[0x06]);
        }
        else if (type == 3 && len >= 0x09)
        {
            data.chassis.manufacturer = smbiosStringAt(strStart, strEnd, rec[0x04]);
            data.chassis.type = smbiosChassisTypeName(static_cast<std::uint8_t>(rec[0x05] & 0x7Fu));
        }
        else if (type == 4 && len >= 0x1A)
        {
            if (data.processorSocket.empty())
                data.processorSocket = smbiosStringAt(strStart, strEnd, rec[0x04]);
        }
        else if (type == 16 && len >= 0x0F && rec[0x05] == 0x03)
        {
            // Use == 0x03 selects System Memory (skipping flash/ROM arrays).
            data.memoryArray.present = true;
            data.memoryArray.ecc = smbiosEccName(rec[0x06]);
            std::uint32_t maxCapKb = readLe32(rec, 0x07);
            if (maxCapKb == 0x80000000u && len >= 0x17)
                data.memoryArray.maxCapacityBytes = readLe64(rec, 0x0F);
            else
                data.memoryArray.maxCapacityBytes = static_cast<std::uint64_t>(maxCapKb) * 1024ull;
            data.memoryArray.slots = readLe16(rec, 0x0D);
        }
        else if (type == 17 && len >= 0x15)
        {
            SmbiosDimm dimm;
            std::uint16_t sizeField = readLe16(rec, 0x0C);
            if (sizeField == 0)
            {
                dimm.populated = false;
                dimm.sizeBytes = 0;
            }
            else if (sizeField == 0xFFFFu)
            {
                dimm.populated = true;
                dimm.sizeBytes = std::nullopt;
            }
            else if (sizeField == 0x7FFFu)
            {
                dimm.populated = true;
                if (len >= 0x20)
                {
                    std::uint32_t extMib = readLe32(rec, 0x1C) & 0x7FFFFFFFu;
                    dimm.sizeBytes = static_cast<std::uint64_t>(extMib) * 1024ull * 1024ull;
                }
            }
            else if ((sizeField & 0x8000u) != 0)
            {
                dimm.populated = true;
                dimm.sizeBytes = static_cast<std::uint64_t>(sizeField & 0x7FFFu) * 1024ull;
            }
            else
            {
                dimm.populated = true;
                dimm.sizeBytes = static_cast<std::uint64_t>(sizeField) * 1024ull * 1024ull;
            }
            dimm.formFactor = smbiosFormFactorName(rec[0x0E]);
            dimm.locator = smbiosStringAt(strStart, strEnd, rec[0x10]);
            dimm.bank = smbiosStringAt(strStart, strEnd, rec[0x11]);
            dimm.type = smbiosMemoryTypeName(rec[0x12]);
            if (len >= 0x17)
            {
                std::uint16_t speed = readLe16(rec, 0x15);
                if (speed == 0xFFFFu && len >= 0x58)
                {
                    std::uint32_t extSpeed = readLe32(rec, 0x54);
                    if (extSpeed != 0)
                        dimm.speedMtps = extSpeed;
                }
                else if (speed != 0 && speed != 0xFFFFu)
                    dimm.speedMtps = speed;
            }
            if (len >= 0x18)
                dimm.manufacturer = smbiosStringAt(strStart, strEnd, rec[0x17]);
            if (len >= 0x1B)
                dimm.partNumber = smbiosStringAt(strStart, strEnd, rec[0x1A]);
            if (len >= 0x22)
            {
                std::uint16_t confSpeed = readLe16(rec, 0x20);
                if (confSpeed == 0xFFFFu && len >= 0x5C)
                {
                    std::uint32_t extConf = readLe32(rec, 0x58);
                    if (extConf != 0)
                        dimm.configuredSpeedMtps = extConf;
                }
                else if (confSpeed != 0 && confSpeed != 0xFFFFu)
                    dimm.configuredSpeedMtps = confSpeed;
            }
            data.dimms.push_back(std::move(dimm));
        }
        else if (type == 127)
            break;

        p = after;
    }
    return data;
}

std::expected<NvmeHealthLog, std::string> parseNvmeHealthLog(std::span<const std::uint8_t> raw)
{
    // NVMe SMART / Health Information Log (Log Page 0x02): fields read extend through byte 191.
    if (raw.size() < 192)
        return std::unexpected("NVMe health log shorter than 192 bytes");
    NvmeHealthLog log;
    log.criticalWarning = raw[0];
    std::uint16_t tempK = readLe16(raw, 1);
    if (tempK != 0)
        log.temperatureCelsius = static_cast<int>(tempK) - 273;
    log.availableSparePercent = raw[3];
    log.availableSpareThresholdPercent = raw[4];
    log.percentageUsed = raw[5];

    // Each NVMe data unit is 1000 * 512 = 512,000 bytes (stored as 128-bit little-endian).
    constexpr std::uint64_t bytesPerUnit = 512000ull;
    auto unitsToBytes = [](std::uint64_t lo, std::uint64_t hi) -> std::optional<std::uint64_t> {
        if (hi != 0 || lo > std::numeric_limits<std::uint64_t>::max() / bytesPerUnit)
            return std::nullopt;
        return lo * bytesPerUnit;
    };
    log.dataReadBytes = unitsToBytes(readLe64(raw, 32), readLe64(raw, 40));
    log.dataWrittenBytes = unitsToBytes(readLe64(raw, 48), readLe64(raw, 56));
    log.powerCycles = readLe64(raw, 112);
    log.powerOnHours = readLe64(raw, 128);
    log.unsafeShutdowns = readLe64(raw, 144);
    log.mediaErrors = readLe64(raw, 160);
    log.errorLogEntries = readLe64(raw, 176);
    return log;
}

std::string expandIndirectInfString(std::string_view raw)
{
    std::string_view text = raw;
    if (!text.empty() && text.front() == '@')
    {
        std::size_t semi = text.find(';');
        if (semi != std::string_view::npos)
            text.remove_prefix(semi + 1);
    }

    std::vector<std::string_view> args;
    if (!text.empty() && text.back() == ')')
    {
        std::size_t sep = text.rfind(";(");
        if (sep != std::string_view::npos)
        {
            std::string_view argList = text.substr(sep + 2, text.size() - sep - 3);
            text = text.substr(0, sep);
            std::size_t start = 0;
            while (true)
            {
                std::size_t comma = argList.find(',', start);
                if (comma == std::string_view::npos)
                {
                    args.push_back(argList.substr(start));
                    break;
                }
                args.push_back(argList.substr(start, comma - start));
                start = comma + 1;
            }
        }
    }

    if (args.empty())
        return trimCopy(text);

    std::string out;
    out.reserve(text.size() + 32);
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '%' && i + 1 < text.size())
        {
            char next = text[i + 1];
            if (next == '%')
            {
                out.push_back('%');
                ++i;
                continue;
            }
            if (next >= '1' && next <= '9')
            {
                std::size_t idx = static_cast<std::size_t>(next - '1');
                if (idx < args.size())
                {
                    out.append(args[idx]);
                    ++i;
                    continue;
                }
            }
        }
        out.push_back(text[i]);
    }
    return trimCopy(out);
}

PciHardwareId parsePciHardwareId(std::string_view id)
{
    PciHardwareId parsed;
    parsed.vendorId = lowerHexToken(id, "ven_", 4);
    parsed.deviceId = lowerHexToken(id, "dev_", 4);
    parsed.subsystemId = lowerHexToken(id, "subsys_", 8);
    parsed.revision = lowerHexToken(id, "rev_", 2);
    return parsed;
}

UsbHardwareId parseUsbHardwareId(std::string_view id)
{
    UsbHardwareId parsed;
    parsed.vendorId = lowerHexToken(id, "vid_", 4);
    parsed.productId = lowerHexToken(id, "pid_", 4);
    parsed.revision = lowerHexToken(id, "rev_", 4);
    return parsed;
}

std::string decodeEdidManufacturer(std::uint16_t raw)
{
    // Windows DISPLAYCONFIG stores the 2-byte big-endian EDID ID in host little-endian uint16_t.
    std::uint16_t be = static_cast<std::uint16_t>((raw >> 8) | ((raw & 0xFFu) << 8));
    unsigned int c1 = (be >> 10) & 0x1Fu;
    unsigned int c2 = (be >> 5) & 0x1Fu;
    unsigned int c3 = be & 0x1Fu;
    if (c1 < 1 || c1 > 26 || c2 < 1 || c2 > 26 || c3 < 1 || c3 > 26)
        return {};
    std::string result(3, '\0');
    result[0] = static_cast<char>('@' + c1);
    result[1] = static_cast<char>('@' + c2);
    result[2] = static_cast<char>('@' + c3);
    return result;
}

std::string classifyPartitionGuid(std::span<const std::uint8_t, 16> rawGuid)
{
    std::uint32_t d1 = readLe32(rawGuid, 0);
    std::uint16_t d2 = readLe16(rawGuid, 4);
    std::uint16_t d3 = readLe16(rawGuid, 6);
    char uuid[37];
    std::snprintf(uuid, sizeof(uuid), "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", d1, d2, d3,
                  rawGuid[8], rawGuid[9], rawGuid[10], rawGuid[11], rawGuid[12], rawGuid[13], rawGuid[14], rawGuid[15]);
    std::string_view s(uuid);
    if (s == "c12a7328-f81f-11d2-ba4b-00a0c93ec93b") return "efi_system";
    if (s == "e3c9e316-0b5c-4db8-817d-f92df00215ae") return "microsoft_reserved";
    if (s == "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7") return "basic_data";
    if (s == "de94bba4-06d1-4d40-a16a-bfd50179d6ac") return "windows_recovery";
    if (s == "0fc63daf-8483-4772-8e79-3d69d8477de4") return "linux_filesystem";
    if (s == "0657fd6d-a4ab-43c4-84e5-0933c84b4f4f") return "linux_swap";
    return std::string(s);
}

std::optional<double> batteryHealthPercent(std::uint64_t fullChargedMwh, std::uint64_t designMwh)
{
    if (designMwh == 0)
        return std::nullopt;
    double pct = (static_cast<double>(fullChargedMwh) * 100.0) / static_cast<double>(designMwh);
    return std::round(pct * 10.0) / 10.0;
}

std::expected<std::vector<HardwareThermalZone>, std::string> parseThermalPerfData(std::span<const std::uint8_t> raw)
{
    // Windows PerfLib v2 wire format (perflib.h):
    // PERF_DATA_HEADER (48 B) -> PERF_COUNTER_HEADER (16 B) ->
    //   PERF_COUNTERSET (dwType == 6): PERF_MULTI_COUNTERS (8 + 4*N) + PERF_MULTI_INSTANCES (8 B)
    //     + per instance: PERF_INSTANCE_HEADER (8 B + UTF-16LE name, padded to Size)
    //     + N * PERF_COUNTER_DATA (8 B + dwDataSize, padded to dwSize).
    // Counter IDs for Thermal Zone Information ({52bc5412-dac2-449c-8bc2-96443888fe6b}), verified
    // via PERF_REG_COUNTER_ENGLISH_NAMES on Windows 11 26200:
    //   0 = Temperature (K), 1 = % Passive Limit, 2 = Throttle Reasons, 3 = High Precision Temperature (0.1 K).
    constexpr std::size_t perfDataHeaderSize = 48;
    constexpr std::size_t perfCounterHeaderSize = 16;
    constexpr std::uint32_t perfTypeCounterset = 6;
    if (raw.size() < perfDataHeaderSize)
        return std::unexpected("PerfLib thermal data shorter than PERF_DATA_HEADER");

    std::uint32_t totalSize = readLe32(raw, 0);
    std::uint32_t numBlocks = readLe32(raw, 4);
    std::size_t limit = std::min<std::size_t>(raw.size(), totalSize);
    if (limit < perfDataHeaderSize)
        return std::unexpected("PerfLib thermal data totalSize smaller than header");

    std::vector<HardwareThermalZone> zones;
    std::size_t off = perfDataHeaderSize;
    for (std::uint32_t b = 0; b < numBlocks; ++b)
    {
        if (off + perfCounterHeaderSize > limit)
            return std::unexpected("PerfLib counter header truncated");
        std::uint32_t status = readLe32(raw, off);
        std::uint32_t type = readLe32(raw, off + 4);
        std::uint32_t blockSize = readLe32(raw, off + 8);
        if (blockSize < perfCounterHeaderSize || off + blockSize > limit)
            return std::unexpected("PerfLib counter block size out of bounds");
        std::size_t blockEnd = off + blockSize;

        if (status == 0 && type == perfTypeCounterset)
        {
            std::size_t mcOff = off + perfCounterHeaderSize;
            if (mcOff + 8 > blockEnd)
                return std::unexpected("PerfLib PERF_MULTI_COUNTERS header truncated");
            std::uint32_t mcSize = readLe32(raw, mcOff);
            std::uint32_t numCounters = readLe32(raw, mcOff + 4);
            if (mcSize < 8 || mcOff + mcSize > blockEnd ||
                numCounters > (mcSize - 8) / 4)
                return std::unexpected("PerfLib PERF_MULTI_COUNTERS size invalid");

            std::vector<std::uint32_t> counterIds(numCounters);
            for (std::uint32_t c = 0; c < numCounters; ++c)
                counterIds[c] = readLe32(raw, mcOff + 8 + static_cast<std::size_t>(c) * 4);

            std::size_t miOff = mcOff + mcSize;
            if (miOff + 8 > blockEnd)
                return std::unexpected("PerfLib PERF_MULTI_INSTANCES header truncated");
            std::uint32_t numInstances = readLe32(raw, miOff + 4);
            std::size_t ioff = miOff + 8;

            for (std::uint32_t inst = 0; inst < numInstances; ++inst)
            {
                if (ioff + 8 > blockEnd)
                    return std::unexpected("PerfLib PERF_INSTANCE_HEADER truncated");
                std::uint32_t instSize = readLe32(raw, ioff);
                if (instSize < 8 || ioff + instSize > blockEnd)
                    return std::unexpected("PerfLib PERF_INSTANCE_HEADER size invalid");
                std::string name = decodeUtf16LeToUtf8(raw.subspan(ioff + 8, instSize - 8));
                std::size_t coff = ioff + instSize;

                std::optional<std::uint32_t> tempK;
                std::optional<std::uint32_t> tempTenthK;
                std::optional<std::uint32_t> passiveLimit;
                std::optional<std::uint32_t> throttle;
                for (std::uint32_t c = 0; c < numCounters; ++c)
                {
                    if (coff + 8 > blockEnd)
                        return std::unexpected("PerfLib PERF_COUNTER_DATA header truncated");
                    std::uint32_t dataSize = readLe32(raw, coff);
                    std::uint32_t cdSize = readLe32(raw, coff + 4);
                    if (cdSize < 8 || coff + cdSize > blockEnd || dataSize > cdSize - 8)
                        return std::unexpected("PerfLib PERF_COUNTER_DATA size invalid");
                    if (dataSize >= 4)
                    {
                        std::uint32_t val = readLe32(raw, coff + 8);
                        if (counterIds[c] == 0) tempK = val;
                        else if (counterIds[c] == 1) passiveLimit = val;
                        else if (counterIds[c] == 2) throttle = val;
                        else if (counterIds[c] == 3) tempTenthK = val;
                    }
                    coff += cdSize;
                }
                ioff = coff;

                if (tempTenthK && *tempTenthK > 0)
                {
                    double c = std::round((static_cast<double>(*tempTenthK) / 10.0 - 273.15) * 100.0) / 100.0;
                    zones.push_back(HardwareThermalZone{ std::move(name), c, passiveLimit, throttle });
                }
                else if (tempK && *tempK > 0)
                {
                    double c = std::round((static_cast<double>(*tempK) - 273.15) * 100.0) / 100.0;
                    zones.push_back(HardwareThermalZone{ std::move(name), c, passiveLimit, throttle });
                }
            }
        }
        off = blockEnd;
    }
    return zones;
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include <batclass.h>
#include <powrprof.h>
#include <dxgi1_4.h>
#include <perflib.h>
#include <wlanapi.h>
#include <intrin.h>

#include <bit>

namespace
{
// Standard Windows GUIDs and DEVPROPKEYs verified from Windows SDK 10.0.22621.0 headers
// (poclass.h, winioctl.h, devpkey.h, pciprop.h) and PerfLib registration on Windows 11 26200.
// Declared locally to avoid #define INITGUID header-order collisions across SDK headers.
constexpr GUID hardwareGuidDeviceBattery = {
    0x72631e54u, 0x78A4u, 0x11d0u, { 0xbc, 0xf7, 0x00, 0xaa, 0x00, 0xb7, 0xb3, 0x2a }
};
constexpr GUID hardwareGuidDiskInterface = {
    0x53f56307u, 0xb6bfu, 0x11d0u, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b }
};
constexpr GUID hardwareGuidThermalZoneCounterSet = {
    0x52bc5412u, 0xdac2u, 0x449cu, { 0x8b, 0xc2, 0x96, 0x44, 0x38, 0x88, 0xfe, 0x6b }
};
constexpr DEVPROPKEY hardwareDevpkeyDriverVersion = {
    { 0xa8b865ddu, 0x2e3du, 0x4094u, { 0xad, 0x97, 0xe5, 0x93, 0xa7, 0x0c, 0x75, 0xd6 } }, 3
};
constexpr DEVPROPKEY hardwareDevpkeyPciCurrentLinkSpeed = {
    { 0x3ab22e31u, 0x8264u, 0x4b4eu, { 0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62 } }, 9
};
constexpr DEVPROPKEY hardwareDevpkeyPciCurrentLinkWidth = {
    { 0x3ab22e31u, 0x8264u, 0x4b4eu, { 0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62 } }, 10
};
constexpr DEVPROPKEY hardwareDevpkeyPciMaxLinkSpeed = {
    { 0x3ab22e31u, 0x8264u, 0x4b4eu, { 0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62 } }, 11
};
constexpr DEVPROPKEY hardwareDevpkeyPciMaxLinkWidth = {
    { 0x3ab22e31u, 0x8264u, 0x4b4eu, { 0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62 } }, 12
};

std::string hexValue(std::uint64_t value)
{
    char text[19];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

std::string hex16Value(std::uint16_t value)
{
    char text[7];
    std::snprintf(text, sizeof(text), "0x%04x", static_cast<unsigned int>(value));
    return text;
}

std::string luidText(const LUID& luid)
{
    char text[17];
    std::snprintf(text, sizeof(text), "%08x%08x", static_cast<unsigned int>(luid.HighPart),
                  static_cast<unsigned int>(luid.LowPart));
    return text;
}

struct SmbiosReadResult {
    std::string status = "available";
    std::optional<SmbiosData> data;
    std::string firmwareType = "unknown";
};

SmbiosReadResult readSmbios()
{
    SmbiosReadResult result;
    FIRMWARE_TYPE fw = FirmwareTypeUnknown;
    if (GetFirmwareType(&fw))
    {
        if (fw == FirmwareTypeBios) result.firmwareType = "bios";
        else if (fw == FirmwareTypeUefi) result.firmwareType = "uefi";
    }
    DWORD size = GetSystemFirmwareTable('RSMB', 0, nullptr, 0);
    if (size == 0)
    {
        result.status = "GetSystemFirmwareTable('RSMB') failed: " + std::to_string(GetLastError());
        return result;
    }
    std::vector<std::uint8_t> raw(size);
    DWORD got = GetSystemFirmwareTable('RSMB', 0, raw.data(), size);
    if (got == 0)
    {
        result.status = "GetSystemFirmwareTable('RSMB') read failed: " + std::to_string(GetLastError());
        return result;
    }
    raw.resize(got);
    auto parsed = parseSmbiosTable(raw);
    if (!parsed)
    {
        result.status = parsed.error();
        return result;
    }
    result.data = std::move(*parsed);
    return result;
}

void writeSystem(JsonWriter& json, const SmbiosReadResult& smbios)
{
    json.beginObject().key("status").string(smbios.status).key("firmwareType").string(smbios.firmwareType);
    if (smbios.data)
    {
        const SmbiosData& s = *smbios.data;
        json.key("smbiosVersion").string(s.version);
        json.key("manufacturer").string(s.manufacturer).key("product").string(s.product);
        json.key("version").string(s.systemVersion).key("sku").string(s.sku).key("family").string(s.family);
        json.key("bios").beginObject()
            .key("vendor").string(s.bios.vendor)
            .key("version").string(s.bios.version)
            .key("releaseDate").string(s.bios.releaseDate)
            .endObject();
        json.key("board").beginObject()
            .key("manufacturer").string(s.board.manufacturer)
            .key("product").string(s.board.product)
            .key("version").string(s.board.version)
            .endObject();
        json.key("chassis").beginObject()
            .key("manufacturer").string(s.chassis.manufacturer)
            .key("type").string(s.chassis.type)
            .endObject();
    }
    json.endObject();
}

// Mirrors Windows PROCESSOR_POWER_INFORMATION (not always declared in user-mode powrprof.h).
struct LocalProcessorPowerInfo {
    ULONG number;
    ULONG maxMhz;
    ULONG currentMhz;
    ULONG mhzLimit;
    ULONG maxIdleState;
    ULONG currentIdleState;
};

struct CpuClocks {
    std::string status = "available";
    std::vector<LocalProcessorPowerInfo> processors;
};

CpuClocks readCpuClocks(unsigned int logicalCount)
{
    CpuClocks result;
    if (logicalCount == 0)
    {
        result.status = "no logical processors";
        return result;
    }
    result.processors.resize(logicalCount);
    LONG st = CallNtPowerInformation(ProcessorInformation, nullptr, 0, result.processors.data(),
                                     static_cast<ULONG>(result.processors.size() * sizeof(LocalProcessorPowerInfo)));
    if (st != 0)
    {
        result.processors.clear();
        result.status = "CallNtPowerInformation(ProcessorInformation) failed: " + std::to_string(st);
    }
    return result;
}

void writeCpuClocks(JsonWriter& json, const CpuClocks& clocks)
{
    json.beginObject().key("status").string(clocks.status);
    if (!clocks.processors.empty())
    {
        ULONG maxMhz = 0, currentMhz = 0, limitMhz = 0;
        for (const auto& p : clocks.processors)
        {
            maxMhz = std::max(maxMhz, p.maxMhz);
            currentMhz = std::max(currentMhz, p.currentMhz);
            limitMhz = std::max(limitMhz, p.mhzLimit);
        }
        json.key("maxMhz").integer(maxMhz).key("currentMhz").integer(currentMhz).key("limitMhz").integer(limitMhz);
    }
    json.key("perProcessor").beginArray();
    for (const auto& p : clocks.processors)
    {
        json.beginObject()
            .key("number").integer(p.number)
            .key("maxMhz").integer(p.maxMhz)
            .key("currentMhz").integer(p.currentMhz)
            .key("limitMhz").integer(p.mhzLimit)
            .key("currentIdleState").integer(p.currentIdleState)
            .key("maxIdleState").integer(p.maxIdleState)
            .endObject();
    }
    json.endArray().endObject();
}

using Masks = std::vector<GROUP_AFFINITY>;

// The first count of masks. masks: Windows' variable-length array inside a topology record.
Masks copyMasks(const GROUP_AFFINITY* masks, WORD count)
{
    return Masks(masks, masks + count);
}

struct Core {
    unsigned int id;
    unsigned int efficiencyClass;
    bool smt;
    Masks masks;
};

struct Node {
    DWORD id;
    Masks masks;
    std::optional<ULONGLONG> availableMemoryBytes;
};

struct Cache {
    unsigned int level;
    const char* type;
    DWORD sizeBytes;
    unsigned int lineBytes;
    unsigned int ways; // a fully associative cache has sizeBytes / lineBytes; 0 when Windows says none
    Masks masks;
};

struct Group {
    WORD id;
    KAFFINITY mask;
};

struct Topology
{
    std::vector<Group> groups;
    std::vector<Masks> packages;
    std::vector<Core> cores;
    std::vector<Node> nodes;
    std::vector<Cache> caches;
    unsigned int logical = 0;
    unsigned int physical = 0;
};

// Writes masks as an array of {"group","mask"}. json: the writer, with a value due.
void writeMasks(JsonWriter& json, const Masks& masks)
{
    json.beginArray();
    for (const GROUP_AFFINITY& mask : masks)
        json.beginObject().key("group").integer(mask.Group).key("mask").string(hexValue(mask.Mask)).endObject();
    json.endArray();
}

bool readTopology(Topology& topology, std::string& error)
{
    DWORD bytes = 0;
    if (GetLogicalProcessorInformationEx(RelationAll, nullptr, &bytes) || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
    {
        error = "GetLogicalProcessorInformationEx size failed: " + std::to_string(GetLastError());
        return false;
    }
    std::vector<unsigned char> data(bytes);
    if (!GetLogicalProcessorInformationEx(RelationAll, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.data()), &bytes))
    {
        error = "GetLogicalProcessorInformationEx failed: " + std::to_string(GetLastError());
        return false;
    }
    for (DWORD offset = 0; offset < bytes;)
    {
        if (bytes - offset < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor))
        {
            error = "Invalid processor topology record";
            return false;
        }
        auto* entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(data.data() + offset);
        if (entry->Size < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor) || entry->Size > bytes - offset)
        {
            error = "Invalid processor topology record";
            return false;
        }
        switch (entry->Relationship)
        {
        case RelationProcessorPackage:
            if (entry->Size < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor.GroupMask) ||
                entry->Processor.GroupCount == 0 ||
                entry->Processor.GroupCount > (entry->Size - offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor.GroupMask)) /
                                                  sizeof(GROUP_AFFINITY))
            {
                error = "Invalid processor package record";
                return false;
            }
            topology.packages.push_back(copyMasks(entry->Processor.GroupMask, entry->Processor.GroupCount));
            break;
        case RelationProcessorCore:
        {
            if (entry->Size < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor.GroupMask) ||
                entry->Processor.GroupCount == 0 ||
                entry->Processor.GroupCount > (entry->Size - offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor.GroupMask)) /
                                                  sizeof(GROUP_AFFINITY))
            {
                error = "Invalid processor core record";
                return false;
            }
            ++topology.physical;
            topology.cores.push_back(Core{ topology.physical - 1, entry->Processor.EfficiencyClass,
                                           (entry->Processor.Flags & LTP_PC_SMT) != 0,
                                           copyMasks(entry->Processor.GroupMask, entry->Processor.GroupCount) });
            break;
        }
        case RelationNumaNode:
        case RelationNumaNodeEx:
        {
            if (entry->Size < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, NumaNode.GroupMasks))
            {
                error = "Invalid NUMA node record";
                return false;
            }
            WORD count = entry->NumaNode.GroupCount ? entry->NumaNode.GroupCount : 1;
            if (count > (entry->Size - offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, NumaNode.GroupMasks)) /
                            sizeof(GROUP_AFFINITY))
            {
                error = "Invalid NUMA node group masks";
                return false;
            }
            ULONGLONG available = 0;
            bool known = entry->NumaNode.NodeNumber <= USHRT_MAX &&
                         GetNumaAvailableMemoryNodeEx(static_cast<USHORT>(entry->NumaNode.NodeNumber), &available);
            topology.nodes.push_back(Node{ entry->NumaNode.NodeNumber, copyMasks(entry->NumaNode.GroupMasks, count),
                                           known ? std::optional<ULONGLONG>(available) : std::nullopt });
            break;
        }
        case RelationCache:
        {
            if (entry->Size < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Cache.GroupMask))
            {
                error = "Invalid processor cache record";
                return false;
            }
            const CACHE_RELATIONSHIP& cache = entry->Cache;
            WORD count = cache.GroupCount ? cache.GroupCount : 1;
            if (count > (entry->Size - offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Cache.GroupMask)) /
                            sizeof(GROUP_AFFINITY))
            {
                error = "Invalid processor cache group masks";
                return false;
            }
            const unsigned int ways = cache.Associativity != CACHE_FULLY_ASSOCIATIVE ? cache.Associativity
                                      : cache.LineSize != 0                          ? cache.CacheSize / cache.LineSize
                                                                                     : 0;
            topology.caches.push_back(Cache{ cache.Level,
                                             cache.Type == CacheData          ? "data"
                                             : cache.Type == CacheInstruction ? "instruction"
                                             : cache.Type == CacheUnified     ? "unified"
                                                                              : "other",
                                             cache.CacheSize, cache.LineSize, ways, copyMasks(cache.GroupMasks, count) });
            break;
        }
        case RelationGroup:
            if (entry->Size < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Group.GroupInfo) ||
                entry->Group.ActiveGroupCount == 0 ||
                entry->Group.ActiveGroupCount > (entry->Size - offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Group.GroupInfo)) /
                                                    sizeof(PROCESSOR_GROUP_INFO))
            {
                error = "Invalid processor group record";
                return false;
            }
            for (WORD index = 0; index < entry->Group.ActiveGroupCount; ++index)
            {
                const PROCESSOR_GROUP_INFO& group = entry->Group.GroupInfo[index];
                topology.logical += std::popcount(static_cast<std::uint64_t>(group.ActiveProcessorMask));
                topology.groups.push_back(Group{ index, group.ActiveProcessorMask });
            }
            break;
        default: break;
        }
        offset += entry->Size;
    }
    return true;
}

// Writes the topology's groups, packages, cores, numaNodes and caches as members of the open
// object, in that order. json: the writer, inside an object.
void writeTopology(JsonWriter& json, const Topology& topology)
{
    json.key("groups").beginArray();
    for (const Group& group : topology.groups)
        json.beginObject().key("id").integer(group.id).key("mask").string(hexValue(group.mask)).endObject();
    json.endArray();
    json.key("packages").beginArray();
    for (const Masks& masks : topology.packages) {
        json.beginObject().key("masks");
        writeMasks(json, masks);
        json.endObject();
    }
    json.endArray();
    json.key("cores").beginArray();
    for (const Core& core : topology.cores) {
        json.beginObject().key("id").integer(core.id).key("efficiencyClass").integer(core.efficiencyClass);
        json.key("smt").boolean(core.smt).key("masks");
        writeMasks(json, core.masks);
        json.endObject();
    }
    json.endArray();
    json.key("numaNodes").beginArray();
    for (const Node& node : topology.nodes) {
        json.beginObject().key("id").integer(node.id).key("masks");
        writeMasks(json, node.masks);
        json.key("availableMemoryBytes");
        if (node.availableMemoryBytes)
            json.integer(*node.availableMemoryBytes);
        else
            json.null();
        json.endObject();
    }
    json.endArray();
    json.key("caches").beginArray();
    for (const Cache& cache : topology.caches) {
        json.beginObject().key("level").integer(cache.level).key("type").string(cache.type);
        json.key("sizeBytes").integer(cache.sizeBytes).key("lineBytes").integer(cache.lineBytes).key("ways").integer(cache.ways);
        json.key("masks");
        writeMasks(json, cache.masks);
        json.endObject();
    }
    json.endArray();
}

// Writes the CPU's brand, vendor, family, model, stepping, usable instruction sets, optional
// SMBIOS socket, and per-CPU clocks as an object. json: the writer, with a value due.
void writeCpu(JsonWriter& json, const SmbiosReadResult& smbios, const CpuClocks& clocks)
{
    int info[4] = {};
    __cpuid(info, 0);
    unsigned int maxLeaf = static_cast<unsigned int>(info[0]);
    char vendorText[13] = {};
    std::memcpy(vendorText, &info[1], 4);
    std::memcpy(vendorText + 4, &info[3], 4);
    std::memcpy(vendorText + 8, &info[2], 4);
    __cpuid(info, 0x80000000);
    unsigned int maxExtended = static_cast<unsigned int>(info[0]);
    std::string brand;
    if (maxExtended >= 0x80000004u)
    {
        char text[49] = {};
        for (int leaf = 0; leaf < 3; ++leaf)
        {
            __cpuid(info, static_cast<int>(0x80000002u + static_cast<unsigned int>(leaf)));
            std::memcpy(text + leaf * 16, info, 16);
        }
        brand = text;
        brand.erase(0, brand.find_first_not_of(' '));
    }
    std::vector<const char*> features;
    unsigned int family = 0;
    unsigned int model = 0;
    unsigned int stepping = 0;
    if (maxLeaf >= 1)
    {
        __cpuid(info, 1);
        unsigned int signature = static_cast<unsigned int>(info[0]);
        family = (signature >> 8) & 15;
        model = (signature >> 4) & 15;
        stepping = signature & 15;
        if (family == 6 || family == 15) model += ((signature >> 16) & 15) << 4;
        if (family == 15) family += (signature >> 20) & 255;
        unsigned int ecx = static_cast<unsigned int>(info[2]);
        unsigned int edx = static_cast<unsigned int>(info[3]);
        bool avxState = (ecx & (1u << 27)) && (ecx & (1u << 28)) && (_xgetbv(0) & 6) == 6;
        if (edx & (1u << 26)) features.push_back("sse2");
        if (ecx & (1u << 1)) features.push_back("pclmulqdq");
        if (ecx & (1u << 0)) features.push_back("sse3");
        if (ecx & (1u << 9)) features.push_back("ssse3");
        if (ecx & (1u << 19)) features.push_back("sse4.1");
        if (ecx & (1u << 20)) features.push_back("sse4.2");
        if (ecx & (1u << 23)) features.push_back("popcnt");
        if (ecx & (1u << 25)) features.push_back("aes");
        if (ecx & (1u << 30)) features.push_back("rdrand");
        if (avxState) features.push_back("avx");
        if (avxState && (ecx & (1u << 12))) features.push_back("fma");
        if (avxState && (ecx & (1u << 29))) features.push_back("f16c");
        if (maxLeaf >= 7)
        {
            bool avx512State = avxState && (_xgetbv(0) & 0xe0) == 0xe0;
            __cpuidex(info, 7, 0);
            unsigned int ebx = static_cast<unsigned int>(info[1]);
            if (ebx & (1u << 3)) features.push_back("bmi1");
            if (ebx & (1u << 8)) features.push_back("bmi2");
            if (ebx & (1u << 18)) features.push_back("rdseed");
            if (ebx & (1u << 29)) features.push_back("sha");
            if (avxState && (ebx & (1u << 5))) features.push_back("avx2");
            if (avx512State && (ebx & (1u << 16))) features.push_back("avx512f");
            if (avx512State && (ebx & (1u << 17))) features.push_back("avx512dq");
            if (avx512State && (ebx & (1u << 30))) features.push_back("avx512bw");
            if (avx512State && (ebx & (1u << 31))) features.push_back("avx512vl");
        }
    }
    if (maxExtended >= 0x80000001u)
    {
        __cpuid(info, static_cast<int>(0x80000001u));
        if (static_cast<unsigned int>(info[2]) & (1u << 5)) features.push_back("lzcnt");
    }
    json.beginObject().key("brand").string(brand).key("vendor").string(vendorText);
    json.key("family").integer(family).key("model").integer(model).key("stepping").integer(stepping);
    json.key("usableInstructions").beginArray();
    for (const char* feature : features)
        json.string(feature);
    json.endArray();
    json.key("socket");
    if (smbios.data && !smbios.data->processorSocket.empty())
        json.string(smbios.data->processorSocket);
    else
        json.null();
    json.key("clocks");
    writeCpuClocks(json, clocks);
    json.endObject();
}

// One adapter DXGI listed; described is false when GetDesc1 failed, leaving the rest unset.
struct DxgiAdapter {
    UINT index;
    bool described;
    std::string name;
    bool software;
    UINT vendorId;
    UINT deviceId;
    SIZE_T dedicatedVideoMemoryBytes;
    SIZE_T sharedSystemMemoryBytes;
    std::optional<UINT64> localMemoryBudgetBytes;
    std::optional<UINT64> localMemoryUsageBytes;
    std::optional<UINT64> nonLocalMemoryBudgetBytes;
    std::optional<UINT64> nonLocalMemoryUsageBytes;
    std::string luid;
};

struct DxgiAdapters
{
    std::vector<DxgiAdapter> rows;
    std::vector<std::pair<std::string, UINT>> luids;
    std::string status = "available";
};

DxgiAdapters readDxgi()
{
    DxgiAdapters result;
    HMODULE library = LoadLibraryW(L"dxgi.dll");
    if (!library)
        result.status = "dxgi.dll unavailable";
    else
    {
        using Factory = HRESULT(WINAPI*)(REFIID, void**);
        auto create = reinterpret_cast<Factory>(GetProcAddress(library, "CreateDXGIFactory1"));
        IDXGIFactory1* factory = nullptr;
        if (!create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
            result.status = "DXGI factory unavailable";
        else
        {
            for (UINT index = 0;; ++index)
            {
                IDXGIAdapter1* adapter = nullptr;
                HRESULT hr = factory->EnumAdapters1(index, &adapter);
                if (hr == DXGI_ERROR_NOT_FOUND) break;
                if (FAILED(hr)) { result.status = "DXGI enumeration failed"; break; }
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc)))
                {
                    std::string luid = luidText(desc.AdapterLuid);
                    result.luids.emplace_back(luid, index);
                    DxgiAdapter row{ index, true, utf16ToUtf8(desc.Description),
                                     (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0, desc.VendorId,
                                     desc.DeviceId, desc.DedicatedVideoMemory, desc.SharedSystemMemory,
                                     std::nullopt, std::nullopt, std::nullopt, std::nullopt, luid };
                    IDXGIAdapter3* adapter3 = nullptr;
                    if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3)
                    {
                        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
                        if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)))
                        {
                            row.localMemoryBudgetBytes = local.Budget;
                            row.localMemoryUsageBytes = local.CurrentUsage;
                        }
                        if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal)))
                        {
                            row.nonLocalMemoryBudgetBytes = nonLocal.Budget;
                            row.nonLocalMemoryUsageBytes = nonLocal.CurrentUsage;
                        }
                        adapter3->Release();
                    }
                    result.rows.push_back(std::move(row));
                }
                else
                {
                    result.status = "Some DXGI adapter descriptions unavailable";
                    result.rows.push_back(DxgiAdapter{ index, false, {}, false, 0, 0, 0, 0,
                                                       std::nullopt, std::nullopt, std::nullopt, std::nullopt, {} });
                }
                adapter->Release();
            }
            factory->Release();
        }
        FreeLibrary(library);
    }
    return result;
}

// Writes {"status","adapters"}. json: the writer, with a value due.
void writeDxgi(JsonWriter& json, const DxgiAdapters& dxgi)
{
    auto writeOptU64 = [&](std::string_view key, const std::optional<UINT64>& value) {
        json.key(key);
        if (value) json.integer(*value);
        else json.null();
    };
    json.beginObject().key("status").string(dxgi.status).key("adapters").beginArray();
    for (const DxgiAdapter& adapter : dxgi.rows) {
        json.beginObject().key("index").integer(adapter.index);
        if (adapter.described) {
            json.key("name").string(adapter.name).key("software").boolean(adapter.software);
            json.key("vendorId").integer(adapter.vendorId).key("deviceId").integer(adapter.deviceId);
            json.key("dedicatedVideoMemoryBytes").integer(adapter.dedicatedVideoMemoryBytes);
            json.key("sharedSystemMemoryBytes").integer(adapter.sharedSystemMemoryBytes);
            writeOptU64("localMemoryBudgetBytes", adapter.localMemoryBudgetBytes);
            writeOptU64("localMemoryUsageBytes", adapter.localMemoryUsageBytes);
            writeOptU64("nonLocalMemoryBudgetBytes", adapter.nonLocalMemoryBudgetBytes);
            writeOptU64("nonLocalMemoryUsageBytes", adapter.nonLocalMemoryUsageBytes);
            json.key("luid").string(adapter.luid);
        } else
            json.key("error").string("GetDesc1 failed");
        json.endObject();
    }
    json.endArray().endObject();
}

// One CUDA device; failed is true when a property query failed, leaving the rest unset.
struct CudaDevice {
    int ordinal;
    bool failed;
    std::string name;
    std::size_t totalMemoryBytes;
    std::optional<UINT> dxgiIndex;
    const char* driverMode; // "TCC", "WDDM" or null when the driver did not say
};

struct CudaDevices {
    std::string status;
    std::vector<CudaDevice> devices;
};

CudaDevices readCuda(const DxgiAdapters& dxgi)
{
    constexpr int tccDriverAttribute = 35;
    HMODULE library = LoadLibraryW(L"nvcuda.dll");
    if (!library) return CudaDevices{ "nvcuda.dll unavailable", {} };
    using Init = int(WINAPI*)(unsigned int);
    using Count = int(WINAPI*)(int*);
    using Device = int(WINAPI*)(int*, int);
    using Name = int(WINAPI*)(char*, int, int);
    using TotalMemory = int(WINAPI*)(std::size_t*, int);
    using DeviceLuid = int(WINAPI*)(char*, unsigned int*, int);
    using Attribute = int(WINAPI*)(int*, int, int);
    auto init = reinterpret_cast<Init>(GetProcAddress(library, "cuInit"));
    auto count = reinterpret_cast<Count>(GetProcAddress(library, "cuDeviceGetCount"));
    auto device = reinterpret_cast<Device>(GetProcAddress(library, "cuDeviceGet"));
    auto name = reinterpret_cast<Name>(GetProcAddress(library, "cuDeviceGetName"));
    auto memory = reinterpret_cast<TotalMemory>(GetProcAddress(library, "cuDeviceTotalMem_v2"));
    auto luid = reinterpret_cast<DeviceLuid>(GetProcAddress(library, "cuDeviceGetLuid"));
    auto attribute = reinterpret_cast<Attribute>(GetProcAddress(library, "cuDeviceGetAttribute"));
    CudaDevices result{ "available", {} };
    int number = 0;
    if (!init || !count || !device || !name || !memory)
        result.status = "CUDA driver entry points unavailable";
    else if (int error = init(0); error != 0)
        result.status = "cuInit failed: " + std::to_string(error);
    else if (int error = count(&number); error != 0)
        result.status = "cuDeviceGetCount failed: " + std::to_string(error);
    else
    {
        for (int index = 0; index < number; ++index)
        {
            char deviceName[256] = {};
            std::size_t bytes = 0;
            int handle = 0;
            if (device(&handle, index) != 0 || name(deviceName, sizeof(deviceName), handle) != 0 ||
                memory(&bytes, handle) != 0)
            {
                result.status = "Some CUDA device properties unavailable";
                result.devices.push_back(CudaDevice{ index, true, {}, 0, std::nullopt, nullptr });
                continue;
            }
            char deviceLuid[8] = {};
            unsigned int nodeMask = 0;
            std::optional<UINT> matched;
            if (luid && luid(deviceLuid, &nodeMask, handle) == 0)
            {
                LUID value{};
                std::memcpy(&value, deviceLuid, sizeof(value));
                std::string key = luidText(value);
                for (const auto& [adapterLuid, adapterIndex] : dxgi.luids)
                    if (adapterLuid == key) matched = adapterIndex;
            }
            int tcc = -1;
            const char* mode = nullptr;
            if (attribute && attribute(&tcc, tccDriverAttribute, handle) == 0 && (tcc == 0 || tcc == 1))
                mode = tcc ? "TCC" : "WDDM";
            result.devices.push_back(CudaDevice{ index, false, deviceName, bytes, matched, mode });
        }
    }
    FreeLibrary(library);
    return result;
}

// Writes {"status","devices"}. json: the writer, with a value due.
void writeCuda(JsonWriter& json, const CudaDevices& cuda)
{
    json.beginObject().key("status").string(cuda.status).key("devices").beginArray();
    for (const CudaDevice& device : cuda.devices) {
        json.beginObject().key("ordinal").integer(device.ordinal);
        if (device.failed)
            json.key("error").string("CUDA device query failed");
        else {
            json.key("name").string(device.name).key("totalMemoryBytes").integer(device.totalMemoryBytes);
            json.key("dxgiIndex");
            if (device.dxgiIndex)
                json.integer(*device.dxgiIndex);
            else
                json.null();
            json.key("driverMode");
            if (device.driverMode)
                json.string(device.driverMode);
            else
                json.null();
        }
        json.endObject();
    }
    json.endArray().endObject();
}

void writeMemory(JsonWriter& json, const MEMORYSTATUSEX& memory, const SmbiosReadResult& smbios)
{
    json.beginObject().key("totalPhysicalBytes").integer(memory.ullTotalPhys);
    json.key("availablePhysicalBytes").integer(memory.ullAvailPhys);
    json.key("array").beginObject();
    if (smbios.data && smbios.data->memoryArray.present)
    {
        const auto& arr = smbios.data->memoryArray;
        json.key("status").string("available")
            .key("slots").integer(arr.slots)
            .key("maxCapacityBytes").integer(arr.maxCapacityBytes)
            .key("ecc").string(arr.ecc);
    }
    else
        json.key("status").string(smbios.data ? "SMBIOS Type 16 unavailable" : smbios.status);
    json.endObject();

    json.key("dimms").beginArray();
    if (smbios.data)
    {
        for (const SmbiosDimm& d : smbios.data->dimms)
        {
            json.beginObject()
                .key("locator").string(d.locator)
                .key("bank").string(d.bank)
                .key("populated").boolean(d.populated)
                .key("sizeBytes");
            if (d.sizeBytes) json.integer(*d.sizeBytes);
            else json.null();
            json.key("type").string(d.type)
                .key("formFactor").string(d.formFactor)
                .key("speedMtps");
            if (d.speedMtps) json.integer(*d.speedMtps);
            else json.null();
            json.key("configuredSpeedMtps");
            if (d.configuredSpeedMtps) json.integer(*d.configuredSpeedMtps);
            else json.null();
            json.key("manufacturer").string(d.manufacturer)
                .key("partNumber").string(d.partNumber)
                .endObject();
        }
    }
    json.endArray().endObject();
}

std::string displayOutputTechnologyName(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech)
{
    switch (tech)
    {
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HD15: return "vga";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_SVIDEO: return "svideo";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_COMPOSITE_VIDEO: return "composite";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_COMPONENT_VIDEO: return "component";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI: return "dvi";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI: return "hdmi";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS: return "lvds";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL: return "displayport";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED: return "edp";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EXTERNAL: return "udi";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED: return "udi_embedded";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_MIRACAST: return "miracast";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED: return "indirect_wired";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL: return "internal";
    default: return "other(" + std::to_string(static_cast<unsigned int>(tech)) + ")";
    }
}

struct HardwareDisplay {
    UINT32 index = 0;
    std::string name;
    std::string edidManufacturer;
    std::string edidProductCode;
    std::string outputTechnology;
    UINT32 width = 0;
    UINT32 height = 0;
    std::optional<UINT32> preferredWidth;
    std::optional<UINT32> preferredHeight;
    std::optional<double> refreshHz;
    std::optional<UINT32> bitsPerChannel;
    std::optional<bool> hdrSupported;
    std::optional<bool> hdrEnabled;
    std::string adapterLuid;
};

struct DisplaysReport {
    std::string status = "available";
    std::vector<HardwareDisplay> displays;
};

DisplaysReport readDisplays()
{
    DisplaysReport result;
    UINT32 numPaths = 0, numModes = 0;
    LONG st = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes);
    if (st != ERROR_SUCCESS)
    {
        result.status = "GetDisplayConfigBufferSizes failed: " + std::to_string(st);
        return result;
    }
    if (numPaths == 0)
        return result;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
    st = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr);
    if (st != ERROR_SUCCESS)
    {
        result.status = "QueryDisplayConfig failed: " + std::to_string(st);
        return result;
    }
    for (UINT32 i = 0; i < numPaths; ++i)
    {
        HardwareDisplay disp;
        disp.index = i;
        disp.outputTechnology = displayOutputTechnologyName(paths[i].targetInfo.outputTechnology);
        disp.adapterLuid = luidText(paths[i].targetInfo.adapterId);
        if (paths[i].targetInfo.refreshRate.Denominator != 0)
        {
            double hz = static_cast<double>(paths[i].targetInfo.refreshRate.Numerator) /
                        static_cast<double>(paths[i].targetInfo.refreshRate.Denominator);
            disp.refreshHz = std::round(hz * 100.0) / 100.0;
        }
        UINT32 modeIdx = paths[i].sourceInfo.modeInfoIdx;
        if (modeIdx < numModes && modes[modeIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            disp.width = modes[modeIdx].sourceMode.width;
            disp.height = modes[modeIdx].sourceMode.height;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME targetName{};
        targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        targetName.header.size = sizeof(targetName);
        targetName.header.adapterId = paths[i].targetInfo.adapterId;
        targetName.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&targetName.header) == ERROR_SUCCESS)
        {
            disp.name = utf16ToUtf8(targetName.monitorFriendlyDeviceName);
            disp.edidManufacturer = decodeEdidManufacturer(targetName.edidManufactureId);
            if (targetName.edidProductCodeId != 0)
                disp.edidProductCode = hex16Value(targetName.edidProductCodeId);
        }
        DISPLAYCONFIG_TARGET_PREFERRED_MODE preferred{};
        preferred.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
        preferred.header.size = sizeof(preferred);
        preferred.header.adapterId = paths[i].targetInfo.adapterId;
        preferred.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&preferred.header) == ERROR_SUCCESS && preferred.width > 0 && preferred.height > 0)
        {
            disp.preferredWidth = preferred.width;
            disp.preferredHeight = preferred.height;
        }
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{};
        color.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        color.header.size = sizeof(color);
        color.header.adapterId = paths[i].targetInfo.adapterId;
        color.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&color.header) == ERROR_SUCCESS)
        {
            disp.hdrSupported = color.advancedColorSupported != 0;
            disp.hdrEnabled = color.advancedColorEnabled != 0;
            disp.bitsPerChannel = color.bitsPerColorChannel;
        }
        result.displays.push_back(std::move(disp));
    }
    return result;
}

void writeDisplays(JsonWriter& json, const DisplaysReport& report)
{
    json.beginObject().key("status").string(report.status).key("displays").beginArray();
    for (const auto& d : report.displays)
    {
        json.beginObject()
            .key("index").integer(d.index)
            .key("name").string(d.name)
            .key("edidManufacturer").string(d.edidManufacturer)
            .key("edidProductCode").string(d.edidProductCode)
            .key("outputTechnology").string(d.outputTechnology)
            .key("width").integer(d.width)
            .key("height").integer(d.height)
            .key("preferredWidth");
        if (d.preferredWidth) json.integer(*d.preferredWidth); else json.null();
        json.key("preferredHeight");
        if (d.preferredHeight) json.integer(*d.preferredHeight); else json.null();
        json.key("refreshHz");
        if (d.refreshHz) json.number(*d.refreshHz, 2); else json.null();
        json.key("bitsPerChannel");
        if (d.bitsPerChannel) json.integer(*d.bitsPerChannel); else json.null();
        json.key("hdrSupported");
        if (d.hdrSupported) json.boolean(*d.hdrSupported); else json.null();
        json.key("hdrEnabled");
        if (d.hdrEnabled) json.boolean(*d.hdrEnabled); else json.null();
        json.key("adapterLuid").string(d.adapterLuid).endObject();
    }
    json.endArray().endObject();
}

struct HardwareBattery {
    std::string name;
    std::string manufacturer;
    std::string chemistry;
    bool charging = false;
    bool discharging = false;
    std::optional<ULONG> designCapacityMwh;
    std::optional<ULONG> fullChargedCapacityMwh;
    std::optional<double> healthPercent;
    std::optional<ULONG> remainingCapacityMwh;
    std::optional<ULONG> cycleCount;
    std::optional<ULONG> voltageMv;
    std::optional<LONG> rateMw;
};

struct PowerReport {
    std::string status = "available";
    std::optional<bool> acOnline;
    std::optional<std::string> powerPlan;
    std::optional<unsigned int> batteryPercent;
    std::optional<ULONG> estimatedRuntimeSeconds;
    std::vector<HardwareBattery> batteries;
};

PowerReport readPower()
{
    PowerReport result;
    SYSTEM_POWER_STATUS sps{};
    if (GetSystemPowerStatus(&sps))
    {
        if (sps.ACLineStatus == 0) result.acOnline = false;
        else if (sps.ACLineStatus == 1) result.acOnline = true;
        if (sps.BatteryLifePercent <= 100) result.batteryPercent = sps.BatteryLifePercent;
        if (sps.BatteryLifeTime != 0xFFFFFFFFu) result.estimatedRuntimeSeconds = sps.BatteryLifeTime;
    }
    else
        result.status = "GetSystemPowerStatus failed";

    GUID* activeScheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &activeScheme) == ERROR_SUCCESS && activeScheme)
    {
        DWORD nameBytes = 0;
        if (PowerReadFriendlyName(nullptr, activeScheme, nullptr, nullptr, nullptr, &nameBytes) == ERROR_SUCCESS && nameBytes > 0)
        {
            std::vector<std::uint8_t> buf(nameBytes);
            if (PowerReadFriendlyName(nullptr, activeScheme, nullptr, nullptr, buf.data(), &nameBytes) == ERROR_SUCCESS)
                result.powerPlan = utf16ToUtf8(reinterpret_cast<const wchar_t*>(buf.data()));
        }
        LocalFree(activeScheme);
    }

    ULONG listLen = 0;
    GUID batGuid = hardwareGuidDeviceBattery;
    if (CM_Get_Device_Interface_List_SizeW(&listLen, &batGuid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS && listLen > 1)
    {
        std::vector<wchar_t> list(listLen);
        if (CM_Get_Device_Interface_ListW(&batGuid, nullptr, list.data(), listLen, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS)
        {
            for (const wchar_t* dev = list.data(); *dev; dev += std::wcslen(dev) + 1)
            {
                HANDLE h = CreateFileW(dev, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                if (h == INVALID_HANDLE_VALUE)
                    h = CreateFileW(dev, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                if (h == INVALID_HANDLE_VALUE)
                    continue;
                ULONG tag = 0, wait = 0, ret = 0;
                if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_TAG, &wait, sizeof(wait), &tag, sizeof(tag), &ret, nullptr) && tag != 0)
                {
                    HardwareBattery bat;
                    BATTERY_QUERY_INFORMATION bqi{};
                    bqi.BatteryTag = tag;
                    bqi.InformationLevel = BatteryInformation;
                    BATTERY_INFORMATION bi{};
                    if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_INFORMATION, &bqi, sizeof(bqi), &bi, sizeof(bi), &ret, nullptr))
                    {
                        char chem[5] = {};
                        std::memcpy(chem, bi.Chemistry, 4);
                        bat.chemistry = trimCopy(chem);
                        if (bi.DesignedCapacity != 0) bat.designCapacityMwh = bi.DesignedCapacity;
                        if (bi.FullChargedCapacity != 0) bat.fullChargedCapacityMwh = bi.FullChargedCapacity;
                        bat.healthPercent = batteryHealthPercent(bi.FullChargedCapacity, bi.DesignedCapacity);
                        bat.cycleCount = bi.CycleCount;
                    }
                    bqi.InformationLevel = BatteryDeviceName;
                    wchar_t nameBuf[128] = {};
                    if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_INFORMATION, &bqi, sizeof(bqi), nameBuf, sizeof(nameBuf), &ret, nullptr))
                        bat.name = trimCopy(utf16ToUtf8(nameBuf));
                    bqi.InformationLevel = BatteryManufactureName;
                    wchar_t mfgBuf[128] = {};
                    if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_INFORMATION, &bqi, sizeof(bqi), mfgBuf, sizeof(mfgBuf), &ret, nullptr))
                        bat.manufacturer = trimCopy(utf16ToUtf8(mfgBuf));

                    BATTERY_WAIT_STATUS bws{};
                    bws.BatteryTag = tag;
                    BATTERY_STATUS bs{};
                    if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_STATUS, &bws, sizeof(bws), &bs, sizeof(bs), &ret, nullptr))
                    {
                        bat.charging = (bs.PowerState & BATTERY_CHARGING) != 0;
                        bat.discharging = (bs.PowerState & BATTERY_DISCHARGING) != 0;
                        if (bs.Capacity != BATTERY_UNKNOWN_CAPACITY) bat.remainingCapacityMwh = bs.Capacity;
                        if (bs.Voltage != BATTERY_UNKNOWN_VOLTAGE) bat.voltageMv = bs.Voltage;
                        if (static_cast<ULONG>(bs.Rate) != BATTERY_UNKNOWN_RATE) bat.rateMw = static_cast<LONG>(bs.Rate);
                    }
                    result.batteries.push_back(std::move(bat));
                }
                CloseHandle(h);
            }
        }
    }
    return result;
}

void writePower(JsonWriter& json, const PowerReport& power)
{
    json.beginObject().key("status").string(power.status).key("acOnline");
    if (power.acOnline) json.boolean(*power.acOnline); else json.null();
    json.key("powerPlan");
    if (power.powerPlan) json.string(*power.powerPlan); else json.null();
    json.key("batteryPercent");
    if (power.batteryPercent) json.integer(*power.batteryPercent); else json.null();
    json.key("estimatedRuntimeSeconds");
    if (power.estimatedRuntimeSeconds) json.integer(*power.estimatedRuntimeSeconds); else json.null();
    json.key("batteries").beginArray();
    for (const auto& b : power.batteries)
    {
        json.beginObject()
            .key("name").string(b.name)
            .key("manufacturer").string(b.manufacturer)
            .key("chemistry").string(b.chemistry)
            .key("charging").boolean(b.charging)
            .key("discharging").boolean(b.discharging)
            .key("designCapacityMwh");
        if (b.designCapacityMwh) json.integer(*b.designCapacityMwh); else json.null();
        json.key("fullChargedCapacityMwh");
        if (b.fullChargedCapacityMwh) json.integer(*b.fullChargedCapacityMwh); else json.null();
        json.key("healthPercent");
        if (b.healthPercent) json.number(*b.healthPercent, 1); else json.null();
        json.key("remainingCapacityMwh");
        if (b.remainingCapacityMwh) json.integer(*b.remainingCapacityMwh); else json.null();
        json.key("cycleCount");
        if (b.cycleCount) json.integer(*b.cycleCount); else json.null();
        json.key("voltageMv");
        if (b.voltageMv) json.integer(*b.voltageMv); else json.null();
        json.key("rateMw");
        if (b.rateMw) json.integer(*b.rateMw); else json.null();
        json.endObject();
    }
    json.endArray().endObject();
}

std::string storageBusTypeName(STORAGE_BUS_TYPE bus)
{
    switch (bus)
    {
    case BusTypeScsi: return "scsi";
    case BusTypeAtapi: return "atapi";
    case BusTypeAta: return "ata";
    case BusType1394: return "1394";
    case BusTypeSsa: return "ssa";
    case BusTypeFibre: return "fibre";
    case BusTypeUsb: return "usb";
    case BusTypeRAID: return "raid";
    case BusTypeiScsi: return "iscsi";
    case BusTypeSas: return "sas";
    case BusTypeSata: return "sata";
    case BusTypeSd: return "sd";
    case BusTypeMmc: return "mmc";
    case BusTypeVirtual: return "virtual";
    case BusTypeFileBackedVirtual: return "file_backed_virtual";
    case BusTypeSpaces: return "spaces";
    case BusTypeNvme: return "nvme";
    case BusTypeSCM: return "scm";
    case BusTypeUfs: return "ufs";
    default: return "unknown";
    }
}

struct HardwarePartition {
    DWORD number = 0;
    std::string type;
    std::uint64_t offsetBytes = 0;
    std::uint64_t sizeBytes = 0;
};

struct HardwareDiskTemp {
    int celsius = 0;
    std::optional<int> warningCelsius;
    std::optional<int> criticalCelsius;
};

struct HardwareDisk {
    DWORD index = 0;
    std::string busType = "unknown";
    std::string vendor;
    std::string model;
    std::string firmware;
    std::string serial;
    bool removable = false;
    std::optional<std::uint64_t> sizeBytes;
    std::optional<DWORD> sectorBytes;
    std::optional<std::string> mediaType;
    std::optional<bool> trimEnabled;
    std::optional<std::string> partitionStyle;
    std::vector<HardwarePartition> partitions;
    std::optional<HardwareDiskTemp> temperature;
    std::optional<NvmeHealthLog> nvmeHealth;
};

struct HardwareVolume {
    std::vector<std::string> paths;
    std::string filesystem;
    std::string label;
    std::vector<DWORD> diskNumbers;
    std::optional<std::uint64_t> totalBytes;
    std::optional<std::uint64_t> freeBytes;
};

struct StorageReport {
    std::string status = "available";
    std::vector<HardwareDisk> disks;
    std::vector<HardwareVolume> volumes;
};

StorageReport readStorage()
{
    StorageReport result;
    ULONG listLen = 0;
    GUID diskGuid = hardwareGuidDiskInterface;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(&listLen, &diskGuid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS)
        result.status = "CM_Get_Device_Interface_List_SizeW(DISK) failed: " + std::to_string(cr);
    else if (listLen > 1)
    {
        std::vector<wchar_t> list(listLen);
        if (CM_Get_Device_Interface_ListW(&diskGuid, nullptr, list.data(), listLen, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS)
        {
            for (const wchar_t* dev = list.data(); *dev; dev += std::wcslen(dev) + 1)
            {
                // dwDesiredAccess = 0 succeeds unelevated for metadata, geometry, layout, and NVMe SMART.
                HANDLE h = CreateFileW(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                if (h == INVALID_HANDLE_VALUE)
                    continue;
                HardwareDisk disk;
                DWORD ret = 0;
                STORAGE_DEVICE_NUMBER sdn{};
                if (DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn), &ret, nullptr))
                    disk.index = sdn.DeviceNumber;

                STORAGE_PROPERTY_QUERY q{};
                q.PropertyId = StorageDeviceProperty;
                q.QueryType = PropertyStandardQuery;
                std::vector<std::uint8_t> devOut(4096);
                STORAGE_BUS_TYPE rawBus = BusTypeUnknown;
                if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), devOut.data(), static_cast<DWORD>(devOut.size()), &ret, nullptr) &&
                    ret >= sizeof(STORAGE_DEVICE_DESCRIPTOR))
                {
                    const auto* d = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(devOut.data());
                    rawBus = d->BusType;
                    disk.busType = storageBusTypeName(d->BusType);
                    disk.removable = d->RemovableMedia != 0;
                    auto safeStr = [&](DWORD off) -> std::string {
                        if (off == 0 || off >= ret) return {};
                        const char* s = reinterpret_cast<const char*>(devOut.data() + off);
                        std::size_t maxLen = ret - off;
                        std::size_t n = 0;
                        while (n < maxLen && s[n] != '\0') ++n;
                        return trimCopy(std::string_view(s, n));
                    };
                    disk.vendor = safeStr(d->VendorIdOffset);
                    disk.model = safeStr(d->ProductIdOffset);
                    disk.firmware = safeStr(d->ProductRevisionOffset);
                    disk.serial = safeStr(d->SerialNumberOffset);
                }

                DISK_GEOMETRY_EX geom{};
                if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, &geom, sizeof(geom), &ret, nullptr))
                {
                    if (geom.DiskSize.QuadPart >= 0)
                        disk.sizeBytes = static_cast<std::uint64_t>(geom.DiskSize.QuadPart);
                    if (geom.Geometry.BytesPerSector > 0)
                        disk.sectorBytes = geom.Geometry.BytesPerSector;
                }

                q.PropertyId = StorageDeviceSeekPenaltyProperty;
                DEVICE_SEEK_PENALTY_DESCRIPTOR seekDesc{};
                if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &seekDesc, sizeof(seekDesc), &ret, nullptr))
                    disk.mediaType = seekDesc.IncursSeekPenalty ? "hdd" : "ssd";

                q.PropertyId = StorageDeviceTrimProperty;
                DEVICE_TRIM_DESCRIPTOR trimDesc{};
                if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &trimDesc, sizeof(trimDesc), &ret, nullptr))
                    disk.trimEnabled = trimDesc.TrimEnabled != 0;

                std::vector<std::uint8_t> layoutBuf(16384);
                if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0, layoutBuf.data(),
                                    static_cast<DWORD>(layoutBuf.size()), &ret, nullptr) &&
                    ret >= offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry))
                {
                    const auto* layout = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(layoutBuf.data());
                    if (layout->PartitionStyle == PARTITION_STYLE_GPT) disk.partitionStyle = "gpt";
                    else if (layout->PartitionStyle == PARTITION_STYLE_MBR) disk.partitionStyle = "mbr";
                    else disk.partitionStyle = "raw";
                    std::size_t maxEntries = (ret - offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) /
                                             sizeof(PARTITION_INFORMATION_EX);
                    std::size_t count = std::min<std::size_t>(layout->PartitionCount, maxEntries);
                    for (std::size_t i = 0; i < count; ++i)
                    {
                        const PARTITION_INFORMATION_EX& pe = layout->PartitionEntry[i];
                        if (pe.PartitionLength.QuadPart <= 0)
                            continue;
                        if (pe.PartitionStyle == PARTITION_STYLE_MBR && pe.Mbr.PartitionType == PARTITION_ENTRY_UNUSED)
                            continue;
                        HardwarePartition part;
                        part.number = pe.PartitionNumber;
                        part.offsetBytes = static_cast<std::uint64_t>(pe.StartingOffset.QuadPart);
                        part.sizeBytes = static_cast<std::uint64_t>(pe.PartitionLength.QuadPart);
                        if (pe.PartitionStyle == PARTITION_STYLE_GPT)
                        {
                            std::array<std::uint8_t, 16> rawGuid{};
                            std::memcpy(rawGuid.data(), &pe.Gpt.PartitionType, 16);
                            part.type = classifyPartitionGuid(rawGuid);
                        }
                        else if (pe.PartitionStyle == PARTITION_STYLE_MBR)
                        {
                            char buf[8];
                            std::snprintf(buf, sizeof(buf), "0x%02x", static_cast<unsigned int>(pe.Mbr.PartitionType));
                            part.type = buf;
                        }
                        disk.partitions.push_back(std::move(part));
                    }
                }

                q.PropertyId = StorageDeviceTemperatureProperty;
                std::vector<std::uint8_t> tempOut(1024);
                if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), tempOut.data(),
                                    static_cast<DWORD>(tempOut.size()), &ret, nullptr) &&
                    ret >= sizeof(STORAGE_TEMPERATURE_DATA_DESCRIPTOR))
                {
                    const auto* td = reinterpret_cast<const STORAGE_TEMPERATURE_DATA_DESCRIPTOR*>(tempOut.data());
                    constexpr SHORT tempNotReported = static_cast<SHORT>(STORAGE_TEMPERATURE_VALUE_NOT_REPORTED);
                    if (td->InfoCount > 0 && td->TemperatureInfo[0].Temperature != tempNotReported)
                    {
                        HardwareDiskTemp t;
                        t.celsius = td->TemperatureInfo[0].Temperature;
                        if (td->WarningTemperature != tempNotReported)
                            t.warningCelsius = td->WarningTemperature;
                        if (td->CriticalTemperature != tempNotReported)
                            t.criticalCelsius = td->CriticalTemperature;
                        disk.temperature = t;
                    }
                }

                if (rawBus == BusTypeNvme)
                {
                    std::vector<std::uint8_t> nvmeIn(offsetof(STORAGE_PROPERTY_QUERY, AdditionalParameters) +
                                                     sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA));
                    auto* nq = reinterpret_cast<STORAGE_PROPERTY_QUERY*>(nvmeIn.data());
                    nq->PropertyId = StorageDeviceProtocolSpecificProperty;
                    nq->QueryType = PropertyStandardQuery;
                    auto* proto = reinterpret_cast<STORAGE_PROTOCOL_SPECIFIC_DATA*>(nq->AdditionalParameters);
                    proto->ProtocolType = ProtocolTypeNvme;
                    proto->DataType = NVMeDataTypeLogPage;
                    proto->ProtocolDataRequestValue = 0x02; // SMART / Health Information Log
                    proto->ProtocolDataRequestSubValue = 0;
                    proto->ProtocolDataOffset = sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);
                    proto->ProtocolDataLength = 512;
                    std::vector<std::uint8_t> nvmeOut(offsetof(STORAGE_PROTOCOL_DATA_DESCRIPTOR, ProtocolSpecificData) +
                                                      sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA) + 512);
                    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, nvmeIn.data(), static_cast<DWORD>(nvmeIn.size()),
                                        nvmeOut.data(), static_cast<DWORD>(nvmeOut.size()), &ret, nullptr) &&
                        ret >= offsetof(STORAGE_PROTOCOL_DATA_DESCRIPTOR, ProtocolSpecificData) +
                                   sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA))
                    {
                        const auto* desc = reinterpret_cast<const STORAGE_PROTOCOL_DATA_DESCRIPTOR*>(nvmeOut.data());
                        std::size_t baseOff = offsetof(STORAGE_PROTOCOL_DATA_DESCRIPTOR, ProtocolSpecificData) +
                                              desc->ProtocolSpecificData.ProtocolDataOffset;
                        std::size_t logLen = desc->ProtocolSpecificData.ProtocolDataLength;
                        if (baseOff <= ret && logLen <= ret - baseOff)
                        {
                            auto parsed = parseNvmeHealthLog(std::span<const std::uint8_t>(nvmeOut.data() + baseOff, logLen));
                            if (parsed)
                                disk.nvmeHealth = *parsed;
                        }
                    }
                }

                CloseHandle(h);
                result.disks.push_back(std::move(disk));
            }
        }
    }
    std::sort(result.disks.begin(), result.disks.end(), [](const HardwareDisk& a, const HardwareDisk& b) {
        return a.index < b.index;
    });

    wchar_t volName[MAX_PATH] = {};
    HANDLE fv = FindFirstVolumeW(volName, MAX_PATH);
    if (fv != INVALID_HANDLE_VALUE)
    {
        do
        {
            HardwareVolume vol;
            std::vector<wchar_t> pathBuf(1024);
            DWORD pathLen = 0;
            if (!GetVolumePathNamesForVolumeNameW(volName, pathBuf.data(), static_cast<DWORD>(pathBuf.size()), &pathLen) &&
                GetLastError() == ERROR_MORE_DATA && pathLen > 0)
            {
                pathBuf.resize(pathLen);
                GetVolumePathNamesForVolumeNameW(volName, pathBuf.data(), pathLen, &pathLen);
            }
            for (const wchar_t* p = pathBuf.data(); p && *p; p += std::wcslen(p) + 1)
                vol.paths.push_back(utf16ToUtf8(p));

            wchar_t label[256] = {}, fs[64] = {};
            if (GetVolumeInformationW(volName, label, 256, nullptr, nullptr, nullptr, fs, 64))
            {
                vol.label = utf16ToUtf8(label);
                vol.filesystem = utf16ToUtf8(fs);
            }
            if (!vol.paths.empty())
            {
                ULARGE_INTEGER avail{}, total{}, freeB{};
                if (GetDiskFreeSpaceExW(pathBuf.data(), &avail, &total, &freeB))
                {
                    vol.totalBytes = total.QuadPart;
                    vol.freeBytes = freeB.QuadPart;
                }
            }
            std::wstring volDev(volName);
            if (!volDev.empty() && volDev.back() == L'\\')
                volDev.pop_back();
            HANDLE hv = CreateFileW(volDev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (hv != INVALID_HANDLE_VALUE)
            {
                std::vector<std::uint8_t> extBuf(sizeof(VOLUME_DISK_EXTENTS) + 16 * sizeof(DISK_EXTENT));
                DWORD ret = 0;
                if (DeviceIoControl(hv, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, extBuf.data(),
                                    static_cast<DWORD>(extBuf.size()), &ret, nullptr) &&
                    ret >= offsetof(VOLUME_DISK_EXTENTS, Extents))
                {
                    const auto* ext = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(extBuf.data());
                    std::size_t maxExt = (ret - offsetof(VOLUME_DISK_EXTENTS, Extents)) / sizeof(DISK_EXTENT);
                    std::size_t n = std::min<std::size_t>(ext->NumberOfDiskExtents, maxExt);
                    for (std::size_t i = 0; i < n; ++i)
                    {
                        DWORD dnum = ext->Extents[i].DiskNumber;
                        if (std::find(vol.diskNumbers.begin(), vol.diskNumbers.end(), dnum) == vol.diskNumbers.end())
                            vol.diskNumbers.push_back(dnum);
                    }
                }
                CloseHandle(hv);
            }
            result.volumes.push_back(std::move(vol));
        } while (FindNextVolumeW(fv, volName, MAX_PATH));
        FindVolumeClose(fv);
    }
    return result;
}

void writeStorage(JsonWriter& json, const StorageReport& storage)
{
    json.beginObject().key("status").string(storage.status).key("disks").beginArray();
    for (const auto& d : storage.disks)
    {
        json.beginObject()
            .key("index").integer(d.index)
            .key("busType").string(d.busType)
            .key("vendor").string(d.vendor)
            .key("model").string(d.model)
            .key("firmware").string(d.firmware)
            .key("serial").string(d.serial)
            .key("removable").boolean(d.removable)
            .key("sizeBytes");
        if (d.sizeBytes) json.integer(*d.sizeBytes); else json.null();
        json.key("sectorBytes");
        if (d.sectorBytes) json.integer(*d.sectorBytes); else json.null();
        json.key("mediaType");
        if (d.mediaType) json.string(*d.mediaType); else json.null();
        json.key("trimEnabled");
        if (d.trimEnabled) json.boolean(*d.trimEnabled); else json.null();
        json.key("partitionStyle");
        if (d.partitionStyle) json.string(*d.partitionStyle); else json.null();
        json.key("partitions").beginArray();
        for (const auto& p : d.partitions)
        {
            json.beginObject()
                .key("number").integer(p.number)
                .key("type").string(p.type)
                .key("offsetBytes").integer(p.offsetBytes)
                .key("sizeBytes").integer(p.sizeBytes)
                .endObject();
        }
        json.endArray().key("temperature");
        if (d.temperature)
        {
            json.beginObject().key("celsius").integer(d.temperature->celsius).key("warningCelsius");
            if (d.temperature->warningCelsius) json.integer(*d.temperature->warningCelsius); else json.null();
            json.key("criticalCelsius");
            if (d.temperature->criticalCelsius) json.integer(*d.temperature->criticalCelsius); else json.null();
            json.endObject();
        }
        else
            json.null();
        json.key("nvmeHealth");
        if (d.nvmeHealth)
        {
            const auto& n = *d.nvmeHealth;
            json.beginObject()
                .key("criticalWarning").integer(n.criticalWarning)
                .key("temperatureCelsius");
            if (n.temperatureCelsius) json.integer(*n.temperatureCelsius); else json.null();
            json.key("availableSparePercent").integer(n.availableSparePercent)
                .key("availableSpareThresholdPercent").integer(n.availableSpareThresholdPercent)
                .key("percentageUsed").integer(n.percentageUsed)
                .key("dataReadBytes");
            if (n.dataReadBytes) json.integer(*n.dataReadBytes); else json.null();
            json.key("dataWrittenBytes");
            if (n.dataWrittenBytes) json.integer(*n.dataWrittenBytes); else json.null();
            json.key("powerCycles").integer(n.powerCycles)
                .key("powerOnHours").integer(n.powerOnHours)
                .key("unsafeShutdowns").integer(n.unsafeShutdowns)
                .key("mediaErrors").integer(n.mediaErrors)
                .key("errorLogEntries").integer(n.errorLogEntries)
                .endObject();
        }
        else
            json.null();
        json.endObject();
    }
    json.endArray().key("volumes").beginArray();
    for (const auto& v : storage.volumes)
    {
        json.beginObject().key("paths").beginArray();
        for (const auto& p : v.paths) json.string(p);
        json.endArray()
            .key("filesystem").string(v.filesystem)
            .key("label").string(v.label)
            .key("diskNumbers").beginArray();
        for (DWORD dn : v.diskNumbers) json.integer(dn);
        json.endArray().key("totalBytes");
        if (v.totalBytes) json.integer(*v.totalBytes); else json.null();
        json.key("freeBytes");
        if (v.freeBytes) json.integer(*v.freeBytes); else json.null();
        json.endObject();
    }
    json.endArray().endObject();
}

std::string formatSockAddr(const SOCKADDR* sa)
{
    if (!sa) return {};
    char buf[INET6_ADDRSTRLEN] = {};
    if (sa->sa_family == AF_INET)
    {
        const auto* sin = reinterpret_cast<const SOCKADDR_IN*>(sa);
        if (InetNtopA(AF_INET, &sin->sin_addr, buf, sizeof(buf)))
            return buf;
    }
    else if (sa->sa_family == AF_INET6)
    {
        const auto* sin6 = reinterpret_cast<const SOCKADDR_IN6*>(sa);
        if (InetNtopA(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)))
            return buf;
    }
    return {};
}

std::string wifiPhyName(DOT11_PHY_TYPE phy)
{
    switch (phy)
    {
    case dot11_phy_type_fhss: return "fhss";
    case dot11_phy_type_dsss: return "dsss";
    case dot11_phy_type_irbaseband: return "ir";
    case dot11_phy_type_ofdm: return "802.11a";
    case dot11_phy_type_hrdsss: return "802.11b";
    case dot11_phy_type_erp: return "802.11g";
    case dot11_phy_type_ht: return "802.11n";
    case dot11_phy_type_vht: return "802.11ac";
    case dot11_phy_type_dmg: return "802.11ad";
    case dot11_phy_type_he: return "802.11ax";
    case 11: return "802.11be"; // dot11_phy_type_eht on newer SDKs
    default: return "other(" + std::to_string(static_cast<int>(phy)) + ")";
    }
}

struct HardwareWifi {
    std::string ssid;
    std::string phy;
    ULONG signalPercent = 0;
    ULONG rxKbps = 0;
    ULONG txKbps = 0;
};

struct HardwareNetAdapter {
    std::string adapterGuid;
    std::string name;
    std::string description;
    std::string type;
    std::string status;
    std::optional<std::string> mac;
    ULONG mtu = 0;
    std::optional<ULONG64> transmitLinkBps;
    std::optional<ULONG64> receiveLinkBps;
    std::vector<std::string> ipv4;
    std::vector<std::string> ipv6;
    std::vector<std::string> gateways;
    std::vector<std::string> dns;
    std::optional<HardwareWifi> wifi;
};

struct NetworkReport {
    std::string status = "available";
    std::vector<HardwareNetAdapter> adapters;
};

NetworkReport readNetwork()
{
    NetworkReport result;
    ULONG flags = GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST;
    ULONG sz = 0;
    ULONG st = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, nullptr, &sz);
    if (st != ERROR_BUFFER_OVERFLOW || sz == 0)
    {
        result.status = "GetAdaptersAddresses size failed: " + std::to_string(st);
        return result;
    }
    std::vector<std::uint8_t> buf(sz);
    auto* head = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
    st = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, head, &sz);
    if (st != NO_ERROR)
    {
        result.status = "GetAdaptersAddresses failed: " + std::to_string(st);
        return result;
    }

    bool anyWifiUp = false;
    for (auto* a = head; a; a = a->Next)
    {
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            continue;
        HardwareNetAdapter row;
        row.adapterGuid = a->AdapterName ? lowered(a->AdapterName) : std::string();
        row.name = utf16ToUtf8(a->FriendlyName);
        row.description = utf16ToUtf8(a->Description);
        if (a->IfType == IF_TYPE_ETHERNET_CSMACD) row.type = "ethernet";
        else if (a->IfType == IF_TYPE_IEEE80211) row.type = "wifi";
        else if (a->IfType == IF_TYPE_TUNNEL) row.type = "tunnel";
        else if (a->IfType == IF_TYPE_PPP) row.type = "ppp";
        else row.type = "other(" + std::to_string(a->IfType) + ")";

        switch (a->OperStatus)
        {
        case IfOperStatusUp: row.status = "up"; break;
        case IfOperStatusDown: row.status = "down"; break;
        case IfOperStatusDormant: row.status = "dormant"; break;
        case IfOperStatusNotPresent: row.status = "not_present"; break;
        case IfOperStatusLowerLayerDown: row.status = "lower_layer_down"; break;
        default: row.status = "unknown"; break;
        }
        if (a->IfType == IF_TYPE_IEEE80211 && a->OperStatus == IfOperStatusUp)
            anyWifiUp = true;

        if (a->PhysicalAddressLength > 0 && a->PhysicalAddressLength <= MAX_ADAPTER_ADDRESS_LENGTH)
        {
            std::string mac;
            for (ULONG i = 0; i < a->PhysicalAddressLength; ++i)
            {
                char part[4];
                std::snprintf(part, sizeof(part), i == 0 ? "%02x" : ":%02x",
                              static_cast<unsigned int>(a->PhysicalAddress[i]));
                mac += part;
            }
            row.mac = std::move(mac);
        }
        row.mtu = a->Mtu;
        if (a->TransmitLinkSpeed != std::numeric_limits<ULONG64>::max())
            row.transmitLinkBps = a->TransmitLinkSpeed;
        if (a->ReceiveLinkSpeed != std::numeric_limits<ULONG64>::max())
            row.receiveLinkBps = a->ReceiveLinkSpeed;

        for (auto* u = a->FirstUnicastAddress; u; u = u->Next)
        {
            std::string addr = formatSockAddr(u->Address.lpSockaddr);
            if (addr.empty()) continue;
            std::string cidr = addr + "/" + std::to_string(u->OnLinkPrefixLength);
            if (u->Address.lpSockaddr->sa_family == AF_INET) row.ipv4.push_back(std::move(cidr));
            else if (u->Address.lpSockaddr->sa_family == AF_INET6) row.ipv6.push_back(std::move(cidr));
        }
        for (auto* g = a->FirstGatewayAddress; g; g = g->Next)
        {
            std::string addr = formatSockAddr(g->Address.lpSockaddr);
            if (!addr.empty()) row.gateways.push_back(std::move(addr));
        }
        for (auto* d = a->FirstDnsServerAddress; d; d = d->Next)
        {
            std::string addr = formatSockAddr(d->Address.lpSockaddr);
            if (!addr.empty()) row.dns.push_back(std::move(addr));
        }
        result.adapters.push_back(std::move(row));
    }

    // Load wlanapi.dll only when at least one Wi-Fi interface is Up (0 ms on Ethernet-only machines).
    if (anyWifiUp)
    {
        HMODULE wlan = LoadLibraryW(L"wlanapi.dll");
        if (wlan)
        {
            using OpenFn = DWORD(WINAPI*)(DWORD, PVOID, PDWORD, PHANDLE);
            using CloseFn = DWORD(WINAPI*)(HANDLE, PVOID);
            using EnumFn = DWORD(WINAPI*)(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST*);
            using QueryFn = DWORD(WINAPI*)(HANDLE, const GUID*, WLAN_INTF_OPCODE, PVOID, PDWORD, PVOID*, PWLAN_OPCODE_VALUE_TYPE);
            using FreeFn = VOID(WINAPI*)(PVOID);
            auto fnOpen = reinterpret_cast<OpenFn>(GetProcAddress(wlan, "WlanOpenHandle"));
            auto fnClose = reinterpret_cast<CloseFn>(GetProcAddress(wlan, "WlanCloseHandle"));
            auto fnEnum = reinterpret_cast<EnumFn>(GetProcAddress(wlan, "WlanEnumInterfaces"));
            auto fnQuery = reinterpret_cast<QueryFn>(GetProcAddress(wlan, "WlanQueryInterface"));
            auto fnFree = reinterpret_cast<FreeFn>(GetProcAddress(wlan, "WlanFreeMemory"));
            HANDLE hw = nullptr;
            DWORD neg = 0;
            if (fnOpen && fnClose && fnEnum && fnQuery && fnFree && fnOpen(2, nullptr, &neg, &hw) == ERROR_SUCCESS)
            {
                PWLAN_INTERFACE_INFO_LIST list = nullptr;
                if (fnEnum(hw, nullptr, &list) == ERROR_SUCCESS && list)
                {
                    for (DWORD i = 0; i < list->dwNumberOfItems; ++i)
                    {
                        const auto& iface = list->InterfaceInfo[i];
                        DWORD dataSize = 0;
                        PVOID data = nullptr;
                        if (fnQuery(hw, &iface.InterfaceGuid, wlan_intf_opcode_current_connection, nullptr, &dataSize, &data, nullptr) == ERROR_SUCCESS && data)
                        {
                            const auto* conn = reinterpret_cast<const WLAN_CONNECTION_ATTRIBUTES*>(data);
                            HardwareWifi w;
                            const auto& ssid = conn->wlanAssociationAttributes.dot11Ssid;
                            if (ssid.uSSIDLength > 0 && ssid.uSSIDLength <= DOT11_SSID_MAX_LENGTH)
                                w.ssid.assign(reinterpret_cast<const char*>(ssid.ucSSID), ssid.uSSIDLength);
                            w.phy = wifiPhyName(conn->wlanAssociationAttributes.dot11PhyType);
                            w.signalPercent = conn->wlanAssociationAttributes.wlanSignalQuality;
                            w.rxKbps = conn->wlanAssociationAttributes.ulRxRate;
                            w.txKbps = conn->wlanAssociationAttributes.ulTxRate;
                            std::string guidKey = "{" + formatGuidLower(iface.InterfaceGuid) + "}";
                            for (auto& adapter : result.adapters)
                                if (adapter.adapterGuid == guidKey)
                                    adapter.wifi = w;
                            fnFree(data);
                        }
                    }
                    fnFree(list);
                }
                fnClose(hw, nullptr);
            }
            FreeLibrary(wlan);
        }
    }
    return result;
}

void writeNetwork(JsonWriter& json, const NetworkReport& net)
{
    auto writeStrArray = [&](std::string_view key, const std::vector<std::string>& items) {
        json.key(key).beginArray();
        for (const auto& s : items) json.string(s);
        json.endArray();
    };
    json.beginObject().key("status").string(net.status).key("adapters").beginArray();
    for (const auto& a : net.adapters)
    {
        json.beginObject()
            .key("name").string(a.name)
            .key("description").string(a.description)
            .key("type").string(a.type)
            .key("status").string(a.status)
            .key("mac");
        if (a.mac) json.string(*a.mac); else json.null();
        json.key("mtu").integer(a.mtu).key("transmitLinkBps");
        if (a.transmitLinkBps) json.integer(*a.transmitLinkBps); else json.null();
        json.key("receiveLinkBps");
        if (a.receiveLinkBps) json.integer(*a.receiveLinkBps); else json.null();
        writeStrArray("ipv4", a.ipv4);
        writeStrArray("ipv6", a.ipv6);
        writeStrArray("gateways", a.gateways);
        writeStrArray("dns", a.dns);
        json.key("wifi");
        if (a.wifi)
        {
            json.beginObject()
                .key("ssid").string(a.wifi->ssid)
                .key("phy").string(a.wifi->phy)
                .key("signalPercent").integer(a.wifi->signalPercent)
                .key("rxKbps").integer(a.wifi->rxKbps)
                .key("txKbps").integer(a.wifi->txKbps)
                .endObject();
        }
        else
            json.null();
        json.endObject();
    }
    json.endArray().endObject();
}

std::string readRegExpandedString(HKEY key, const wchar_t* valueName)
{
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t))
        return {};
    std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &bytes) != ERROR_SUCCESS)
        return {};
    return expandIndirectInfString(utf16ToUtf8(buf.data()));
}

std::string readDevNodeClass(DEVINST dn)
{
    wchar_t buf[128] = {};
    ULONG sz = sizeof(buf), regType = 0;
    if (CM_Get_DevNode_Registry_PropertyW(dn, CM_DRP_CLASS, &regType, buf, &sz, 0) == CR_SUCCESS && regType == REG_SZ)
        return trimCopy(utf16ToUtf8(buf));
    return {};
}

std::string readDevNodeStringProp(DEVINST dn, const DEVPROPKEY& key)
{
    DEVPROPTYPE type = 0;
    ULONG sz = 0;
    if (CM_Get_DevNode_PropertyW(dn, &key, &type, nullptr, &sz, 0) != CR_BUFFER_SMALL || sz < sizeof(wchar_t))
        return {};
    std::vector<std::uint8_t> buf(sz + sizeof(wchar_t), 0);
    if (CM_Get_DevNode_PropertyW(dn, &key, &type, buf.data(), &sz, 0) != CR_SUCCESS)
        return {};
    if (type == DEVPROP_TYPE_STRING || type == DEVPROP_TYPE_STRING_LIST)
        return trimCopy(utf16ToUtf8(reinterpret_cast<const wchar_t*>(buf.data())));
    return {};
}

std::optional<std::uint32_t> readDevNodeU32Prop(DEVINST dn, const DEVPROPKEY& key)
{
    DEVPROPTYPE type = 0;
    std::uint32_t value = 0;
    ULONG sz = sizeof(value);
    if (CM_Get_DevNode_PropertyW(dn, &key, &type, reinterpret_cast<PBYTE>(&value), &sz, 0) == CR_SUCCESS &&
        type == DEVPROP_TYPE_UINT32)
        return value;
    return std::nullopt;
}

struct HardwarePcieLink {
    std::optional<std::uint32_t> currentGen;
    std::optional<std::uint32_t> currentWidth;
    std::optional<std::uint32_t> maxGen;
    std::optional<std::uint32_t> maxWidth;
};

struct HardwarePciDevice {
    std::string instanceId;
    std::string name;
    std::string manufacturer;
    std::string deviceClass;
    std::string driverVersion;
    std::string location;
    PciHardwareId ids;
    std::optional<HardwarePcieLink> pcieLink;
    ULONG problemCode = 0;
};

struct PciReport {
    std::string status = "available";
    std::vector<HardwarePciDevice> devices;
};

PciReport readPci()
{
    PciReport result;
    ULONG len = 0;
    CONFIGRET cr = CM_Get_Device_ID_List_SizeW(&len, L"PCI", CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT);
    if (cr != CR_SUCCESS)
    {
        result.status = "CM_Get_Device_ID_List_SizeW(PCI) failed: " + std::to_string(cr);
        return result;
    }
    if (len <= 1)
        return result;
    std::vector<wchar_t> ids(len);
    cr = CM_Get_Device_ID_ListW(L"PCI", ids.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT);
    if (cr != CR_SUCCESS)
    {
        result.status = "CM_Get_Device_ID_ListW(PCI) failed: " + std::to_string(cr);
        return result;
    }

    HKEY hEnum = nullptr;
    RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum", 0, KEY_READ, &hEnum);
    for (const wchar_t* id = ids.data(); *id; id += std::wcslen(id) + 1)
    {
        HardwarePciDevice dev;
        dev.instanceId = utf16ToUtf8(id);
        dev.ids = parsePciHardwareId(dev.instanceId);
        if (hEnum)
        {
            HKEY hk = nullptr;
            if (RegOpenKeyExW(hEnum, id, 0, KEY_READ, &hk) == ERROR_SUCCESS)
            {
                std::string friendly = readRegExpandedString(hk, L"FriendlyName");
                dev.name = !friendly.empty() ? std::move(friendly) : readRegExpandedString(hk, L"DeviceDesc");
                dev.manufacturer = readRegExpandedString(hk, L"Mfg");
                dev.deviceClass = readRegExpandedString(hk, L"Class");
                dev.location = readRegExpandedString(hk, L"LocationInformation");
                RegCloseKey(hk);
            }
        }
        DEVINST dn = 0;
        if (CM_Locate_DevNodeW(&dn, const_cast<DEVINSTID_W>(id), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
        {
            ULONG status = 0, problem = 0;
            if (CM_Get_DevNode_Status(&status, &problem, dn, 0) == CR_SUCCESS)
                dev.problemCode = problem;
            if (dev.deviceClass.empty())
                dev.deviceClass = readDevNodeClass(dn);
            dev.driverVersion = readDevNodeStringProp(dn, hardwareDevpkeyDriverVersion);
            auto curGen = readDevNodeU32Prop(dn, hardwareDevpkeyPciCurrentLinkSpeed);
            auto curW = readDevNodeU32Prop(dn, hardwareDevpkeyPciCurrentLinkWidth);
            auto maxGen = readDevNodeU32Prop(dn, hardwareDevpkeyPciMaxLinkSpeed);
            auto maxW = readDevNodeU32Prop(dn, hardwareDevpkeyPciMaxLinkWidth);
            if (curGen || curW || maxGen || maxW)
                dev.pcieLink = HardwarePcieLink{ curGen, curW, maxGen, maxW };
        }
        result.devices.push_back(std::move(dev));
    }
    if (hEnum)
        RegCloseKey(hEnum);
    std::sort(result.devices.begin(), result.devices.end(), [](const HardwarePciDevice& a, const HardwarePciDevice& b) {
        return a.instanceId < b.instanceId;
    });
    return result;
}

void writePci(JsonWriter& json, const PciReport& pci)
{
    auto writeOptU32 = [&](std::string_view key, const std::optional<std::uint32_t>& v) {
        json.key(key);
        if (v) json.integer(*v); else json.null();
    };
    json.beginObject().key("status").string(pci.status).key("devices").beginArray();
    for (const auto& d : pci.devices)
    {
        json.beginObject()
            .key("instanceId").string(d.instanceId)
            .key("name").string(d.name)
            .key("manufacturer").string(d.manufacturer)
            .key("class").string(d.deviceClass)
            .key("driverVersion").string(d.driverVersion)
            .key("location").string(d.location)
            .key("vendorId").string(d.ids.vendorId)
            .key("deviceId").string(d.ids.deviceId)
            .key("subsystemId").string(d.ids.subsystemId)
            .key("revision").string(d.ids.revision)
            .key("pcieLink");
        if (d.pcieLink)
        {
            json.beginObject();
            writeOptU32("currentGen", d.pcieLink->currentGen);
            writeOptU32("currentWidth", d.pcieLink->currentWidth);
            writeOptU32("maxGen", d.pcieLink->maxGen);
            writeOptU32("maxWidth", d.pcieLink->maxWidth);
            json.endObject();
        }
        else
            json.null();
        json.key("problemCode").integer(d.problemCode).endObject();
    }
    json.endArray().endObject();
}

struct HardwareUsbDevice {
    std::string instanceId;
    std::string name;
    std::string manufacturer;
    std::string deviceClass;
    std::string driverVersion;
    std::string location;
    UsbHardwareId ids;
    ULONG problemCode = 0;
};

struct UsbReport {
    std::string status = "available";
    std::vector<HardwareUsbDevice> devices;
};

UsbReport readUsb()
{
    UsbReport result;
    ULONG len = 0;
    CONFIGRET cr = CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT);
    if (cr != CR_SUCCESS)
    {
        result.status = "CM_Get_Device_ID_List_SizeW(USB) failed: " + std::to_string(cr);
        return result;
    }
    if (len <= 1)
        return result;
    std::vector<wchar_t> ids(len);
    cr = CM_Get_Device_ID_ListW(L"USB", ids.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT);
    if (cr != CR_SUCCESS)
    {
        result.status = "CM_Get_Device_ID_ListW(USB) failed: " + std::to_string(cr);
        return result;
    }

    HKEY hEnum = nullptr;
    RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum", 0, KEY_READ, &hEnum);
    for (const wchar_t* id = ids.data(); *id; id += std::wcslen(id) + 1)
    {
        HardwareUsbDevice dev;
        dev.instanceId = utf16ToUtf8(id);
        dev.ids = parseUsbHardwareId(dev.instanceId);
        if (hEnum)
        {
            HKEY hk = nullptr;
            if (RegOpenKeyExW(hEnum, id, 0, KEY_READ, &hk) == ERROR_SUCCESS)
            {
                std::string friendly = readRegExpandedString(hk, L"FriendlyName");
                dev.name = !friendly.empty() ? std::move(friendly) : readRegExpandedString(hk, L"DeviceDesc");
                dev.manufacturer = readRegExpandedString(hk, L"Mfg");
                dev.deviceClass = readRegExpandedString(hk, L"Class");
                dev.location = readRegExpandedString(hk, L"LocationInformation");
                RegCloseKey(hk);
            }
        }
        DEVINST dn = 0;
        if (CM_Locate_DevNodeW(&dn, const_cast<DEVINSTID_W>(id), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
        {
            ULONG status = 0, problem = 0;
            if (CM_Get_DevNode_Status(&status, &problem, dn, 0) == CR_SUCCESS)
                dev.problemCode = problem;
            if (dev.deviceClass.empty())
                dev.deviceClass = readDevNodeClass(dn);
            dev.driverVersion = readDevNodeStringProp(dn, hardwareDevpkeyDriverVersion);
        }
        result.devices.push_back(std::move(dev));
    }
    if (hEnum)
        RegCloseKey(hEnum);
    std::sort(result.devices.begin(), result.devices.end(), [](const HardwareUsbDevice& a, const HardwareUsbDevice& b) {
        return a.instanceId < b.instanceId;
    });
    return result;
}

void writeUsb(JsonWriter& json, const UsbReport& usb)
{
    json.beginObject().key("status").string(usb.status).key("devices").beginArray();
    for (const auto& d : usb.devices)
    {
        json.beginObject()
            .key("instanceId").string(d.instanceId)
            .key("name").string(d.name)
            .key("manufacturer").string(d.manufacturer)
            .key("class").string(d.deviceClass)
            .key("driverVersion").string(d.driverVersion)
            .key("location").string(d.location)
            .key("vendorId").string(d.ids.vendorId)
            .key("productId").string(d.ids.productId)
            .key("problemCode").integer(d.problemCode)
            .endObject();
    }
    json.endArray().endObject();
}

struct HardwareProblemDevice {
    std::string instanceId;
    std::string name;
    std::string deviceClass;
    ULONG problemCode = 0;
};

struct ProblemsReport {
    std::string status = "available";
    std::uint32_t totalPresentDevices = 0;
    std::vector<HardwareProblemDevice> devices;
};

ProblemsReport readProblems()
{
    ProblemsReport result;
    ULONG len = 0;
    CONFIGRET cr = CM_Get_Device_ID_List_SizeW(&len, nullptr, CM_GETIDLIST_FILTER_PRESENT);
    if (cr != CR_SUCCESS)
    {
        result.status = "CM_Get_Device_ID_List_SizeW(ALL) failed: " + std::to_string(cr);
        return result;
    }
    if (len <= 1)
        return result;
    std::vector<wchar_t> ids(len);
    cr = CM_Get_Device_ID_ListW(nullptr, ids.data(), len, CM_GETIDLIST_FILTER_PRESENT);
    if (cr != CR_SUCCESS)
    {
        result.status = "CM_Get_Device_ID_ListW(ALL) failed: " + std::to_string(cr);
        return result;
    }
    HKEY hEnum = nullptr;
    for (const wchar_t* id = ids.data(); *id; id += std::wcslen(id) + 1)
    {
        ++result.totalPresentDevices;
        DEVINST dn = 0;
        if (CM_Locate_DevNodeW(&dn, const_cast<DEVINSTID_W>(id), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
            continue;
        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, dn, 0) == CR_SUCCESS && problem != 0)
        {
            if (!hEnum)
                RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum", 0, KEY_READ, &hEnum);
            HardwareProblemDevice item;
            item.instanceId = utf16ToUtf8(id);
            item.problemCode = problem;
            if (hEnum)
            {
                HKEY hk = nullptr;
                if (RegOpenKeyExW(hEnum, id, 0, KEY_READ, &hk) == ERROR_SUCCESS)
                {
                    std::string friendly = readRegExpandedString(hk, L"FriendlyName");
                    item.name = !friendly.empty() ? std::move(friendly) : readRegExpandedString(hk, L"DeviceDesc");
                    item.deviceClass = readRegExpandedString(hk, L"Class");
                    RegCloseKey(hk);
                }
            }
            if (item.deviceClass.empty())
                item.deviceClass = readDevNodeClass(dn);
            result.devices.push_back(std::move(item));
        }
    }
    if (hEnum)
        RegCloseKey(hEnum);
    std::sort(result.devices.begin(), result.devices.end(),
              [](const HardwareProblemDevice& a, const HardwareProblemDevice& b) { return a.instanceId < b.instanceId; });
    return result;
}

void writeProblems(JsonWriter& json, const ProblemsReport& problems)
{
    json.beginObject()
        .key("status").string(problems.status)
        .key("totalPresentDevices").integer(problems.totalPresentDevices)
        .key("problemDevices").beginArray();
    for (const auto& p : problems.devices)
    {
        json.beginObject()
            .key("instanceId").string(p.instanceId)
            .key("name").string(p.name)
            .key("class").string(p.deviceClass)
            .key("problemCode").integer(p.problemCode)
            .endObject();
    }
    json.endArray().endObject();
}

struct ThermalsReport {
    std::string status = "available";
    std::vector<HardwareThermalZone> zones;
};

ThermalsReport readThermals()
{
    ThermalsReport result;
    HANDLE hQuery = nullptr;
    ULONG st = PerfOpenQueryHandle(nullptr, &hQuery);
    if (st != ERROR_SUCCESS)
    {
        result.status = "PerfOpenQueryHandle failed: " + std::to_string(st);
        return result;
    }
    std::vector<std::uint8_t> idBuf(sizeof(PERF_COUNTER_IDENTIFIER) + 4, 0);
    auto* pid = reinterpret_cast<PPERF_COUNTER_IDENTIFIER>(idBuf.data());
    pid->CounterSetGuid = hardwareGuidThermalZoneCounterSet;
    pid->Size = static_cast<ULONG>(idBuf.size());
    pid->CounterId = PERF_WILDCARD_COUNTER;
    pid->InstanceId = 0xFFFFFFFFu;
    std::memcpy(idBuf.data() + sizeof(PERF_COUNTER_IDENTIFIER), L"*", 4);

    st = PerfAddCounters(hQuery, pid, static_cast<DWORD>(idBuf.size()));
    if (st != ERROR_SUCCESS)
    {
        result.status = "PerfAddCounters(Thermal Zone Information) failed: " + std::to_string(st);
        PerfCloseQueryHandle(hQuery);
        return result;
    }
    DWORD dataSize = 0;
    st = PerfQueryCounterData(hQuery, nullptr, 0, &dataSize);
    if (st != ERROR_NOT_ENOUGH_MEMORY || dataSize == 0)
    {
        result.status = dataSize == 0 ? "No ACPI thermal zones reported"
                                      : "PerfQueryCounterData size failed: " + std::to_string(st);
        PerfCloseQueryHandle(hQuery);
        return result;
    }
    std::vector<std::uint8_t> data(dataSize);
    st = PerfQueryCounterData(hQuery, reinterpret_cast<PPERF_DATA_HEADER>(data.data()), dataSize, &dataSize);
    PerfCloseQueryHandle(hQuery);
    if (st != ERROR_SUCCESS)
    {
        result.status = "PerfQueryCounterData failed: " + std::to_string(st);
        return result;
    }
    data.resize(dataSize);
    auto parsed = parseThermalPerfData(data);
    if (!parsed)
    {
        result.status = parsed.error();
        return result;
    }
    result.zones = std::move(*parsed);
    std::sort(result.zones.begin(), result.zones.end(),
              [](const HardwareThermalZone& a, const HardwareThermalZone& b) { return a.name < b.name; });
    return result;
}

void writeThermals(JsonWriter& json, const ThermalsReport& thermals)
{
    json.beginObject().key("status").string(thermals.status).key("zones").beginArray();
    for (const auto& z : thermals.zones)
    {
        json.beginObject().key("name").string(z.name).key("celsius").number(z.celsius, 2).key("passiveLimitPercent");
        if (z.passiveLimitPercent) json.integer(*z.passiveLimitPercent); else json.null();
        json.key("throttleReasons");
        if (z.throttleReasons) json.integer(*z.throttleReasons); else json.null();
        json.endObject();
    }
    json.endArray().endObject();
}
} // namespace

int hardwareReportNative(std::uint32_t sections, Sink out, Sink err)
{
    bool needSmbios = (sections & (HARDWARE_SECTION_SYSTEM | HARDWARE_SECTION_CPU | HARDWARE_SECTION_MEMORY)) != 0;
    SmbiosReadResult smbios = needSmbios ? readSmbios() : SmbiosReadResult{};

    Topology topology;
    if (sections & HARDWARE_SECTION_CPU)
    {
        std::string error;
        if (!readTopology(topology, error))
        {
            say(err, "forge hardware: " + error + "\n");
            return 1;
        }
    }
    MEMORYSTATUSEX memory{};
    if (sections & HARDWARE_SECTION_MEMORY)
    {
        memory.dwLength = sizeof(memory);
        if (!GlobalMemoryStatusEx(&memory))
        {
            say(err, "forge hardware: GlobalMemoryStatusEx failed\n");
            return 1;
        }
    }

    JsonWriter json;
    json.beginObject();
    if (sections & HARDWARE_SECTION_CPU)
    {
        CpuClocks clocks = readCpuClocks(topology.logical);
        json.key("cpu");
        writeCpu(json, smbios, clocks);
        json.key("physicalCores").integer(topology.physical).key("logicalProcessors").integer(topology.logical);
        writeTopology(json, topology);
    }
    if (sections & HARDWARE_SECTION_MEMORY)
    {
        json.key("memory");
        writeMemory(json, memory, smbios);
    }
    if (sections & HARDWARE_SECTION_GPU)
    {
        DxgiAdapters dxgi = readDxgi();
        json.key("dxgi");
        writeDxgi(json, dxgi);
        json.key("cuda");
        writeCuda(json, readCuda(dxgi));
    }
    if (sections & HARDWARE_SECTION_SYSTEM)
    {
        json.key("system");
        writeSystem(json, smbios);
    }
    if (sections & HARDWARE_SECTION_DISPLAYS)
    {
        json.key("displays");
        writeDisplays(json, readDisplays());
    }
    if (sections & HARDWARE_SECTION_STORAGE)
    {
        json.key("storage");
        writeStorage(json, readStorage());
    }
    if (sections & HARDWARE_SECTION_NETWORK)
    {
        json.key("network");
        writeNetwork(json, readNetwork());
    }
    if (sections & HARDWARE_SECTION_PCI)
    {
        json.key("pci");
        writePci(json, readPci());
    }
    if (sections & HARDWARE_SECTION_USB)
    {
        json.key("usb");
        writeUsb(json, readUsb());
    }
    if (sections & HARDWARE_SECTION_POWER)
    {
        json.key("power");
        writePower(json, readPower());
    }
    if (sections & HARDWARE_SECTION_PROBLEMS)
    {
        json.key("problems");
        writeProblems(json, readProblems());
    }
    if (sections & HARDWARE_SECTION_THERMALS)
    {
        json.key("thermals");
        writeThermals(json, readThermals());
    }
    json.endObject();
    say(out, json.text() + "\n");
    return 0;
}
#endif

std::optional<std::uint64_t> parseSysfsCacheSize(std::string_view text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == ' '))
        text.remove_suffix(1);
    const std::uint64_t unit = text.ends_with('K') ? 1ull << 10 : text.ends_with('M') ? 1ull << 20
                                                              : text.ends_with('G')   ? 1ull << 30
                                                                                      : 1;
    if (unit != 1)
        text.remove_suffix(1);
    auto count = parseUnsignedInt64(text);
    if (!count || *count > UINT64_MAX / unit)
        return std::nullopt;
    return *count * unit;
}

std::expected<std::vector<MachineCache>, std::string> hardwareCaches()
{
    std::vector<MachineCache> caches;
    // One entry per level and kind: the first the OS lists (per-core caches repeat once per core).
    auto add = [&](unsigned level, std::string_view kind, std::uint64_t bytes, unsigned lineBytes, unsigned ways) {
        for (const MachineCache& known : caches)
            if (known.level == level && known.kind == kind) return;
        MachineCache cache;
        cache.level = level;
        cache.kind = kind;
        cache.bytes = bytes;
        cache.lineBytes = lineBytes;
        cache.ways = ways;
        caches.push_back(cache);
    };
#ifdef _WIN32
    Topology topology;
    std::string error;
    if (!readTopology(topology, error)) return std::unexpected(error);
    for (const Cache& cache : topology.caches)
        if (std::string_view(cache.type) != "other") add(cache.level, cache.type, cache.sizeBytes, cache.lineBytes, cache.ways);
#else
    for (int index = 0;; ++index) {
        std::string directory = "/sys/devices/system/cpu/cpu0/cache/index" + std::to_string(index) + "/";
        auto type = readFile(directory + "type");
        if (!type) break;
        auto level = readFile(directory + "level");
        auto size = readFile(directory + "size");
        auto line = readFile(directory + "coherency_line_size");
        auto ways = readFile(directory + "ways_of_associativity");
        auto bytes = size ? parseSysfsCacheSize(*size) : std::nullopt;
        auto levelNumber = level ? parseUnsignedInt64(trimCopy(*level)) : std::nullopt;
        auto lineNumber = line ? parseUnsignedInt64(trimCopy(*line)) : std::nullopt;
        auto waysNumber = ways ? parseUnsignedInt64(trimCopy(*ways)) : std::nullopt;
        if (!bytes || !levelNumber || !lineNumber) return std::unexpected("cannot read " + directory);
        std::string kind = trimCopy(*type);
        add(static_cast<unsigned>(*levelNumber), kind == "Data" ? "data" : kind == "Instruction" ? "instruction"
                                                                                                 : "unified",
            *bytes,
            static_cast<unsigned>(*lineNumber), waysNumber ? static_cast<unsigned>(*waysNumber) : 0);
    }
#endif
    if (caches.empty()) return std::unexpected("no cache information found");
    std::ranges::sort(caches, [](const MachineCache& a, const MachineCache& b) { return std::tie(a.level, a.kind) < std::tie(b.level, b.kind); });
    return caches;
}

// --- forge hardware measure: the constants other analyses need, measured on the machine at hand
// ---
//
// Method in one paragraph. Every quantity is a Probe: a closure that runs a loop for a calibrated
// number of iterations and returns seconds. Probes are run round after round, interleaved, and the
// minimum over the rounds is kept (the worst/best ratio is the spread reported): on a shared laptop
// the minimum is the run nothing disturbed. Seconds become core cycles through the core clock,
// itself measured with a probe in the same phase. Operation kernels are compiled once per ISA tier
// with a target attribute and chosen at run time from CPUID and XGETBV.


namespace {
// Formats value with decimals digits after the point.
std::string fixed(double value, int decimals)
{
    char text[64];
    std::snprintf(text, sizeof(text), "%.*f", decimals, value);
    return text;
}
} // namespace

std::vector<std::uint32_t> measureChaseCycle(std::size_t lines, std::uint64_t seed)
{
    std::vector<std::uint32_t> next(lines);
    for (std::size_t i = 0; i < lines; ++i)
        next[i] = static_cast<std::uint32_t>(i);
    // Sattolo's algorithm: Fisher-Yates with the partner drawn from the i elements below i, never i
    // itself, which makes the permutation one cycle. The modulo bias is below 2^-32 for the line
    // counts used here and does not affect the cycle property.
    std::uint64_t draw = 0;
    for (std::size_t i = lines; i > 1; --i)
        std::swap(next[i - 1], next[splitmix64(seed + draw++ * 0x9e3779b97f4a7c15ull) % (i - 1)]);
    return next;
}

std::vector<std::uint32_t> measurePageWalk(std::size_t lines, std::size_t lineBytes, std::size_t pageBytes, std::uint64_t seed)
{
    const std::size_t pairLines = std::max<std::size_t>(1, 128 / lineBytes);
    const std::size_t pageLines = pageBytes / lineBytes;
    std::uint64_t draw = 0;
    auto below = [&](std::size_t n) { return static_cast<std::size_t>(splitmix64(seed + draw++ * 0x9e3779b97f4a7c15ull) % n); };
    // Fisher-Yates over a range: the order of pages, and the order of the lines inside one page.
    auto shuffle = [&](auto& items) {
        for (std::size_t i = items.size(); i > 1; --i)
            std::swap(items[i - 1], items[below(i)]);
    };
    std::vector<std::size_t> pages((lines + pageLines - 1) / pageLines);
    for (std::size_t page = 0; page < pages.size(); ++page)
        pages[page] = page;
    shuffle(pages);
    std::vector<std::uint32_t> order, inPage;
    for (std::size_t page : pages) {
        inPage.clear();
        const std::size_t first = page * pageLines, last = std::min(lines, first + pageLines);
        for (std::size_t pair = first; pair < last; pair += pairLines)
            inPage.push_back(static_cast<std::uint32_t>(pair + below(std::min(pairLines, last - pair))));
        shuffle(inPage);
        order.insert(order.end(), inPage.begin(), inPage.end());
    }
    return order;
}


// The most one measurement buffer may take. Every curve buffer is alive at once (the sizes sum to
// about 3.4 times the largest), and the memory buffer is allocated after they are freed; at four
// times a 256 MiB last level the curve alone would take several GB. 256 MiB keeps a run near 1 GB.
// A page-local buffer spans twice its footprint, so the curve's top footprint is half of this.
constexpr std::uint64_t measureMaxBufferBytes = 256ull << 20;

// From this footprint up the latency curve uses the page-local walk, below it the full random
// cycle.
// Measured A/B on the i5-1035G4 (Windows 11, other builds running, three runs, minimum cycles): up
// to 128 KiB the two agree within the run-to-run change (page-local at 128 KiB: 14.7, 15.5, 17.5;
// full random: 16.2, 14.2, 15.0) and at 256 KiB page-local is higher in all three runs (18.2, 18.8,
// 25.0 against 16.5, 16.2, 15.8); from 2 MiB it is 1.5 to 2 times lower (about 125 against 150 to
// 260). The gap at 2 MiB and up is most likely address translation (reasoned, not isolated);
// page-local is still three times the published Ice Lake L3 latency, so no sign of a prefetcher
// hit. One machine: re-measure on another.
constexpr std::uint64_t measurePageLocalBytes = 1ull << 20;

namespace {
// The bytes a chase over footprint bytes spans: the full random cycle touches every line, the
// page-local walk one line of each 128-byte pair.
std::uint64_t measureChaseSpan(std::uint64_t footprint, unsigned lineBytes)
{
    return footprint >= measurePageLocalBytes ? footprint * std::max<unsigned>(1, 128 / lineBytes) : footprint;
}
} // namespace

std::vector<std::uint64_t> measureCurveSizes(std::uint64_t lastLevelBytes)
{
    const std::uint64_t top = std::min(4 * lastLevelBytes, measureMaxBufferBytes / 2);
    std::vector<std::uint64_t> sizes;
    for (int step = 0;; ++step) {
        double size = 4096.0 * std::exp2(step / 2.0);
        std::uint64_t rounded = static_cast<std::uint64_t>(size) & ~std::uint64_t{ 255 };
        if (rounded >= top) break;
        sizes.push_back(rounded);
    }
    sizes.push_back(top);
    return sizes;
}

// A chase's buffer spans at most half its level. Physical pages land in a physically indexed
// cache's sets at random, so a buffer filling a fraction f of a W-way cache puts a roughly Poisson
// number of lines, mean f W, in each set. A set given more than W lines evicts the walk's own lines
// every pass, and with least-recently-used replacement every line in it misses. With f = 1/2 that
// is 0.88% of the sets of a 12-way cache (2.0% of the lines) and 0.37% of a 16-way one (0.82%);
// with f = 1, 42.4% and 43.4% (53.8% and 53.3% of the lines): Poisson tails, computed. The span,
// not the footprint, bounds what the walk can hold: its own lines and the other line of each pair
// an adjacent-line prefetcher fetches. Measured (README, `forge hardware measure`): warm passes
// read 61 cycles at half the span against 127 on the i5-1035G4 below 50% busy, 39 to 83 against
// 241 to 257 on a Ryzen AI MAX+ PRO 395 (where no adjacent-line fetch was seen, so the argument
// above does not explain its gap); at 90% busy or more the i5-1035G4 read 129 and 132, other cores
// evicting the walk at either span.
std::optional<std::size_t> measurePickLevel(std::span<const std::uint64_t> sizes, unsigned lineBytes, std::uint64_t cacheBytes,
                                            std::uint64_t smallerBytes)
{
    for (std::size_t i = sizes.size(); i-- > 0;) {
        if (2 * measureChaseSpan(sizes[i], lineBytes) > cacheBytes) continue;
        if (sizes[i] > smallerBytes) return i;
        return std::nullopt;
    }
    return std::nullopt;
}

std::expected<MeasurePlan, std::string> measurePlan(std::span<const MachineCache> caches, bool quick)
{
    MeasurePlan plan;
    for (std::size_t i = 0; i < caches.size(); ++i)
        if (caches[i].kind != "instruction") plan.levels.push_back(i);
    if (plan.levels.empty()) return std::unexpected("no data cache found");
    plan.lineBytes = caches[plan.levels.front()].lineBytes;
    if (plan.lineBytes == 0 || plan.lineBytes % 64 != 0 || plan.lineBytes > 256)
        return std::unexpected("cache line size " + std::to_string(plan.lineBytes) + " is not supported");
    const std::uint64_t lastLevel = caches[plan.levels.back()].bytes;
    plan.sizes = measureCurveSizes(lastLevel);
    std::uint64_t smaller = 0;
    for (std::size_t level : plan.levels) {
        const MachineCache& cache = caches[level];
        auto pick = measurePickLevel(plan.sizes, plan.lineBytes, cache.bytes, smaller);
        if (!pick) return std::unexpected("no buffer size well inside the L" + std::to_string(cache.level) + " cache of " + std::to_string(cache.bytes) + " bytes");
        plan.picked.push_back(*pick);
        smaller = cache.bytes;
    }
    // Memory is a chase over sixteen times the last level, which leaves about 6% of the loads to
    // hit in it (a quick run: four times), at most measureMaxBufferBytes. Under twice the last
    // level most loads would hit in it, which is not memory, so a last level over half of
    // measureMaxBufferBytes leaves memory unmeasured.
    if (lastLevel > measureMaxBufferBytes / 2)
        plan.memoryUnmeasured = "last level cache of " + std::to_string(lastLevel) + " bytes is too large to measure memory in " +
                                std::to_string(measureMaxBufferBytes >> 20) + " MiB";
    else
        plan.memoryBytes = std::min<std::uint64_t>((quick ? 4 : 16) * lastLevel, measureMaxBufferBytes);
    return plan;
}

bool measureHasAvx2Fma(std::uint32_t ecx1, std::uint32_t ebx7, std::uint64_t xcr0)
{
    const bool osSavesYmm = (ecx1 >> 27 & 1) && (ecx1 >> 28 & 1) && (xcr0 & 6) == 6;
    return osSavesYmm && (ecx1 >> 12 & 1) && (ebx7 >> 5 & 1);
}

std::string machineModelText(const MachineModel& model)
{
    std::string text = model.cpuName + ", " + std::to_string(model.logical) + " logical, core clock " +
                       fixed(model.cyclesPerSecond / 1e9, 3) + " GHz\n" + model.clockMethod + "\n\n";
    text += "operation      latency (cycles)  per cycle  spread\n";
    for (const MachineOp& op : model.ops) {
        std::string row = op.name;
        row.resize(15, ' ');
        text += row + fixed(op.latency, 2) + std::string(18 - fixed(op.latency, 2).size(), ' ') + fixed(op.perCycle, 2) +
                std::string(11 - fixed(op.perCycle, 2).size(), ' ') + fixed(op.spread * 100, 1) + "%\n";
    }
    if (model.issuePerCycle)
        text += "\nissue: " + fixed(*model.issuePerCycle, 2) + " instructions per cycle\n";
    text += "\ncache          bytes      line  latency (cycles)  read bytes/cycle  write bytes/cycle  spread\n";
    for (const MachineCache& cache : model.caches) {
        std::string row = "L" + std::to_string(cache.level) + " " + cache.kind;
        row.resize(15, ' ');
        std::string bytes = std::to_string(cache.bytes);
        text += row + bytes + std::string(11 - std::min<std::size_t>(10, bytes.size()), ' ') + std::to_string(cache.lineBytes) + "    ";
        text += cache.latencyCycles ? fixed(*cache.latencyCycles, 2) : "-";
        text += "  ";
        text += cache.readBytesPerCycle ? fixed(*cache.readBytesPerCycle, 2) : "-";
        text += "  ";
        text += cache.writeBytesPerCycle ? fixed(*cache.writeBytesPerCycle, 2) : "-";
        text += "  " + fixed(cache.spread * 100, 1) + "%\n";
    }
    if (model.memoryUnmeasured.empty())
        text += "\nmemory: " + fixed(model.memoryLatencyNs, 1) + " ns load-to-use, " + fixed(model.memoryReadGBs, 2) +
                " GB/s read (one thread), spread " + fixed(model.memorySpread * 100, 1) + "%\n";
    else
        text += "\nmemory: not measured: " + model.memoryUnmeasured + "\n";
    text += "\ncore to core, one-way ns (rows and columns: logical processor)\n      ";
    for (unsigned cpu : model.coreLogical) {
        std::string head = std::to_string(cpu);
        text += std::string(7 - std::min<std::size_t>(6, head.size()), ' ') + head;
    }
    text += "\n";
    for (std::size_t i = 0; i < model.coreNs.size(); ++i) {
        std::string head = std::to_string(model.coreLogical[i]);
        text += std::string(6 - std::min<std::size_t>(5, head.size()), ' ') + head;
        for (double ns : model.coreNs[i]) {
            std::string cell = fixed(ns, 1);
            text += std::string(7 - std::min<std::size_t>(6, cell.size()), ' ') + cell;
        }
        text += "\n";
    }
    return text;
}

std::string_view measureUsage()
{
    return "usage: forge hardware measure [--quick] [--text] [--out FILE] [--help]\n"
           "\n"
           "Measures this machine and prints the forge-machine-1 JSON that forge opt reads:\n"
           "the core clock, the latency and per-cycle throughput of fadd fmul fma fdiv iadd\n"
           "imul at scalar, v128 and v256 width, the instructions the core issues per cycle,\n"
           "load-to-use latency and read bandwidth of each cache level and of memory, the\n"
           "first data cache's store bandwidth, and the one-way cost of moving a cache line\n"
           "between each pair of logical processors. Each value is the minimum over several\n"
           "interleaved repetitions. A value the CPU cannot give (no AVX2: no v256) is\n"
           "absent. Memory needs a buffer at least twice the last level cache and at most\n"
           "256 MiB, so with a last level over 128 MiB it is absent and \"unmeasured\" and\n"
           "stderr say why.\n"
           "Runs a few seconds; keep the machine otherwise idle. x86-64 only.\n"
           "\n"
           "options:\n"
           "  --quick     under a second, roughly right: for tests\n"
           "  --text      print a table instead of JSON\n"
           "  --out FILE  also write the JSON to FILE\n"
           "  --help      print this usage message\n"
           "\n"
           "Exit 0 on success, 1 on a measurement error, 2 on invalid arguments.\n";
}

int measureCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    bool quick = false, text = false;
    std::string_view outPath;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--help" || arg == "-h") {
            sayHelp(out, measureUsage());
            return 0;
        }
        if (arg == "--quick") {
            quick = true;
        } else if (arg == "--text") {
            text = true;
        } else if (arg == "--out" && i + 1 < args.size() && !args[i + 1].empty()) {
            outPath = args[++i];
        } else {
            say(err, "forge hardware measure: " + std::string(arg == "--out" ? "--out needs a file" : "unknown option '" + std::string(arg) + "'") + "\n");
            return 2;
        }
    }
    auto model = measureMachine(quick, err);
    if (!model) {
        say(err, "forge hardware measure: " + model.error() + "\n");
        return 1;
    }
    std::string json = machineModelJson(*model) + "\n";
    if (!outPath.empty()) {
        auto written = writeFileAtomically(outPath, json);
        if (!written) {
            say(err, "forge hardware measure: " + written.error() + "\n");
            return 1;
        }
    }
    say(out, text ? machineModelText(*model) : json);
    return 0;
}

#ifndef FORGE_MEASURE_X86
std::expected<MachineModel, std::string> measureMachine(bool, Sink)
{
    return std::unexpected("only x86-64 is supported");
}
#else
namespace {
using MeasureClock = std::chrono::steady_clock;

// A measurement: run() returns the seconds one calibrated run takes, units is what one run does
// (operations, loads or bytes). best and worst are over the rounds.
struct Probe {
    std::function<double()> run;
    double units = 1.0;
    double best = std::numeric_limits<double>::infinity();
    double worst = 0.0;
    double perUnit() const { return best / units; }
    double spread() const { return worst / best - 1.0; }
};

// A probe of run(iterations), which returns seconds. Iterations double (eight-fold while a run is
// under a sixteenth of the target) from 64 until one run takes at least targetSeconds, which also
// warms code and data. unitsPerIteration: what one iteration does.
Probe makeProbe(std::function<double(std::uint64_t)> run, double unitsPerIteration, double targetSeconds)
{
    std::uint64_t iterations = 64;
    for (double seconds = run(iterations); seconds < targetSeconds; seconds = run(iterations))
        iterations *= seconds < targetSeconds / 16 ? 8 : 2;
    Probe probe;
    probe.run = [run = std::move(run), iterations] { return run(iterations); };
    probe.units = unitsPerIteration * static_cast<double>(iterations);
    return probe;
}

// Seconds for one call of work().
template <class Work>
double timed(Work&& work)
{
    auto start = MeasureClock::now();
    work();
    return std::chrono::duration<double>(MeasureClock::now() - start).count();
}

// Runs every probe once per round for rounds rounds, interleaved, updating best and worst.
void runRounds(std::span<Probe> probes, int rounds)
{
    for (int round = 0; round < rounds; ++round)
        for (Probe& probe : probes) {
            double seconds = probe.run();
            probe.best = std::min(probe.best, seconds);
            probe.worst = std::max(probe.worst, seconds);
        }
}

enum class MeasureOp { fadd,
                       fmul,
                       fma,
                       fdiv,
                       iadd,
                       imul };
enum class MeasureWidth { scalar,
                          v128,
                          v256 };
constexpr std::array<const char*, 6> measureOpNames = { "fadd", "fmul", "fma", "fdiv", "iadd", "imul" };
constexpr std::array<const char*, 3> measureWidthNames = { "scalar", "v128", "v256" };

constexpr bool measureIsInt(MeasureOp op) { return op == MeasureOp::iadd || op == MeasureOp::imul; }
// FMA and 256-bit kernels need the AVX2 + FMA tier; the rest run on the x86-64 baseline (SSE2).
constexpr bool measureNeedsWide(MeasureOp op, MeasureWidth width) { return op == MeasureOp::fma || width == MeasureWidth::v256; }

template <MeasureOp op, MeasureWidth width>
using MeasureValue = std::conditional_t<
    width == MeasureWidth::scalar, std::conditional_t<measureIsInt(op), std::uint64_t, double>,
    std::conditional_t<width == MeasureWidth::v128, std::conditional_t<measureIsInt(op), __m128i, __m128d>,
                       std::conditional_t<measureIsInt(op), __m256i, __m256d>>>;

// The kernel bodies are macros because a target attribute cannot depend on a template parameter and
// the AVX2 intrinsics must be compiled inside a function that has it: one body, stamped once per
// tier. V, op and width are the names the stamped template defines.

// Sets x to real in every lane of a floating-point V, or integer in every 64-bit lane of an integer
// V.
#define FORGE_MEASURE_SET(x, real, integer)                                 \
    if constexpr (width == MeasureWidth::scalar) {                          \
        if constexpr (std::is_same_v<V, double>) x = real;                  \
        else x = static_cast<V>(integer);                                   \
    } else if constexpr (width == MeasureWidth::v128) {                     \
        if constexpr (std::is_same_v<V, __m128d>) x = _mm_set1_pd(real);    \
        else x = _mm_set1_epi64x(integer);                                  \
    } else {                                                                \
        if constexpr (std::is_same_v<V, __m256d>) x = _mm256_set1_pd(real); \
        else x = _mm256_set1_epi64x(integer);                               \
    }

// An empty asm that "changes" x: the compiler cannot fold, reassociate or vectorize across it, nor
// know the value of x after it. It emits no instruction (checked in the compiled listing).
#define FORGE_MEASURE_BARRIER(x)                                                    \
    if constexpr (std::is_same_v<V, std::uint64_t>) __asm__ volatile("" : "+r"(x)); \
    else __asm__ volatile("" : "+x"(x))

// x = one operation of class op on x, with constants c (and d for fma). fdiv divides c by x so the
// operands are full-mantissa values that alternate between two numbers; the others keep x constant.
// Integer vector multiply is pmuludq (32 x 32 -> 64, SSE2): pmulld needs SSE4.1 and is two uops.
#define FORGE_MEASURE_STEP(x)                                                         \
    if constexpr (width == MeasureWidth::scalar) {                                    \
        if constexpr (op == MeasureOp::fadd || op == MeasureOp::iadd) x = x + c;      \
        else if constexpr (op == MeasureOp::fmul || op == MeasureOp::imul) x = x * c; \
        else if constexpr (op == MeasureOp::fma) x = __builtin_fma(x, c, d);          \
        else x = c / x;                                                               \
    } else if constexpr (width == MeasureWidth::v128) {                               \
        if constexpr (op == MeasureOp::fadd) x = _mm_add_pd(x, c);                    \
        else if constexpr (op == MeasureOp::fmul) x = _mm_mul_pd(x, c);               \
        else if constexpr (op == MeasureOp::fma) x = _mm_fmadd_pd(x, c, d);           \
        else if constexpr (op == MeasureOp::fdiv) x = _mm_div_pd(c, x);               \
        else if constexpr (op == MeasureOp::iadd) x = _mm_add_epi64(x, c);            \
        else x = _mm_mul_epu32(x, c);                                                 \
    } else {                                                                          \
        if constexpr (op == MeasureOp::fadd) x = _mm256_add_pd(x, c);                 \
        else if constexpr (op == MeasureOp::fmul) x = _mm256_mul_pd(x, c);            \
        else if constexpr (op == MeasureOp::fma) x = _mm256_fmadd_pd(x, c, d);        \
        else if constexpr (op == MeasureOp::fdiv) x = _mm256_div_pd(c, x);            \
        else if constexpr (op == MeasureOp::iadd) x = _mm256_add_epi64(x, c);         \
        else x = _mm256_mul_epu32(x, c);                                              \
    }

// Defines name<op, width, chains>(iterations): iterations x measureUnroll x chains operations of
// class op, in chains independent dependency chains. One chain gives latency; enough chains give
// throughput. features: the target attribute of the tier.
#define FORGE_MEASURE_KERNEL(name, features)                                                              \
    template <MeasureOp op, MeasureWidth width, int chains>                                               \
    __attribute__((target(features), noinline)) void name(std::uint64_t iterations)                       \
    {                                                                                                     \
        using V = MeasureValue<op, width>;                                                                \
        constexpr double realA = op == MeasureOp::fdiv ? 0.8 : 1.0;                                       \
        constexpr double realC = op == MeasureOp::fadd ? 0.0 : op == MeasureOp::fdiv ? 1.2345678901234567 \
                                                                                     : 1.0;               \
        constexpr long long intA = op == MeasureOp::imul ? 3 : 1;                                         \
        constexpr long long intC = op == MeasureOp::iadd ? 0 : 1;                                         \
        V a[chains], c, d;                                                                                \
        for (V& x : a) {                                                                                  \
            FORGE_MEASURE_SET(x, realA, intA)                                                             \
        }                                                                                                 \
        FORGE_MEASURE_SET(c, realC, intC)                                                                 \
        FORGE_MEASURE_SET(d, 0.0, 0)                                                                      \
        FORGE_MEASURE_BARRIER(c);                                                                         \
        FORGE_MEASURE_BARRIER(d);                                                                         \
        for (std::uint64_t i = 0; i < iterations; ++i) {                                                  \
            _Pragma("clang loop unroll(full)") for (int rep = 0; rep < measureUnroll; ++rep)              \
            {                                                                                             \
                _Pragma("clang loop unroll(full)") for (int k = 0; k < chains; ++k)                       \
                {                                                                                         \
                    FORGE_MEASURE_STEP(a[k])                                                              \
                    FORGE_MEASURE_BARRIER(a[k]);                                                          \
                }                                                                                         \
            }                                                                                             \
        }                                                                                                 \
    }

// Defines name(base, bytes, passes): passes sequential read passes over bytes (a multiple of 8 *
// sizeof(V)) with eight independent accumulators, so latency of the add never limits it. The memory
// clobber stops the compiler hoisting the loads out of the pass loop.
#define FORGE_MEASURE_READ_KERNEL(name, features, V, load, add)                                                        \
    __attribute__((target(features), noinline)) void name(const void* base, std::uint64_t bytes, std::uint64_t passes) \
    {                                                                                                                  \
        V acc[8] = {};                                                                                                 \
        const unsigned char* end = static_cast<const unsigned char*>(base) + bytes;                                    \
        for (std::uint64_t pass = 0; pass < passes; ++pass) {                                                          \
            for (const unsigned char* p = static_cast<const unsigned char*>(base); p < end; p += 8 * sizeof(V)) {      \
                for (int j = 0; j < 8; ++j)                                                                            \
                    acc[j] = add(acc[j], load(reinterpret_cast<const V*>(p) + j));                                     \
            }                                                                                                          \
            __asm__ volatile("" ::: "memory");                                                                         \
        }                                                                                                              \
        for (V& x : acc)                                                                                               \
            __asm__ volatile("" : "+x"(x));                                                                            \
    }

// Defines name(base, bytes, passes): passes sequential write passes over bytes (a multiple of 8 *
// sizeof(V)) of one value, as FORGE_MEASURE_READ_KERNEL reads them. The value is opaque, so the
// stores cannot become a `memset`, and the memory clobber keeps each pass's stores.
#define FORGE_MEASURE_WRITE_KERNEL(name, features, V, store, set)                                                \
    __attribute__((target(features), noinline)) void name(void* base, std::uint64_t bytes, std::uint64_t passes) \
    {                                                                                                            \
        V value = set(static_cast<long long>(passes));                                                           \
        __asm__ volatile("" : "+x"(value));                                                                      \
        unsigned char* end = static_cast<unsigned char*>(base) + bytes;                                          \
        for (std::uint64_t pass = 0; pass < passes; ++pass) {                                                    \
            for (unsigned char* p = static_cast<unsigned char*>(base); p < end; p += 8 * sizeof(V)) {            \
                for (int j = 0; j < 8; ++j)                                                                      \
                    store(reinterpret_cast<V*>(p) + j, value);                                                   \
            }                                                                                                    \
            __asm__ volatile("" ::: "memory");                                                                   \
        }                                                                                                        \
    }

constexpr int measureUnroll = 4;
// More chains than latency x units on any x86-64 core: the slowest case, fma at 4 cycles x 2 units,
// needs 8; fdiv, imul and the vector integer multiply need fewer.
constexpr int measureChains = 12;

FORGE_MEASURE_KERNEL(measureKernelBase, "sse2")
FORGE_MEASURE_KERNEL(measureKernelWide, "avx2,fma")
FORGE_MEASURE_READ_KERNEL(measureReadBase, "sse2", __m128i, _mm_loadu_si128, _mm_add_epi64)
FORGE_MEASURE_READ_KERNEL(measureReadWide, "avx2", __m256i, _mm256_loadu_si256, _mm256_add_epi64)
FORGE_MEASURE_WRITE_KERNEL(measureWriteBase, "sse2", __m128i, _mm_storeu_si128, _mm_set1_epi64x)
FORGE_MEASURE_WRITE_KERNEL(measureWriteWide, "avx2", __m256i, _mm256_storeu_si256, _mm256_set1_epi64x)

// Issue slots per iteration of measureIssue: 192 instructions and the loop's dec and jnz, which the
// core issues as one (macro-fusion).
constexpr double measureIssueSlots = 193;

// iterations x measureIssueSlots issue slots of independent single-cycle work that no execution
// unit limits: 64-bit adds to four registers alternating with 4-byte `nopl`, which takes an issue
// slot and no execution port. Adds alone run at the integer units' rate (3.9 a cycle on an
// i5-1035G4, which has 4); there `nopl` alone, zero idioms, this mix and adds with loads all ran
// 4.95.
__attribute__((noinline)) void measureIssue(std::uint64_t iterations)
{
    __asm__ volatile("1:\n\t"
                     ".rept 24\n\t"
                     "addq $1, %%r8\n\tnopl 0(%%rax)\n\taddq $1, %%r9\n\tnopl 0(%%rax)\n\t"
                     "addq $1, %%r10\n\tnopl 0(%%rax)\n\taddq $1, %%r11\n\tnopl 0(%%rax)\n\t"
                     ".endr\n\t"
                     "decq %0\n\t"
                     "jnz 1b"
                     : "+r"(iterations)
                     :
                     : "r8", "r9", "r10", "r11", "cc");
}

using OpKernel = void (*)(std::uint64_t);

// {latency kernel, throughput kernel} for the operation class and width numbered index (class * 3 +
// width).
template <std::size_t index>
std::array<OpKernel, 2> opKernels()
{
    constexpr MeasureOp op = static_cast<MeasureOp>(index / 3);
    constexpr MeasureWidth width = static_cast<MeasureWidth>(index % 3);
    if constexpr (measureNeedsWide(op, width))
        return { &measureKernelWide<op, width, 1>, &measureKernelWide<op, width, measureChains> };
    else
        return { &measureKernelBase<op, width, 1>, &measureKernelBase<op, width, measureChains> };
}

const std::array<std::array<OpKernel, 2>, 18>& opKernelTable()
{
    static const auto table = []<std::size_t... index>(std::index_sequence<index...>) {
        return std::array<std::array<OpKernel, 2>, sizeof...(index)>{ opKernels<index>()... };
    }(std::make_index_sequence<18>{});
    return table;
}

struct CpuidRegisters {
    std::uint32_t a = 0, b = 0, c = 0, d = 0;
};

CpuidRegisters cpuid(std::uint32_t leaf, std::uint32_t subleaf)
{
    CpuidRegisters r;
#ifdef _WIN32
    int regs[4];
    __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
    r = { static_cast<std::uint32_t>(regs[0]), static_cast<std::uint32_t>(regs[1]), static_cast<std::uint32_t>(regs[2]),
          static_cast<std::uint32_t>(regs[3]) };
#else
    __cpuid_count(leaf, subleaf, r.a, r.b, r.c, r.d);
#endif
    return r;
}

// Whether the 256-bit/FMA tier may run on this CPU and OS.
bool cpuHasWideTier()
{
    CpuidRegisters leaf1 = cpuid(1, 0);
    std::uint64_t xcr0 = 0;
    if (leaf1.c >> 27 & 1) { // OSXSAVE: XGETBV is legal only when it is set
        std::uint32_t low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0u));
        xcr0 = static_cast<std::uint64_t>(high) << 32 | low;
    }
    std::uint32_t ebx7 = cpuid(0, 0).a >= 7 ? cpuid(7, 0).b : 0;
    return measureHasAvx2Fma(leaf1.c, ebx7, xcr0);
}

std::string cpuBrand()
{
    if (cpuid(0x80000000u, 0).a < 0x80000004u) return "unknown";
    char text[49] = {};
    for (std::uint32_t i = 0; i < 3; ++i) {
        CpuidRegisters r = cpuid(0x80000002u + i, 0);
        std::memcpy(text + 16 * i, &r, 16);
    }
    std::string brand = text;
    brand.erase(0, brand.find_first_not_of(' '));
    brand.erase(brand.find_last_not_of(' ') + 1);
    return brand;
}

// The logical processors this process may run on (Windows: the current processor group only).
std::vector<unsigned> allowedProcessors()
{
    std::vector<unsigned> cpus;
#ifdef _WIN32
    DWORD_PTR process = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system))
        for (unsigned bit = 0; bit < 64; ++bit)
            if (process >> bit & 1) cpus.push_back(bit);
#else
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) == 0)
        for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu)
            if (CPU_ISSET(cpu, &set)) cpus.push_back(cpu);
#endif
    return cpus;
}

// Pins the calling thread to one logical processor; false when the OS refuses.
bool pinThisThread(unsigned cpu)
{
#ifdef _WIN32
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{ 1 } << cpu) != 0;
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#endif
}

// One-way ns to move a cache line between logical processors a and b: two pinned threads take turns
// writing one atomic counter in its own cache line, roundTrips times; a round trip is two one-way
// moves, so one-way is the elapsed time over 2 x roundTrips. The two directions are not told apart
// (one number per unordered pair). No pause instruction in the wait: on Skylake-class cores it
// takes about 140 cycles, which would be added to every move.
std::expected<double, std::string> bounceLine(unsigned a, unsigned b, std::uint64_t roundTrips)
{
    struct alignas(64) Line {
        std::atomic<std::uint64_t> flag{ 0 };
    } line;
    std::atomic<int> ready{ 0 }, go{ 0 };
    std::atomic<bool> pinFailed{ false };
    double seconds = 0.0;
    auto arrive = [&](unsigned cpu) {
        if (!pinThisThread(cpu)) pinFailed = true;
        ++ready;
        while (go.load() == 0) std::this_thread::yield();
    };
    std::thread responder([&] {
        arrive(b);
        if (go.load() != 1) return;
        for (std::uint64_t i = 1; i <= roundTrips; ++i) {
            while (line.flag.load(std::memory_order_acquire) != 2 * i - 1) {
            }
            line.flag.store(2 * i, std::memory_order_release);
        }
    });
    std::thread starter([&] {
        arrive(a);
        if (go.load() != 1) return;
        auto start = MeasureClock::now();
        for (std::uint64_t i = 1; i <= roundTrips; ++i) {
            line.flag.store(2 * i - 1, std::memory_order_release);
            while (line.flag.load(std::memory_order_acquire) != 2 * i) {
            }
        }
        seconds = std::chrono::duration<double>(MeasureClock::now() - start).count();
    });
    while (ready.load() < 2) std::this_thread::yield();
    go = pinFailed ? 2 : 1;
    responder.join();
    starter.join();
    if (pinFailed) return std::unexpected("cannot pin a thread to logical processor " + std::to_string(a) + " or " + std::to_string(b));
    return seconds / (2.0 * static_cast<double>(roundTrips)) * 1e9;
}

struct AlignedFree {
    void operator()(unsigned char* p) const { ::operator delete(p, std::align_val_t{ 4096 }); }
};
using AlignedBytes = std::unique_ptr<unsigned char, AlignedFree>;

AlignedBytes allocateAligned(std::uint64_t bytes)
{
    return AlignedBytes(static_cast<unsigned char*>(::operator new(bytes, std::align_val_t{ 4096 })));
}

// Fills buffer with one pointer per chosen line, each to the next chosen line of one cycle, so that
// following the pointers is a chain of dependent loads. bytes: the buffer's size. pageLocal: the
// cycle is measurePageWalk's order, else one random cycle through every line (measureChaseCycle)
// that no prefetcher can predict. Returns the first line's address.
std::uintptr_t buildChase(unsigned char* buffer, std::uint64_t bytes, unsigned lineBytes, std::uint64_t seed, bool pageLocal)
{
    const std::size_t lines = bytes / lineBytes;
    std::vector<std::uint32_t> order;
    if (pageLocal) {
        order = measurePageWalk(lines, lineBytes, 4096, seed);
    } else {
        std::vector<std::uint32_t> next = measureChaseCycle(lines, seed);
        for (std::uint32_t line = 0; order.empty() || line != 0; line = next[line])
            order.push_back(line);
    }
    for (std::size_t k = 0; k < order.size(); ++k) {
        std::uintptr_t target = reinterpret_cast<std::uintptr_t>(buffer) + std::size_t{ order[(k + 1) % order.size()] } * lineBytes;
        std::memcpy(buffer + std::size_t{ order[k] } * lineBytes, &target, sizeof(target));
    }
    return reinterpret_cast<std::uintptr_t>(buffer) + std::size_t{ order[0] } * lineBytes;
}

// Follows steps pointers from p and returns the address reached.
__attribute__((noinline)) std::uintptr_t chase(std::uintptr_t p, std::uint64_t steps)
{
    for (std::uint64_t i = 0; i < steps; ++i)
        p = *reinterpret_cast<const std::uintptr_t*>(p);
    return p;
}

// A probe of load-to-use latency over a chase built by buildChase: units are loads. warmLines: the
// lines of the buffer, which are walked (up to four times the timed steps) before each timed run so
// the buffer is in whatever level holds it; 0 for no warm-up (memory).
Probe chaseProbe(std::uintptr_t start, std::size_t warmLines, double targetSeconds)
{
    auto position = std::make_shared<std::uintptr_t>(start);
    return makeProbe(
        [position, warmLines](std::uint64_t steps) {
            *position = chase(*position, std::min<std::uint64_t>(warmLines, 4 * steps));
            return timed([&] { *position = chase(*position, steps); });
        },
        1.0, targetSeconds);
}

// A probe of sequential bandwidth over bytes of base: units are bytes. kernel(base, bytes, passes)
// reads or writes them passes times; one untimed pass first.
template <typename Kernel>
Probe bandwidthProbe(Kernel kernel, unsigned char* base, std::uint64_t bytes, double targetSeconds)
{
    return makeProbe(
        [=](std::uint64_t passes) {
            kernel(base, bytes, 1);
            return timed([&] { kernel(base, bytes, passes); });
        },
        static_cast<double>(bytes), targetSeconds);
}

// The core clock probe: a chain of dependent 64-bit adds. A dependent add takes one cycle on every
// x86-64 core since the Pentium 4's successors: Intel 64 and IA-32 Optimization Reference Manual,
// instruction latency tables (ADD r64, r64: latency 1); Agner Fog, "Instruction tables"; uops.info.
// The register operand is opaque to the compiler, so no immediate-add collapsing at rename applies.
Probe clockProbe(double targetSeconds)
{
    return makeProbe(
        [](std::uint64_t iterations) { return timed([&] { measureKernelBase<MeasureOp::iadd, MeasureWidth::scalar, 1>(iterations); }); },
        measureUnroll, targetSeconds);
}

// Core cycles per second from a clockProbe, or a named error when it is implausible.
std::expected<double, std::string> clockHz(const Probe& clock)
{
    double hz = 1.0 / clock.perUnit();
    if (!(hz > 1e8 && hz < 2e10)) return std::unexpected("core clock measured as " + fixed(hz / 1e9, 3) + " GHz: not credible");
    return hz;
}

struct Timing {
    bool quick;
    int rounds;
    double opSeconds, chaseSeconds, readSeconds;
};

std::expected<void, std::string> measureOps(const Timing& timing, bool wide, Sink progress, MachineModel& model, double& hz)
{
    say(progress, "measure: operations\n");
    std::vector<Probe> probes;
    probes.push_back(clockProbe(timing.opSeconds * 3));
    probes.push_back(makeProbe([](std::uint64_t iterations) { return timed([&] { measureIssue(iterations); }); }, measureIssueSlots, timing.opSeconds));
    constexpr std::size_t firstOp = 2;
    std::vector<std::size_t> indices;
    for (std::size_t index = 0; index < 18; ++index) {
        if (measureNeedsWide(static_cast<MeasureOp>(index / 3), static_cast<MeasureWidth>(index % 3)) && !wide) continue;
        indices.push_back(index);
        for (OpKernel kernel : opKernelTable()[index])
            probes.push_back(makeProbe(
                [kernel](std::uint64_t iterations) { return timed([&] { kernel(iterations); }); },
                measureUnroll * (kernel == opKernelTable()[index][0] ? 1 : measureChains), timing.opSeconds));
    }
    runRounds(probes, timing.rounds);
    auto clockResult = clockHz(probes[0]);
    if (!clockResult) return std::unexpected(clockResult.error());
    hz = *clockResult;
    model.cyclesPerSecond = hz;
    model.clockMethod = "minimum over interleaved runs of a chain of dependent 64-bit adds, taken as 1 cycle each; cycles elsewhere use the clock measured in the same phase";
    model.issuePerCycle = 1.0 / (probes[1].perUnit() * hz);
    for (std::size_t n = 0; n < indices.size(); ++n) {
        const Probe& latency = probes[firstOp + 2 * n];
        const Probe& throughput = probes[firstOp + 1 + 2 * n];
        model.ops.push_back({ std::string(measureOpNames[indices[n] / 3]) + "." + measureWidthNames[indices[n] % 3],
                              latency.perUnit() * hz, 1.0 / (throughput.perUnit() * hz),
                              std::max(latency.spread(), throughput.spread()) });
    }
    return {};
}

std::expected<void, std::string> measureCaches(const Timing& timing, bool wide, const MeasurePlan& plan, Sink progress, MachineModel& model)
{
    say(progress, "measure: caches\n");
    const std::vector<std::uint64_t>& sizes = plan.sizes;
    std::vector<AlignedBytes> buffers;
    std::vector<Probe> probes;
    probes.push_back(clockProbe(timing.opSeconds * 3));
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        const bool pageLocal = sizes[i] >= measurePageLocalBytes;
        const std::uint64_t span = measureChaseSpan(sizes[i], plan.lineBytes);
        buffers.push_back(allocateAligned(span));
        std::uintptr_t start = buildChase(buffers.back().get(), span, plan.lineBytes, 1000 + i, pageLocal);
        probes.push_back(chaseProbe(start, sizes[i] / plan.lineBytes, timing.chaseSeconds));
    }
    // Bandwidth probes: one per level, over the same buffers.
    for (std::size_t pick : plan.picked)
        probes.push_back(bandwidthProbe(wide ? measureReadWide : measureReadBase, buffers[pick].get(), sizes[pick], timing.readSeconds));
    // Store bandwidth of the first data cache alone, over a buffer of its own of the read probe's
    // size: the read probe's buffer holds a chase.
    AlignedBytes written = allocateAligned(sizes[plan.picked[0]]);
    probes.push_back(bandwidthProbe(wide ? measureWriteWide : measureWriteBase, written.get(), sizes[plan.picked[0]], timing.readSeconds));
    runRounds(probes, timing.rounds);
    auto clockResult = clockHz(probes[0]);
    if (!clockResult) return std::unexpected(clockResult.error());
    for (std::size_t n = 0; n < plan.levels.size(); ++n) {
        MachineCache& cache = model.caches[plan.levels[n]];
        const Probe& latency = probes[1 + plan.picked[n]];
        const Probe& read = probes[1 + sizes.size() + n];
        cache.latencyCycles = latency.perUnit() * *clockResult;
        cache.readBytesPerCycle = 1.0 / (read.perUnit() * *clockResult);
        cache.spread = std::max(latency.spread(), read.spread());
    }
    const Probe& write = probes.back();
    MachineCache& first = model.caches[plan.levels[0]];
    first.writeBytesPerCycle = 1.0 / (write.perUnit() * *clockResult);
    first.spread = std::max(first.spread, write.spread());
    return {};
}

std::expected<void, std::string> measureMemory(const Timing& timing, bool wide, const MeasurePlan& plan, Sink progress, MachineModel& model)
{
    if (!plan.memoryUnmeasured.empty()) {
        say(progress, "measure: memory not measured: " + plan.memoryUnmeasured + "\n");
        model.memoryUnmeasured = plan.memoryUnmeasured;
        return {};
    }
    say(progress, "measure: memory\n");
    AlignedBytes buffer = allocateAligned(plan.memoryBytes);
    std::uintptr_t start = buildChase(buffer.get(), plan.memoryBytes, plan.lineBytes, 99, false);
    std::vector<Probe> probes;
    probes.push_back(clockProbe(timing.opSeconds * 3));
    probes.push_back(chaseProbe(start, 0, timing.chaseSeconds));
    probes.push_back(bandwidthProbe(wide ? measureReadWide : measureReadBase, buffer.get(), plan.memoryBytes / 256 * 256, timing.readSeconds));
    runRounds(probes, timing.rounds);
    auto clockResult = clockHz(probes[0]);
    if (!clockResult) return std::unexpected(clockResult.error());
    model.memoryLatencyNs = probes[1].perUnit() * 1e9;
    model.memoryReadGBs = 1.0 / probes[2].perUnit() / 1e9;
    model.memorySpread = std::max(probes[1].spread(), probes[2].spread());
    return {};
}

std::expected<void, std::string> measureCoreToCore(const Timing& timing, Sink progress, MachineModel& model)
{
    say(progress, "measure: core to core\n");
    model.coreLogical = allowedProcessors();
    const std::size_t n = model.coreLogical.size();
    if (n == 0) return std::unexpected("cannot read which logical processors this process may use");
    model.logical = static_cast<unsigned>(n);
    model.coreNs.assign(n, std::vector<double>(n, 0.0));
    std::vector<std::vector<double>> best(n, std::vector<double>(n, std::numeric_limits<double>::infinity()));
    const int sweeps = timing.quick ? 1 : 3;
    const std::uint64_t roundTrips = timing.quick ? 500 : 20000;
    for (int sweep = 0; sweep < sweeps; ++sweep)
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t j = i + 1; j < n; ++j) {
                auto ns = bounceLine(model.coreLogical[i], model.coreLogical[j], roundTrips);
                if (!ns) return std::unexpected(ns.error());
                best[i][j] = std::min(best[i][j], *ns);
            }
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = i + 1; j < n; ++j)
            model.coreNs[i][j] = model.coreNs[j][i] = best[i][j];
    return {};
}
} // namespace

std::expected<MachineModel, std::string> measureMachine(bool quick, Sink progress)
{
    try {
        const Timing timing{ quick, quick ? 2 : 5, quick ? 0.0003 : 0.005, quick ? 0.0002 : 0.003, quick ? 0.0003 : 0.004 };
        const bool wide = cpuHasWideTier();
        MachineModel model;
        model.cpuName = cpuBrand();
        auto caches = hardwareCaches();
        if (!caches) return std::unexpected(caches.error());
        model.caches = *caches;
        auto plan = measurePlan(model.caches, quick);
        if (!plan) return std::unexpected(plan.error());
        double hz = 0.0;
        if (auto done = measureOps(timing, wide, progress, model, hz); !done) return std::unexpected(done.error());
        if (auto done = measureCaches(timing, wide, *plan, progress, model); !done) return std::unexpected(done.error());
        if (auto done = measureMemory(timing, wide, *plan, progress, model); !done) return std::unexpected(done.error());
        if (auto done = measureCoreToCore(timing, progress, model); !done) return std::unexpected(done.error());
        return model;
    } catch (const std::bad_alloc&) {
        return std::unexpected("out of memory for the measurement buffers");
    }
}
#endif

int hardwareCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (!args.empty() && args[0] == "measure")
        return measureCommand(args.subspan(1), out, err);
    auto parsed = parseHardwareArgs(args);
    if (!parsed)
    {
        say(err, parsed.error() + "\n");
        return 2;
    }
    if (parsed->help)
    {
        sayHelp(out, hardwareUsage());
        return 0;
    }
#ifdef _WIN32
    return hardwareReportNative(parsed->sections, out, err);
#else
    say(err, "forge hardware: only Windows is supported\n");
    return 1;
#endif
}