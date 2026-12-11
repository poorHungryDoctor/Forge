// Tests of hardware.cpp, run by tests.cpp.
#include "tests.h"

namespace {
void hardwareReportsTopologyOrUnsupportedPlatform()
{
    Result help = runForge({ "hardware", "--help" });
    CHECK(help.code == 0);
    CHECK(help.err.empty());
    CHECK(help.out.starts_with("usage: forge hardware"));
    CHECK(help.out.find("--all") != std::string::npos);

    Result invalid = runForge({ "hardware", "extra" });
    CHECK(invalid.code == 2);
    CHECK(invalid.out.empty());
    CHECK(invalid.err == "forge hardware: unknown option or section 'extra'\n");

    Result report = runForge({ "hardware" });
#ifdef _WIN32
    CHECK(report.code == 0);
    CHECK(report.err.empty());
    auto doc = parseJson(report.out);
    CHECK(doc.has_value() && doc->isObject());
    // Legacy top-level keys remain intact on bare `forge hardware`
    CHECK(doc->get("cpu") && doc->get("cpu")->get("usableInstructions") && doc->get("cpu")->get("clocks"));
    // The vendor CPUID spells, against Windows' own record of it.
    wchar_t vendor[64] = {};
    DWORD vendorBytes = sizeof vendor;
    CHECK(RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"VendorIdentifier",
                       RRF_RT_REG_SZ, nullptr, vendor, &vendorBytes) == ERROR_SUCCESS);
    const JsonValue* reported = doc->get("cpu") ? doc->get("cpu")->get("vendor") : nullptr;
    CHECK(reported && reported->strOr() == utf16ToUtf8(vendor));
    CHECK(doc->get("physicalCores") && doc->get("logicalProcessors"));
    CHECK(doc->get("groups") && doc->get("packages") && doc->get("cores"));
    CHECK(doc->get("numaNodes") && doc->get("caches"));
    CHECK(doc->get("memory") && doc->get("memory")->get("totalPhysicalBytes") && doc->get("memory")->get("dimms"));
    CHECK(doc->get("dxgi") && doc->get("dxgi")->get("status") && doc->get("cuda") && doc->get("cuda")->get("status"));
    // Fast new sections present; slow thermals excluded from default
    CHECK(doc->get("system") && doc->get("system")->get("firmwareType"));
    CHECK(doc->get("displays") && doc->get("displays")->get("displays"));
    CHECK(doc->get("storage") && doc->get("storage")->get("disks") && doc->get("storage")->get("volumes"));
    CHECK(doc->get("network") && doc->get("network")->get("adapters"));
    CHECK(doc->get("pci") && doc->get("pci")->get("devices"));
    CHECK(doc->get("usb") && doc->get("usb")->get("devices"));
    CHECK(doc->get("power") && doc->get("power")->get("batteries"));
    CHECK(doc->get("problems") && doc->get("problems")->get("totalPresentDevices"));
    CHECK(!doc->get("thermals"));

    // Real-hardware invariants on the host machine
    if (auto* storage = doc->get("storage")) {
        auto* disks = storage->get("disks");
        auto* vols = storage->get("volumes");
        CHECK(disks && disks->isArray() && !disks->arrVal.empty());
        CHECK(vols && vols->isArray() && !vols->arrVal.empty());
        if (!disks->arrVal.empty()) {
            const auto& d0 = disks->arrVal[0];
            CHECK(d0.get("sizeBytes") && d0.get("sizeBytes")->intOr(0) > 0);
            CHECK(d0.get("busType") && !d0.get("busType")->strOr().empty());
        }
    }
    if (auto* pci = doc->get("pci"); pci && pci->get("devices") && !pci->get("devices")->arrVal.empty()) {
        bool anyClass = false, anyVendor = false;
        for (const auto& d : pci->get("devices")->arrVal) {
            if (d.get("class") && !d.get("class")->strOr().empty()) anyClass = true;
            if (d.get("vendorId") && d.get("vendorId")->strOr().starts_with("0x")) anyVendor = true;
        }
        CHECK(anyClass && anyVendor);
    }
    if (auto* problems = doc->get("problems"))
        CHECK(problems->get("totalPresentDevices")->intOr(0) > 0);

    // Selective section isolation: `forge hardware storage` emits only `storage`
    Result onlyStorage = runForge({ "hardware", "storage" });
    CHECK(onlyStorage.code == 0 && onlyStorage.err.empty());
    auto sdoc = parseJson(onlyStorage.out);
    CHECK(sdoc.has_value() && sdoc->objKeys.size() == 1 && sdoc->get("storage") != nullptr);

    // Explicit `thermals` section and `--all`
    Result therm = runForge({ "hardware", "thermals" });
    CHECK(therm.code == 0 && therm.err.empty());
    auto tdoc = parseJson(therm.out);
    CHECK(tdoc.has_value() && tdoc->objKeys.size() == 1 && tdoc->get("thermals") && tdoc->get("thermals")->get("zones"));

    Result allRep = runForge({ "hardware", "--all" });
    CHECK(allRep.code == 0 && allRep.err.empty());
    auto adoc = parseJson(allRep.out);
    CHECK(adoc.has_value() && adoc->get("cpu") && adoc->get("storage") && adoc->get("thermals"));
#else
    CHECK(report.code == 1);
    CHECK(report.out.empty());
    CHECK(report.err == "forge hardware: only Windows is supported\n");
#endif
}

