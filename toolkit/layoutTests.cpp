// Tests of layout.cpp, run by tests.cpp.
#include "tests.h"

int runLayoutCommandTests()
{
    const int before = failures;
    failures += runLayoutTests();

    const std::string dir = makeTempDir();
    std::filesystem::create_directory(pathFromUtf8(dir + "src"));
    std::filesystem::create_directory(pathFromUtf8(dir + "objects"));

    const std::string header = dir + "src/types.h";
    const std::string mainCpp = dir + "src/main.cpp";
    constexpr std::string_view headerSource =
        "#pragma once\n"
        "#include <cstddef>\n"
        "#include <cstdint>\n"
        "\n"
        "struct Shrinkable {\n"
        "    char a;\n"
        "    double b;\n"
        "    char c;\n"
        "};\n"
        "\n"
        "struct CacheBreaker {\n"
        "    char head;\n"
        "    std::uint64_t payload[7];\n"
        "    char tail;\n"
        "};\n"
        "\n"
        "struct HazardStruct {\n"
        "    char tag;\n"
        "    double val;\n"
        "    char flag;\n"
        "};\n"
        "\n"
        "struct DesignatedOnly {\n"
        "    char a;\n"
        "    double b;\n"
        "    char c;\n"
        "};\n"
        "\n"
        "struct CtorDep {\n"
        "    char a;\n"
        "    double b;\n"
        "    int c;\n"
        "    CtorDep(int x) : a(static_cast<char>(x)), b(static_cast<double>(a) + 1.0), c(x) {}\n"
        "};\n"
        "\n"
        "#pragma pack(push, 1)\n"
        "struct PackedWire {\n"
        "    char a;\n"
        "    double b;\n"
        "    char c;\n"
        "};\n"
        "#pragma pack(pop)\n"
        "\n"
        "extern \"C\" {\n"
        "struct ExternCStruct {\n"
        "    char a;\n"
        "    double b;\n"
        "    char c;\n"
        "};\n"
        "}\n"
        "\n"
        "struct AlignedCounter {\n"
        "    char flag;\n"
        "    alignas(64) int hot;\n"
        "    char tail;\n"
        "};\n"
        "\n"
        "class SplitAccessClass {\n"
        "public:\n"
        "    char a;\n"
        "private:\n"
        "    double b;\n"
        "public:\n"
        "    char c;\n"
        "};\n";

    constexpr std::string_view mainSource =
        "#include \"types.h\"\n"
        "\n"
        "static_assert(sizeof(HazardStruct) == 24);\n"
        "\n"
        "std::size_t exercise() {\n"
        "    HazardStruct h{ 'a', 1.5, 'b' };\n"
        "    auto [t, v, f] = h;\n"
        "    DesignatedOnly d{ .a = 'x', .b = 2.0, .c = 'y' };\n"
        "    DesignatedOnly empty{};\n"
        "    CtorDep cd(7);\n"
        "    Shrinkable s{};\n"
        "    CacheBreaker cb{};\n"
        "    PackedWire pw{};\n"
        "    ExternCStruct ec{};\n"
        "    AlignedCounter ac{};\n"
        "    SplitAccessClass sc{};\n"
        "    (void)t; (void)v; (void)f; (void)d; (void)empty; (void)cd;\n"
        "    (void)s; (void)cb; (void)pw; (void)ec; (void)ac; (void)sc;\n"
        "    return offsetof(HazardStruct, val);\n"
        "}\n";

    writeFixture(header, headerSource);
    writeFixture(mainCpp, mainSource);
    makeRepository(dir, { "src" }, "initial", __LINE__);

    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(slashes(dir + "objects")).key("file").string("../src/main.cpp").key("arguments").beginArray();
#ifdef _WIN32
    db.string("clang-cl").string("/clang:-std=c++23").string("/W4").string("/WX").string("/c");
#else
    db.string("clang++").string("-std=c++23").string("-Wall").string("-Werror").string("-c");
#endif
    db.string("../src/main.cpp").endArray().endObject().endArray();
    writeFixture(dir + "compile_commands.json", db.text());

    auto findStruct = [](const JsonValue& doc, std::string_view name) -> const JsonValue* {
        const JsonValue* arr = doc.get("structs");
        if (!arr || !arr->isArray())
            return nullptr;
        for (const JsonValue& s : arr->arrVal) {
            if (s.get("name") && s.get("name")->strOr() == name)
                return &s;
        }
        return nullptr;
    };
    auto hasHazard = [](const JsonValue& rec, std::string_view kind, std::string_view substr = {}) -> bool {
        const JsonValue* hz = rec.get("hazards");
        if (!hz || !hz->isArray())
            return false;
        for (const JsonValue& h : hz->arrVal) {
            if (h.get("kind") && h.get("kind")->strOr() == kind) {
                if (substr.empty() || (h.get("detail") && h.get("detail")->strOr().find(substr) != std::string_view::npos))
                    return true;
            }
        }
        return false;
    };

    withCurrentDirectory(dir + "src", [&] {
        // Default --all JSON check.
        auto res = runForge({ "layout", "--all" });
        CHECK(res.code == 0);
        auto doc = parseJson(res.out);
        CHECK(doc.has_value());
        if (doc) {
            CHECK(doc->get("units") && doc->get("units")->intOr(-1) == 1);
            CHECK(doc->get("analyzed") && doc->get("analyzed")->intOr(-1) >= 9);

            const JsonValue* shrink = findStruct(*doc, "Shrinkable");
            CHECK(shrink != nullptr);
            if (shrink) {
                CHECK(shrink->get("file")->strOr() == "src/types.h");
                CHECK(shrink->get("sizeBytes")->intOr(-1) == 24);
                CHECK(shrink->get("optimalSizeBytes")->intOr(-1) == 16);
                CHECK(shrink->get("savedBytes")->intOr(-1) == 8);
                CHECK(shrink->get("hazards")->arrVal.empty());
            }

            const JsonValue* cb = findStruct(*doc, "CacheBreaker");
            CHECK(cb != nullptr);
            if (cb) {
                CHECK(cb->get("sizeBytes")->intOr(-1) == 72);
                CHECK(cb->get("optimalSizeBytes")->intOr(-1) == 64);
                CHECK(cb->get("savedCacheLines")->intOr(-1) == 1);
            }

            const JsonValue* hz = findStruct(*doc, "HazardStruct");
            CHECK(hz != nullptr);
            if (hz) {
                CHECK(hasHazard(*hz, "positional-init", "3 elements"));
                CHECK(hasHazard(*hz, "structured-binding"));
                CHECK(hasHazard(*hz, "static-assert"));
                CHECK(hasHazard(*hz, "offsetof"));
            }

            const JsonValue* des = findStruct(*doc, "DesignatedOnly");
            CHECK(des != nullptr);
            if (des) {
                CHECK(!hasHazard(*des, "positional-init"));
            }

            const JsonValue* cd = findStruct(*doc, "CtorDep");
            CHECK(cd != nullptr);
            if (cd) {
                CHECK(hasHazard(*cd, "ctor-init-order", "reordering breaks init order"));
            }

            const JsonValue* ec = findStruct(*doc, "ExternCStruct");
            CHECK(ec != nullptr);
            if (ec) {
                CHECK(hasHazard(*ec, "extern-c"));
            }

            // PackedWire and SplitAccessClass (within-access) save 0B so they are excluded unless
            // --all-structs / --cross-access.
            CHECK(findStruct(*doc, "PackedWire") == nullptr);
            CHECK(findStruct(*doc, "SplitAccessClass") == nullptr);
        }

        // --all-structs includes PackedWire (with packed hazard) and AlignedCounter (with
        // explicit-alignas).
        auto allRes = runForge({ "layout", "--all", "--all-structs" });
        CHECK(allRes.code == 0);
        auto allDoc = parseJson(allRes.out);
        CHECK(allDoc.has_value());
        if (allDoc) {
            const JsonValue* pw = findStruct(*allDoc, "PackedWire");
            CHECK(pw != nullptr && pw->get("savedBytes")->intOr(-1) == 0 && hasHazard(*pw, "packed"));
            const JsonValue* ac = findStruct(*allDoc, "AlignedCounter");
            CHECK(ac != nullptr && ac->get("alignBytes")->intOr(-1) == 64 && hasHazard(*ac, "explicit-alignas"));
            const JsonValue* sc = findStruct(*allDoc, "SplitAccessClass");
            CHECK(sc != nullptr && sc->get("savedBytes")->intOr(-1) == 0 && sc->get("crossAccessSavedBytes")->intOr(-1) == 8);
        }

        // --cross-access shrinks SplitAccessClass from 24B to 16B.
        auto crossRes = runForge({ "layout", "--all", "--cross-access" });
        CHECK(crossRes.code == 0);
        auto crossDoc = parseJson(crossRes.out);
        CHECK(crossDoc.has_value());
        if (crossDoc) {
            const JsonValue* sc = findStruct(*crossDoc, "SplitAccessClass");
            CHECK(sc != nullptr && sc->get("savedBytes")->intOr(-1) == 8 && sc->get("optimalSizeBytes")->intOr(-1) == 16);
        }

        // --text output includes header path, size delta, hazards, and suggested section.
        auto textRes = runForge({ "layout", "--all", "--text" });
        CHECK(textRes.code == 0);
        CHECK(textRes.out.find("src/types.h:") != std::string::npos);
        CHECK(textRes.out.find("24B -> 16B") != std::string::npos);
        CHECK(textRes.out.find("hazard [positional-init]") != std::string::npos);
        CHECK(textRes.out.find("suggested:") != std::string::npos);

        // -j sets how many units are parsed at once; the report does not depend on it.
        auto jobs = runForge({ "layout", "--all", "-j", "2" });
        CHECK(jobs.code == 0 && jobs.out == res.out);
        auto noJobs = runForge({ "layout", "--all", "--jobs", "0" });
        CHECK(noJobs.code == 2 && noJobs.err.starts_with("forge layout: --jobs requires a positive integer"));

        checkResultCache(layoutCommand, { "--all", "--all-structs", "--cross-access" }, { "--include-all" }, pathFromUtf8(dir + "build/layout"),
                         pathFromUtf8(header), { "src/main.cpp" }, 1, [](bool ok, const char* what) { check(ok, what, __FILE__, __LINE__); });

        // Parse error exits 2.
        writeFixture(mainCpp, "#include \"no_such_header.h\"\n");
        auto broken = runForge({ "layout", "main.cpp" });
        CHECK(broken.code == 2);
        CHECK(broken.err.find("no_such_header.h") != std::string::npos);
    });

    removeAll(dir);
    return failures == before ? 0 : 1;
}