void hardwarePureParsersAndCli()
{
    // CLI parsing
    {
        auto def = parseHardwareArgs({});
        CHECK(def.has_value() && !def->help && !def->explicitSections);
        CHECK(def->sections == HARDWARE_SECTION_FAST_DEFAULT);
        CHECK((def->sections & HARDWARE_SECTION_THERMALS) == 0);
        CHECK((def->sections & HARDWARE_SECTION_STORAGE) != 0);

        std::vector<std::string_view> allArgs{ "--all" };
        auto all = parseHardwareArgs(allArgs);
        CHECK(all.has_value() && !all->help && all->sections == HARDWARE_SECTION_ALL);
        CHECK((all->sections & HARDWARE_SECTION_THERMALS) != 0);

        std::vector<std::string_view> subArgs{ "storage", "pci", "storage" };
        auto sub = parseHardwareArgs(subArgs);
        CHECK(sub.has_value() && sub->explicitSections);
        CHECK(sub->sections == (HARDWARE_SECTION_STORAGE | HARDWARE_SECTION_PCI));

        std::vector<std::string_view> mixedAll{ "cpu", "--all" };
        auto ma = parseHardwareArgs(mixedAll);
        CHECK(ma.has_value() && ma->sections == HARDWARE_SECTION_ALL);

        std::vector<std::string_view> helpArgs{ "-h" };
        auto h = parseHardwareArgs(helpArgs);
        CHECK(h.has_value() && h->help);

        std::vector<std::string_view> badArgs{ "cpu", "bogus" };
        auto bad = parseHardwareArgs(badArgs);
        CHECK(!bad.has_value() && bad.error().find("bogus") != std::string::npos);
    }

    // Helper to append little-endian values into a byte vector
    auto put16 = [](std::vector<std::uint8_t>& b, std::uint16_t v) {
        b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    };
    auto put32 = [](std::vector<std::uint8_t>& b, std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            b.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
    };
    auto addStrs = [](std::vector<std::uint8_t>& b, std::initializer_list<std::string_view> strs) {
        if (strs.size() == 0) {
            b.push_back(0);
            b.push_back(0);
            return;
        }
        for (std::string_view s : strs) {
            b.insert(b.end(), s.begin(), s.end());
            b.push_back(0);
        }
        b.push_back(0);
    };

    // SMBIOS binary table parser
    {
        std::vector<std::uint8_t> table;
        // Type 0: BIOS (len 0x12)
        {
            std::vector<std::uint8_t> rec(0x12, 0);
            rec[0] = 0;
            rec[1] = 0x12;
            rec[4] = 1;
            rec[5] = 2;
            rec[8] = 3;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "Acme BIOS ", "1.2.3", "07/21/2025" });
        }
        // Type 1: System (len 0x1B)
        {
            std::vector<std::uint8_t> rec(0x1B, 0);
            rec[0] = 1;
            rec[1] = 0x1B;
            rec[4] = 1;
            rec[5] = 2;
            rec[6] = 3;
            rec[0x19] = 4;
            rec[0x1A] = 5;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "Acme Corp", "Workstation X", "RevA", "SKU-99", "Pro" });
        }
        // Type 2: Baseboard (len 0x08)
        {
            std::vector<std::uint8_t> rec(0x08, 0);
            rec[0] = 2;
            rec[1] = 0x08;
            rec[4] = 1;
            rec[5] = 2;
            rec[6] = 3;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "BoardMfg", "B550-Pro", "2.0" });
        }
        // Type 3: Chassis (len 0x09, type = 0x89 -> lock bit masked -> 9 = laptop)
        {
            std::vector<std::uint8_t> rec(0x09, 0);
            rec[0] = 3;
            rec[1] = 0x09;
            rec[4] = 1;
            rec[5] = 0x89;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "ChassisCo" });
        }
        // Type 4: Processor (len 0x1A)
        {
            std::vector<std::uint8_t> rec(0x1A, 0);
            rec[0] = 4;
            rec[1] = 0x1A;
            rec[4] = 1;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "AM5  " });
        }
        // Type 16: System Memory Array with 64-bit extended capacity (0x80000000 -> offset 0x0F)
        {
            std::vector<std::uint8_t> rec(0x17, 0);
            rec[0] = 16;
            rec[1] = 0x17;
            rec[5] = 3;
            rec[6] = 5; // single_bit_ecc
            std::uint32_t extMarker = 0x80000000u;
            std::memcpy(rec.data() + 7, &extMarker, 4);
            std::uint16_t slots = 4;
            std::memcpy(rec.data() + 13, &slots, 2);
            std::uint64_t cap = 256ull * 1024ull * 1024ull * 1024ull;
            std::memcpy(rec.data() + 15, &cap, 8);
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, {});
        }
        // Trailing Type 16 (non-system memory use=5, e.g. Flash) must NOT overwrite system RAM
        // array
        {
            std::vector<std::uint8_t> rec(0x0F, 0);
            rec[0] = 16;
            rec[1] = 0x0F;
            rec[5] = 5;
            rec[6] = 3;
            rec[13] = 99;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, {});
        }
        // Type 17 DIMM 0: 4096 MiB LPDDR4 Row of Chips, trailing spaces in part number
        {
            std::vector<std::uint8_t> rec(0x22, 0);
            rec[0] = 17;
            rec[1] = 0x22;
            std::uint16_t sz = 4096;
            std::memcpy(rec.data() + 0x0C, &sz, 2);
            rec[0x0E] = 11;
            rec[0x10] = 1;
            rec[0x11] = 2;
            rec[0x12] = 30;
            std::uint16_t spd = 4267;
            std::memcpy(rec.data() + 0x15, &spd, 2);
            rec[0x17] = 3;
            rec[0x1A] = 4;
            std::uint16_t cspd = 3733;
            std::memcpy(rec.data() + 0x20, &cspd, 2);
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "ChannelA-DIMM0", "BANK 0", "Samsung", "K4U6E3S4AA-MGCL     " });
        }
        // Type 17 DIMM 1: 64 GiB extended size (0x7FFF -> offset 0x1C), DDR5, empty bank
        {
            std::vector<std::uint8_t> rec(0x22, 0);
            rec[0] = 17;
            rec[1] = 0x22;
            std::uint16_t sz = 0x7FFFu;
            std::memcpy(rec.data() + 0x0C, &sz, 2);
            std::uint32_t extMib = 65536;
            std::memcpy(rec.data() + 0x1C, &extMib, 4);
            rec[0x0E] = 9;
            rec[0x10] = 1;
            rec[0x12] = 34;
            std::uint16_t spd = 6400;
            std::memcpy(rec.data() + 0x15, &spd, 2);
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "DIMM_B1" });
        }
        // Type 17 DIMM 2: empty slot (size == 0)
        {
            std::vector<std::uint8_t> rec(0x15, 0);
            rec[0] = 17;
            rec[1] = 0x15;
            rec[0x0E] = 13;
            rec[0x10] = 1;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "DIMM_B2" });
        }
        // Type 127: End of table + trailing junk byte that must be ignored
        {
            std::vector<std::uint8_t> rec = { 127, 4, 0, 0, 0, 0, 99 };
            table.insert(table.end(), rec.begin(), rec.end());
        }

        std::vector<std::uint8_t> raw = { 0, 3, 3, 0 };
        put32(raw, static_cast<std::uint32_t>(table.size()));
        raw.insert(raw.end(), table.begin(), table.end());

        auto parsed = parseSmbiosTable(raw);
        CHECK(parsed.has_value());
        CHECK(parsed->version == "3.3");
        CHECK(parsed->bios.vendor == "Acme BIOS" && parsed->bios.version == "1.2.3" && parsed->bios.releaseDate == "07/21/2025");
        CHECK(parsed->manufacturer == "Acme Corp" && parsed->product == "Workstation X" && parsed->sku == "SKU-99" && parsed->family == "Pro");
        CHECK(parsed->board.manufacturer == "BoardMfg" && parsed->board.product == "B550-Pro");
        CHECK(parsed->chassis.manufacturer == "ChassisCo" && parsed->chassis.type == "laptop");
        CHECK(parsed->processorSocket == "AM5");
        CHECK(parsed->memoryArray.present && parsed->memoryArray.slots == 4 && parsed->memoryArray.ecc == "single_bit_ecc");
        CHECK(parsed->memoryArray.maxCapacityBytes == 256ull * 1024ull * 1024ull * 1024ull);
        CHECK(parsed->dimms.size() == 3);
        CHECK(parsed->dimms[0].populated && parsed->dimms[0].sizeBytes == 4096ull * 1024ull * 1024ull);
        CHECK(parsed->dimms[0].type == "LPDDR4" && parsed->dimms[0].formFactor == "Row of Chips");
        CHECK(parsed->dimms[0].speedMtps == 4267u && parsed->dimms[0].configuredSpeedMtps == 3733u);
        CHECK(parsed->dimms[0].partNumber == "K4U6E3S4AA-MGCL");
        CHECK(parsed->dimms[1].populated && parsed->dimms[1].sizeBytes == 65536ull * 1024ull * 1024ull);
        CHECK(parsed->dimms[1].type == "DDR5" && parsed->dimms[1].formFactor == "DIMM" && parsed->dimms[1].speedMtps == 6400u);
        CHECK(!parsed->dimms[2].populated && parsed->dimms[2].sizeBytes == 0u && parsed->dimms[2].formFactor == "SODIMM");

        // Error cases: short header, bad len, unterminated string table
        std::vector<std::uint8_t> tooShort{ 0, 3, 3 };
        CHECK(!parseSmbiosTable(tooShort).has_value());
        std::vector<std::uint8_t> badLen{ 0, 3, 3, 0, 4, 0, 0, 0, 1, 2, 0, 0 };
        CHECK(!parseSmbiosTable(badLen).has_value());
        std::vector<std::uint8_t> unterm{ 0, 3, 3, 0, 6, 0, 0, 0, 1, 4, 0, 0, 'A', 0 };
        CHECK(!parseSmbiosTable(unterm).has_value());
    }

    // NVMe SMART / Health Information Log parser
    {
        std::vector<std::uint8_t> log(512, 0);
        log[0] = 0x05;
        std::uint16_t tempK = 293;
        std::memcpy(log.data() + 1, &tempK, 2);
        log[3] = 98;
        log[4] = 10;
        log[5] = 12;
        std::uint64_t rUnits = 100, wUnits = 200, cycles = 42, hours = 16496, unsafe = 7, media = 1, errs = 3;
        std::memcpy(log.data() + 32, &rUnits, 8);
        std::memcpy(log.data() + 48, &wUnits, 8);
        std::memcpy(log.data() + 112, &cycles, 8);
        std::memcpy(log.data() + 128, &hours, 8);
        std::memcpy(log.data() + 144, &unsafe, 8);
        std::memcpy(log.data() + 160, &media, 8);
        std::memcpy(log.data() + 176, &errs, 8);

        auto parsed = parseNvmeHealthLog(log);
        CHECK(parsed.has_value());
        CHECK(parsed->criticalWarning == 0x05);
        CHECK(parsed->temperatureCelsius == 20);
        CHECK(parsed->availableSparePercent == 98 && parsed->availableSpareThresholdPercent == 10 && parsed->percentageUsed == 12);
        CHECK(parsed->dataReadBytes == 51200000ull && parsed->dataWrittenBytes == 102400000ull);
        CHECK(parsed->powerCycles == 42 && parsed->powerOnHours == 16496 && parsed->unsafeShutdowns == 7);
        CHECK(parsed->mediaErrors == 1 && parsed->errorLogEntries == 3);

        // Zero temp -> nullopt; high 64-bit non-zero -> nullopt overflow guard; short buffer ->
        // error
        log[1] = 0;
        log[2] = 0;
        std::uint64_t hiOne = 1;
        std::memcpy(log.data() + 40, &hiOne, 8);
        auto edge = parseNvmeHealthLog(log);
        CHECK(edge.has_value() && !edge->temperatureCelsius.has_value() && !edge->dataReadBytes.has_value());
        std::vector<std::uint8_t> shortLog(100, 0);
        CHECK(!parseNvmeHealthLog(shortLog).has_value());
    }

    // Indirect INF string expander
    {
        CHECK(expandIndirectInfString("@oem12.inf,%desc%;Intel(R) Integrated Sensor Solution") ==
              "Intel(R) Integrated Sensor Solution");
        CHECK(expandIndirectInfString("@usbxhci.inf,%tok%;%1 USB %2 eXtensible Host Controller - %3 (Microsoft);(Intel(R),3.10,1.10)") ==
              "Intel(R) USB 3.10 eXtensible Host Controller - 1.10 (Microsoft)");
        CHECK(expandIndirectInfString("@pci.inf,%loc%;PCI bus %1, device %2, function %3;(0,18,0)") ==
              "PCI bus 0, device 18, function 0");
        CHECK(expandIndirectInfString("100%% ready %1 %9;(now)") == "100% ready now %9");
        CHECK(expandIndirectInfString("  Plain Device  ") == "Plain Device");
    }

    // PCI & USB ID parsers
    {
        auto pci = parsePciHardwareId("PCI\\VEN_1E0F&DEV_0001&SUBSYS_00011E0F&REV_0A\\4&35599581&0&00E8");
        CHECK(pci.vendorId == "0x1e0f" && pci.deviceId == "0x0001" && pci.subsystemId == "0x00011e0f" && pci.revision == "0x0a");
        auto pciBad = parsePciHardwareId("PCI\\VEN_12345&DEV_ZZ01");
        CHECK(pciBad.vendorId.empty() && pciBad.deviceId.empty());

        auto usb = parseUsbHardwareId("USB\\VID_045E&PID_09C2&REV_0100\\5&7993a9c&0&8");
        CHECK(usb.vendorId == "0x045e" && usb.productId == "0x09c2" && usb.revision == "0x0100");
        auto usbRoot = parseUsbHardwareId("USB\\ROOT_HUB30\\4&18b7230f&0&0");
        CHECK(usbRoot.vendorId.empty() && usbRoot.productId.empty());
    }

    // EDID manufacturer, GPT GUIDs, battery health
    {
        CHECK(decodeEdidManufacturer(0xe430) == "LGD");
        CHECK(decodeEdidManufacturer(0x0000).empty());
        CHECK(decodeEdidManufacturer(0xFFFF).empty());

        std::array<std::uint8_t, 16> efi = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
        std::array<std::uint8_t, 16> basic = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
        std::array<std::uint8_t, 16> custom = { 0x78, 0x56, 0x34, 0x12, 0xBC, 0x9A, 0xF0, 0xDE, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
        CHECK(classifyPartitionGuid(efi) == "efi_system");
        CHECK(classifyPartitionGuid(basic) == "basic_data");
        CHECK(classifyPartitionGuid(custom) == "12345678-9abc-def0-1122-334455667788");

        auto hp = batteryHealthPercent(35200, 43200);
        CHECK(hp.has_value() && *hp == 81.5);
        CHECK(!batteryHealthPercent(100, 0).has_value());
    }

    // PerfLib v2 Thermal Zone binary parser
    {
        auto appendInstance = [&](std::vector<std::uint8_t>& out, std::string_view asciiName,
                                  std::uint32_t c0, std::uint32_t c1, std::uint32_t c2, std::uint32_t c3) {
            std::size_t nameBytes = (asciiName.size() + 1) * 2;
            std::size_t instSize = (8 + nameBytes + 7) & ~std::size_t(7);
            std::size_t start = out.size();
            put32(out, static_cast<std::uint32_t>(instSize));
            put32(out, 1);
            for (char ch : asciiName) put16(out, static_cast<std::uint16_t>(static_cast<unsigned char>(ch)));
            put16(out, 0);
            while (out.size() - start < instSize) out.push_back(0);
            for (std::uint32_t v : { c0, c1, c2, c3 }) {
                put32(out, 4);  // dwDataSize
                put32(out, 16); // dwSize (8 + 4 + 4 padding)
                put32(out, v);
                put32(out, 0);
            }
        };

        std::vector<std::uint8_t> block;
        // PERF_COUNTER_HEADER (16 B) placeholder
        for (int i = 0; i < 4; ++i) put32(block, 0);
        // PERF_MULTI_COUNTERS: size=24, count=4, ids={0,1,2,3}
        put32(block, 24);
        put32(block, 4);
        put32(block, 0);
        put32(block, 1);
        put32(block, 2);
        put32(block, 3);
        // PERF_MULTI_INSTANCES header
        std::size_t miOff = block.size();
        put32(block, 0); // dwTotalSize placeholder
        put32(block, 2); // 2 instances
        appendInstance(block, "TZ01", 301, 100, 0, 3012);
        appendInstance(block, "TZ02", 300, 80, 2, 0);
        std::uint32_t miTotal = static_cast<std::uint32_t>(block.size() - miOff);
        std::memcpy(block.data() + miOff, &miTotal, 4);
        std::uint32_t blkType = 6, blkSize = static_cast<std::uint32_t>(block.size());
        std::memcpy(block.data() + 4, &blkType, 4);
        std::memcpy(block.data() + 8, &blkSize, 4);

        std::vector<std::uint8_t> raw(48, 0);
        raw.insert(raw.end(), block.begin(), block.end());
        std::uint32_t totalSize = static_cast<std::uint32_t>(raw.size()), numBlocks = 1;
        std::memcpy(raw.data(), &totalSize, 4);
        std::memcpy(raw.data() + 4, &numBlocks, 4);

        auto zones = parseThermalPerfData(raw);
        CHECK(zones.has_value() && zones->size() == 2);
        CHECK((*zones)[0].name == "TZ01" && (*zones)[0].celsius == 28.05 && (*zones)[0].passiveLimitPercent == 100u && (*zones)[0].throttleReasons == 0u);
        CHECK((*zones)[1].name == "TZ02" && (*zones)[1].celsius == 26.85 && (*zones)[1].passiveLimitPercent == 80u && (*zones)[1].throttleReasons == 2u);

        // Truncation error check
        CHECK(!parseThermalPerfData(std::span<const std::uint8_t>(raw.data(), 20)).has_value());
        CHECK(!parseThermalPerfData(std::span<const std::uint8_t>(raw.data(), raw.size() - 8)).has_value());
    }
}

// `forge hardware measure`: the pure parts exactly, then one live --quick run with only checks that
// hold on any machine.
void hardwareMeasure()
{
    // One cycle through every line: expected by walking the permutation and counting, not by the
    // code that builds it. Fisher-Yates instead of Sattolo leaves fixed points and short cycles.
    for (std::size_t lines : { std::size_t{ 1 }, std::size_t{ 2 }, std::size_t{ 3 }, std::size_t{ 64 },
                               std::size_t{ 1000 }, std::size_t{ 4099 } }) {
        std::vector<std::uint32_t> next = measureChaseCycle(lines, 7);
        CHECK(next.size() == lines);
        std::vector<bool> seen(lines, false);
        std::size_t at = 0, steps = 0;
        do {
            if (at >= lines || seen[at]) break;
            seen[at] = true;
            at = next[at];
            ++steps;
        } while (at != 0);
        CHECK(steps == lines && at == 0);
    }
    CHECK(measureChaseCycle(1000, 7) == measureChaseCycle(1000, 7));
    CHECK(measureChaseCycle(1000, 7) != measureChaseCycle(1000, 8));

    // Page-local walk: 1000 lines of 64 bytes in 4096-byte pages (64 lines, 32 pairs per page; the
    // last page has 40 lines, 20 pairs). Expected by counting, not by the code: one line from each
    // of the 500 pairs, each page's lines contiguous in the order, all 16 pages present.
    {
        const std::size_t lines = 1000;
        std::vector<std::uint32_t> order = measurePageWalk(lines, 64, 4096, 7);
        CHECK(order.size() == 500);
        std::vector<int> pairSeen(500, 0), pageSeen(16, 0);
        std::size_t pagesEntered = 0, previousPage = 99;
        std::vector<std::size_t> pageSequence;
        bool contiguous = true, singleLines = true, descentInPage = false, evenChosen = false, oddChosen = false;
        for (std::size_t k = 0; k < order.size(); ++k) {
            const std::size_t pair = order[k] / 2, page = order[k] / 64;
            singleLines = singleLines && order[k] < lines && ++pairSeen[pair] == 1;
            (order[k] % 2 ? oddChosen : evenChosen) = true;
            if (page != previousPage) {
                contiguous = contiguous && ++pageSeen[page] == 1;
                ++pagesEntered;
                pageSequence.push_back(page);
                previousPage = page;
            } else if (order[k] < order[k - 1]) {
                descentInPage = true;
            }
        }
        CHECK(singleLines && contiguous && pagesEntered == 16);
        // Random order of pages, random order inside a page, and either line of a pair.
        CHECK(!std::is_sorted(pageSequence.begin(), pageSequence.end()) && descentInPage && evenChosen && oddChosen);
        CHECK(measurePageWalk(lines, 64, 4096, 7) == order && measurePageWalk(lines, 64, 4096, 8) != order);
        // The walk is one cycle by construction: the last line leads back to the first, so wiring
        // order[k] -> order[k + 1] visits every chosen line once. A buffer of one page works too.
        CHECK(measurePageWalk(64, 64, 4096, 1).size() == 32);
    }

    // Curve sizes: 4 KiB first, 4 x the last level last, ascending, multiples of 256, two per
    // doubling (4 KiB to 4 MiB is ten doublings, so 21 points, then the last one).
    {
        std::vector<std::uint64_t> sizes = measureCurveSizes(1 << 20);
        CHECK(sizes.front() == 4096 && sizes.back() == (4u << 20));
        CHECK(std::is_sorted(sizes.begin(), sizes.end()) && std::adjacent_find(sizes.begin(), sizes.end()) == sizes.end());
        bool aligned = true;
        for (std::uint64_t size : sizes) aligned = aligned && size % 256 == 0;
        CHECK(aligned);
        CHECK(sizes.size() == 21);
        // A last level that would put the curve above 128 MiB (a page-local buffer spans twice
        // that) stops it there.
        CHECK(measureCurveSizes(1ull << 30).back() == (128ull << 20));
    }

    // Level picking on a synthetic curve: sizes by hand, caches 32 KiB, 256 KiB, 2 MiB, 4 MiB. The
    // chase's buffer spans at most half the level: below 1 MiB it spans its footprint; from 1 MiB
    // the page-local walk takes one line of each 128-byte pair, so with 64-byte lines it spans
    // twice its footprint and with 128-byte lines its footprint (README, `caches[]`).
    {
        const std::vector<std::uint64_t> sizes = { 4096, 8192, 16384, 32768, 65536, 131072,
                                                   262144, 524288, 1048576, 2097152, 4194304, 16777216 };
        auto pick = [&](std::uint64_t cache, std::uint64_t smaller, unsigned line = 64) { return measurePickLevel(sizes, line, cache, smaller); };
        CHECK(pick(32768, 0) == 2u);              // 16 KiB: the largest at most half of 32 KiB
        CHECK(pick(262144, 32768) == 5u);         // 128 KiB
        CHECK(pick(4194304, 262144) == 8u);       // 1 MiB spans 2 MiB, half; 2 MiB would span all 4
        CHECK(pick(2097152, 262144) == 7u);       // 512 KiB; 1 MiB would span all 2 MiB
        CHECK(pick(4194304, 262144, 128) == 9u);  // 2 MiB: 128-byte lines, every line touched
        CHECK(!pick(4096, 0).has_value());        // nothing at most 2 KiB
        CHECK(!pick(65536, 32768).has_value());   // 32 KiB is not above the smaller level
    }

    // The plan from an injected cache table, so its rules hold on any machine. Chase sizes by hand:
    // the largest curve point (4096 x 2^(k/2), rounded down to a multiple of 256) above the level
    // before it whose buffer spans at most half of the level: its footprint below 1 MiB, twice that
    // from 1 MiB (64-byte lines).
    {
        auto cache = [](unsigned level, std::string kind, std::uint64_t bytes) {
            MachineCache made;
            made.level = level;
            made.kind = std::move(kind);
            made.bytes = bytes;
            made.lineBytes = 64;
            return made;
        };
        auto chaseBytes = [](const MeasurePlan& plan) {
            std::vector<std::uint64_t> bytes;
            for (std::size_t index : plan.picked)
                bytes.push_back(plan.sizes[index]);
            return bytes;
        };
        // An i5-1035G4 as Windows reports it: k = 5 gives 23170.5 and k = 12 262144 (below 1 MiB,
        // so each spans its footprint); for the 6 MiB L3, k = 17 gives 1482910.4, spanning 2.8 MiB
        // (k = 18, 2 MiB, would span 4 MiB).
        std::vector<MachineCache> laptop = { cache(1, "data", 49152), cache(1, "instruction", 32768), cache(2, "unified", 524288),
                                             cache(3, "unified", 6291456) };
        auto plan = measurePlan(laptop, false);
        CHECK(plan && plan->levels == std::vector<std::size_t>({ 0, 2, 3 }) && chaseBytes(*plan) == std::vector<std::uint64_t>({ 23040, 262144, 1482752 }));
        // The plan records each data level's chase size in the table, and the file and the text
        // table give it from there (README, `caches[]`): written, read back equal, and in a column
        // of its own under its header, "-" for the instruction cache, which has none.
        CHECK(laptop[0].chaseBytes == 23040u && !laptop[1].chaseBytes && laptop[2].chaseBytes == 262144u && laptop[3].chaseBytes == 1482752u);
        MachineModel planned;
        planned.caches = laptop;
        auto written = parseJson(machineModelJson(planned));
        const JsonValue* writtenCaches = written ? written->get("caches") : nullptr;
        CHECK(writtenCaches && writtenCaches->arrVal.size() == 4 && writtenCaches->arrVal[3].get("chaseBytes") &&
              writtenCaches->arrVal[3].get("chaseBytes")->intOr(0) == 1482752 && !writtenCaches->arrVal[1].get("chaseBytes"));
        CHECK(readMachineModel(machineModelJson(planned)) == planned);
        const std::string text = machineModelText(planned);
        CHECK(text.find("line  chase bytes  latency (cycles)") != std::string::npos &&
              text.find("\nL3 unified     6291456    64    1482752      -") != std::string::npos &&
              text.find("\nL1 instruction 32768      64    -            -") != std::string::npos);
        // A 32 MiB L3, as Windows reports a Ryzen AI MAX+ PRO 395's (one CCD), under Zen 5's 48 KiB
        // L1 data cache and 1 MiB L2: k = 5; k = 14, 524288, spanning half the L2; k = 22, 8 MiB,
        // spanning 16 MiB (k = 23 would span 22.6 MiB).
        std::vector<MachineCache> ryzen = { cache(1, "data", 49152), cache(1, "instruction", 32768), cache(2, "unified", 1048576),
                                            cache(3, "unified", 33554432) };
        auto zen = measurePlan(ryzen, false);
        CHECK(zen && chaseBytes(*zen) == std::vector<std::uint64_t>({ 23040, 524288, 8388608 }));
        CHECK(plan && plan->memoryBytes == 16 * 6291456 && plan->memoryUnmeasured.empty());
        auto quickPlan = measurePlan(laptop, true);
        CHECK(quickPlan && quickPlan->memoryBytes == 4 * 6291456);
        // Memory needs a buffer at least twice the last level and at most 256 MiB, so 128 MiB is
        // the largest last level with memory measured. Over it, as on some of GitHub's Linux
        // runners (480 MiB for cpu0), memory is not measured, with the reason, and the levels above
        // keep their sizes (k = 4, 14). The last level's chase is k = 29 (94906265.6 bytes,
        // spanning 181 MiB); the curve's top, 128 MiB, would span 256 MiB, over half of 480.
        auto planFor = [&](std::uint64_t last, bool quick) {
            std::vector<MachineCache> caches = { cache(1, "data", 32768), cache(2, "unified", 1048576), cache(3, "unified", last) };
            return measurePlan(caches, quick);
        };
        auto runner = planFor(503316480, false);
        CHECK(runner && chaseBytes(*runner) == std::vector<std::uint64_t>({ 16384, 524288, 94906112 }));
        CHECK(runner && runner->memoryBytes == 0 && runner->memoryUnmeasured == "last level cache of 503316480 bytes is too large to measure memory in 256 MiB");
        auto largest = planFor(134217728, true);
        CHECK(largest && largest->memoryBytes == 268435456 && largest->memoryUnmeasured.empty());
        auto over = planFor(134217728 + 64, false);
        CHECK(over && over->memoryBytes == 0 && !over->memoryUnmeasured.empty());
        // A table measure cannot use is a named error: no data cache, a line size the chase does
        // not support, a level no curve size fits (an L2 of 48 KiB: the largest point at most half
        // of it, 23040, is not above the 32 KiB L1).
        auto refused = [&](std::vector<MachineCache> caches, std::string_view named) {
            auto wrong = measurePlan(caches, false);
            return !wrong && wrong.error().find(named) != std::string::npos;
        };
        MachineCache narrow = cache(1, "data", 32768);
        narrow.lineBytes = 32;
        CHECK(refused({ cache(1, "instruction", 32768) }, "no data cache"));
        CHECK(refused({ narrow }, "line size 32"));
        CHECK(refused({ cache(1, "data", 32768), cache(2, "unified", 49152) }, "L2 cache of 49152"));
    }

    // CPUID bits, from the Intel SDM: leaf 1 ECX bit 12 FMA, 27 OSXSAVE, 28 AVX; leaf 7 EBX bit 5 AVX2;
    // XCR0 bits 1 and 2 are XMM and YMM state.
    {
        const std::uint32_t fma = 1u << 12, osxsave = 1u << 27, avx = 1u << 28, avx2 = 1u << 5;
        CHECK(measureHasAvx2Fma(fma | osxsave | avx, avx2, 7));
        CHECK(!measureHasAvx2Fma(fma | osxsave | avx, avx2, 3));       // OS does not save YMM
        CHECK(!measureHasAvx2Fma(fma | avx, avx2, 7));                 // no OSXSAVE
        CHECK(!measureHasAvx2Fma(osxsave | avx, avx2, 7));             // no FMA
        CHECK(!measureHasAvx2Fma(fma | osxsave | avx, 0, 7));          // no AVX2
        CHECK(!measureHasAvx2Fma(fma | osxsave, avx2, 7));             // no AVX
    }

    CHECK(parseSysfsCacheSize("48K") == 49152u);
    CHECK(parseSysfsCacheSize("6144K\n") == 6291456u);
    CHECK(parseSysfsCacheSize("32M") == 33554432u);
    CHECK(parseSysfsCacheSize("1G") == 1073741824u);
    CHECK(parseSysfsCacheSize("12") == 12u); // digits alone are bytes, as `forge cache run --geometry` takes them
    CHECK(!parseSysfsCacheSize("").has_value() && !parseSysfsCacheSize("K").has_value() && !parseSysfsCacheSize("1T").has_value());

    // JSON: keys and units, and a key the machine cannot measure is absent. readMachineModel reads
    // the file back to an equal model: values have at most three decimals, as the file keeps them,
    // and the spreads and ways, which the file leaves out, are 0. Its caches have no chase sizes,
    // as in a file written before them, and it still reads back.
    {
        MachineModel model;
        model.cpuName = "Test CPU";
        model.logical = 2;
        model.cyclesPerSecond = 3.0e9;
        model.clockMethod = "m";
        model.ops = { { "fadd.scalar", 4.25, 1.875, 0.0 }, { "fma.v256", 4.0, 2.0, 0.0 } };
        model.issuePerCycle = 4.95;
        MachineCache l1;
        l1.level = 1;
        l1.kind = "data";
        l1.bytes = 32768;
        l1.lineBytes = 64;
        l1.latencyCycles = 5.0;
        l1.readBytesPerCycle = 64.0;
        l1.writeBytesPerCycle = 32.0;
        MachineCache i1;
        i1.level = 1;
        i1.kind = "instruction";
        i1.bytes = 32768;
        i1.lineBytes = 64;
        model.caches = { l1, i1 };
        model.memoryLatencyNs = 80.0;
        model.memoryReadGBs = 12.5;
        model.coreLogical = { 0, 1 };
        model.coreNs = { { 0.0, 40.0 }, { 40.0, 0.0 } };
        auto doc = parseJson(machineModelJson(model));
        CHECK(doc.has_value() && doc->objKeys == std::vector<std::string>({ "schema", "cpu", "clock", "ops", "issue", "load", "caches", "memory", "coreToCore" }));
        if (doc) {
            CHECK(doc->get("schema")->strOr() == "forge-machine-1");
            CHECK(doc->get("cpu")->get("name")->strOr() == "Test CPU" && doc->get("cpu")->get("logical")->intOr(0) == 2);
            CHECK(doc->get("clock")->get("cyclesPerSecond")->numVal == 3.0e9 && doc->get("clock")->get("method")->strOr() == "m");
            const JsonValue* ops = doc->get("ops");
            CHECK(ops->objKeys == std::vector<std::string>({ "fadd.scalar", "fma.v256" }));
            CHECK(ops->get("fma.v256")->get("latency")->numVal == 4.0 && ops->get("fma.v256")->get("perCycle")->numVal == 2.0);
            CHECK(!ops->get("fma.v128") && !ops->get("fadd.v256"));
            CHECK(doc->get("issue") && doc->get("issue")->get("perCycle")->numVal == 4.95);
            CHECK(doc->get("load")->get("latencyCycles")->numVal == 5.0);
            const JsonValue* caches = doc->get("caches");
            CHECK(caches->arrVal.size() == 2);
            const JsonValue& data = caches->arrVal[0];
            CHECK(data.get("level")->intOr(0) == 1 && data.get("kind")->strOr() == "data" && data.get("bytes")->intOr(0) == 32768);
            CHECK(data.get("lineBytes")->intOr(0) == 64 && data.get("latencyCycles")->numVal == 5.0 && data.get("readBytesPerCycle")->numVal == 64.0);
            CHECK(data.get("writeBytesPerCycle") && data.get("writeBytesPerCycle")->numVal == 32.0);
            const JsonValue& instruction = caches->arrVal[1];
            CHECK(instruction.get("kind")->strOr() == "instruction" && !instruction.get("latencyCycles") && !instruction.get("readBytesPerCycle") &&
                  !instruction.get("writeBytesPerCycle"));
            CHECK(doc->get("memory")->get("latencyNs")->numVal == 80.0 && doc->get("memory")->get("readGBs")->numVal == 12.5);
            const JsonValue* c2c = doc->get("coreToCore");
            CHECK(c2c->get("logical")->arrVal.size() == 2 && c2c->get("oneWayNs")->arrVal[0].arrVal[1].numVal == 40.0);
        }
        auto read = readMachineModel(machineModelJson(model));
        CHECK(read.has_value() && *read == model);
        // An issue width the machine could not measure is absent, and reads back absent.
        MachineModel noIssue = model;
        noIssue.issuePerCycle.reset();
        auto bare = parseJson(machineModelJson(noIssue));
        CHECK(bare && !bare->get("issue") && readMachineModel(machineModelJson(noIssue)) == noIssue);
        // Unmeasured memory: no "memory", the reason under "unmeasured", read back equal.
        MachineModel noMemory = model;
        noMemory.memoryLatencyNs = noMemory.memoryReadGBs = 0.0;
        noMemory.memoryUnmeasured = "last level cache of 503316480 bytes is too large to measure memory in 256 MiB";
        auto unmeasured = parseJson(machineModelJson(noMemory));
        CHECK(unmeasured && !unmeasured->get("memory") && unmeasured->get("unmeasured") && unmeasured->get("unmeasured")->get("memory") &&
              unmeasured->get("unmeasured")->get("memory")->strOr() == noMemory.memoryUnmeasured);
        CHECK(readMachineModel(machineModelJson(noMemory)) == noMemory);
        CHECK(doc && !doc->get("unmeasured"));
        // Each rule of the reader, by the path its error names.
        for (auto [text, path] : { std::pair{ R"({"schema":"forge-machine-2"})", "forge-machine-1" },
                                   std::pair{ R"({"schema":"forge-machine-1","cpu":{"name":5}})", "cpu.name" },
                                   std::pair{ R"({"schema":"forge-machine-1","caches":[{"level":1,"latencyCycles":-5}]})", "caches[0].latencyCycles" },
                                   std::pair{ R"({"schema":"forge-machine-1","caches":[{"level":1,"chaseBytes":1.5}]})", "caches[0].chaseBytes" },
                                   std::pair{ R"({"schema":"forge-machine-1","ops":{"fadd.scalar":{"latency":4}}})", "ops.fadd.scalar" },
                                   std::pair{ R"({"schema":"forge-machine-1","unmeasured":{"memory":5}})", "unmeasured.memory" },
                                   std::pair{ R"({"schema":"forge-machine-1","coreToCore":{"logical":[0,1],"oneWayNs":[[0,40]]}})", "coreToCore.oneWayNs" } }) {
            auto wrong = readMachineModel(text);
            CHECK(!wrong && wrong.error().find(path) != std::string::npos);
        }
    }

    // CLI.
    {
        Result help = runForge({ "hardware", "measure", "--help" });
        CHECK(help.code == 0 && !help.out.empty() && help.err.empty());
        Result bad = runForge({ "hardware", "measure", "--frob" });
        CHECK(bad.code == 2 && bad.out.empty() && !bad.err.empty());
        Result both = runForge({ "hardware", "measure", "cpu" });
        CHECK(both.code == 2 && both.out.empty());
    }

    // Live, --quick: only what is physically certain on any machine. Memory needs a buffer at least
    // twice the last level and at most 256 MiB (README, `memory`), and some of GitHub's Linux
    // runners report a 480 MiB last level: there memory is absent and its reason, which stderr also
    // gives, is under "unmeasured".
    Result live = runForge({ "hardware", "measure", "--quick" });
    CHECK(live.code == 0);
    if (live.code != 0)
        std::fprintf(stderr, "%s", live.err.c_str());
    auto doc = parseJson(live.out);
    CHECK(doc.has_value() && doc->get("schema") && doc->get("schema")->strOr() == "forge-machine-1");
    if (doc && doc->get("ops")) {
        auto good = [](const JsonValue* v) { return v && v->isNumber() && std::isfinite(v->numVal) && v->numVal > 0.0; };
        CHECK(good(doc->get("clock")->get("cyclesPerSecond")));
        const JsonValue* ops = doc->get("ops");
        CHECK(ops->get("fadd.scalar") && ops->get("iadd.scalar") && ops->get("fdiv.v128"));
        for (std::size_t i = 0; i < ops->objKeys.size(); ++i) {
            const JsonValue& op = ops->objVals[i];
            CHECK(good(op.get("latency")) && good(op.get("perCycle")));
            // Independent operations never finish slower than the chain of dependent ones.
            if (good(op.get("latency")) && good(op.get("perCycle")))
                CHECK(op.get("perCycle")->numVal >= 1.0 / op.get("latency")->numVal);
        }
        // The issue width: independent one-cycle instructions issue at least one a cycle on any
        // x86-64 core.
        CHECK(doc->get("issue") && good(doc->get("issue")->get("perCycle")) && doc->get("issue")->get("perCycle")->numVal >= 1.0);
        const JsonValue* caches = doc->get("caches");
        double l1Cycles = 0.0;
        std::int64_t lastLevel = 0;
        for (const JsonValue& cache : caches->arrVal) {
            if (cache.get("kind")->strOr() == "instruction") continue;
            CHECK(good(cache.get("latencyCycles")) && good(cache.get("readBytesPerCycle")) && good(cache.get("bytes")) && good(cache.get("chaseBytes")));
            // The first data cache alone has its store bandwidth measured.
            CHECK(good(cache.get("writeBytesPerCycle")) == (l1Cycles == 0.0));
            if (l1Cycles == 0.0 && good(cache.get("latencyCycles"))) l1Cycles = cache.get("latencyCycles")->numVal;
            lastLevel = cache.get("bytes")->intOr(0);
        }
        CHECK(good(doc->get("load")->get("latencyCycles")));
        const JsonValue* memory = doc->get("memory");
        const JsonValue* unmeasured = doc->get("unmeasured") ? doc->get("unmeasured")->get("memory") : nullptr;
        if (lastLevel > (std::int64_t{ 128 } << 20)) {
            CHECK(!memory && unmeasured && !unmeasured->strOr().empty() && live.err.find(unmeasured->strOr()) != std::string::npos);
            std::fprintf(stderr, "hardware: measure left memory out, as documented: %s\n", unmeasured ? std::string(unmeasured->strOr()).c_str() : "");
        } else {
            CHECK(!unmeasured && memory && good(memory->get("latencyNs")) && good(memory->get("readGBs")));
            // The smallest buffer is served faster than main memory.
            if (memory && good(memory->get("latencyNs")))
                CHECK(l1Cycles / doc->get("clock")->get("cyclesPerSecond")->numVal * 1e9 < memory->get("latencyNs")->numVal);
        }
        const JsonValue* c2c = doc->get("coreToCore");
        std::size_t n = c2c->get("logical")->arrVal.size();
        CHECK(n >= 1 && c2c->get("oneWayNs")->arrVal.size() == n);
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t j = 0; j < n; ++j) {
                const JsonValue& cell = c2c->get("oneWayNs")->arrVal[i].arrVal[j];
                CHECK(i == j ? cell.numVal == 0.0 : good(&cell));
                CHECK(cell.numVal == c2c->get("oneWayNs")->arrVal[j].arrVal[i].numVal);
            }
    }
}
} // namespace

int runHardwareTests()
{
    int before = checks, failedBefore = failures;
    hardwarePureParsersAndCli();
    hardwareReportsTopologyOrUnsupportedPlatform();
    hardwareMeasure();
    std::fprintf(stderr, "hardware: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
