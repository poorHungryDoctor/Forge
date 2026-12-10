// Tests of clean.cpp, run by tests.cpp.
#include "tests.h"

namespace cleanTests {

struct TempDirGuard {
    std::filesystem::path dir;

    explicit TempDirGuard(std::string_view tag)
    {
        auto base = std::filesystem::temp_directory_path();
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = base / ("forge_clean_test_" + std::string(tag) + "_" + std::to_string(now));
        std::filesystem::create_directories(dir);
    }

    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;

    ~TempDirGuard()
    {
        try {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        } catch (...) {
        }
    }

    std::string path(std::string_view name) const { return pathToUtf8(dir / pathFromUtf8(name)); }
};

void writeBytes(std::string_view path, std::string_view content)
{
    std::filesystem::path p = pathFromUtf8(path);
    std::FILE* f = nullptr;
#ifdef _WIN32
    if (_wfopen_s(&f, p.c_str(), L"wb") != 0)
        f = nullptr;
#else
    f = std::fopen(p.c_str(), "wb");
#endif
    CHECK(f != nullptr);
    if (!f)
        return;
    if (!content.empty())
        CHECK(std::fwrite(content.data(), 1, content.size(), f) == content.size());
    std::fclose(f);
}

std::string readBytes(std::string_view path)
{
    auto res = readFile(path);
    CHECK(res.has_value());
    return res ? *res : std::string();
}

void testCleanHelpAndInvalidArgs()
{
    Result h = runForge({ "clean", "--help" });
    CHECK(h.code == 0);
    CHECK(h.err.empty());
    CHECK(h.out.starts_with("usage: forge clean"));
    CHECK(h.out.find('\x1b') == std::string::npos);

    Result hShort = runForge({ "clean", "-h" });
    CHECK(hShort.code == 0 && hShort.out == h.out && hShort.err.empty());

    for (const auto& bad : std::vector<std::vector<std::string_view>>{
             { "clean", "--unknown-flag" },
             { "clean", "--format", "xml" },
             { "clean", "--min-chars", "abc" },
             { "clean", "--max-symbol-ratio", "1.5" },
             { "clean", "--max-rep-ratio", "-0.1" },
             { "clean", "--drop-regex", "[unclosed" },
             { "clean", "--pii", "invalid" },
             { "clean", "--dedup", "fuzzy" },
             { "clean", "--near-dedup", "2.0" },
             { "clean", "--eval-threshold", "nope" },
             { "clean", "--out" },
             { "clean", "--quarantine", "" },
         }) {
        Result r = runForge(bad);
        CHECK(r.code == 2);
        CHECK(!r.err.empty());
    }

    Result missing = runForge({ "clean", "C:\\nonexistent_forge_clean_input_12345.jsonl" });
    CHECK(missing.code == 1);
    CHECK(!missing.err.empty());
}

void testCleanUtf8AndMalformedJson()
{
    TempDirGuard tmp("utf8_json");
    std::string inPath = tmp.path("in.jsonl");
    std::string outPath = tmp.path("out.jsonl");
    std::string quarPath = tmp.path("quar.jsonl");

    std::string data;
    data += "{\"text\":\"valid first record\"}\n";
    data += "{malformed json\n";
    data += "{\"text\":\"bad \xff\xfe utf8\"}\n";
    data += "{\"other\":\"no text field\"}\n";
    data += "{\"text\":\"valid second record\"}\n";
    writeBytes(inPath, data);

    // Default: drop invalid UTF-8 and malformed JSON
    Result r = runForge({ "clean", inPath, "--out", outPath, "--quarantine", quarPath, "--apply" });
    CHECK(r.code == 0);
    CHECK(r.err.empty());
    auto rep = parseJson(r.out);
    CHECK(rep && rep->isObject());
    if (rep) {
        CHECK(rep->get("inputRecords")->intOr() == 5);
        CHECK(rep->get("keptRecords")->intOr() == 2);
        CHECK(rep->get("droppedRecords")->intOr() == 3);
        const JsonValue* reasons = rep->get("reasons");
        CHECK(reasons && reasons->get("malformed_json") && reasons->get("malformed_json")->intOr() == 1);
        CHECK(reasons && reasons->get("invalid_utf8") && reasons->get("invalid_utf8")->intOr() == 1);
        CHECK(reasons && reasons->get("missing_text_field") && reasons->get("missing_text_field")->intOr() == 1);
    }

    std::string quar = readBytes(quarPath);
    CHECK(quar.find("\"reason\":\"invalid_utf8\"") != std::string::npos);
    CHECK(quar.find("\"reason\":\"malformed_json\"") != std::string::npos);

    // With --fix-utf8: invalid UTF-8 is sanitized to U+FFFD and kept
    std::string outFixed = tmp.path("out_fixed.jsonl");
    Result rFix = runForge({ "clean", inPath, "--fix-utf8", "--out", outFixed, "--apply" });
    CHECK(rFix.code == 0);
    auto repFix = parseJson(rFix.out);
    CHECK(repFix && repFix->get("keptRecords")->intOr() == 3);
    std::string fixedBytes = readBytes(outFixed);
    CHECK(validateUtf8(fixedBytes).has_value());
    CHECK(fixedBytes.find("\xEF\xBF\xBD") != std::string::npos);
}

void testCleanQualityFiltersAndRequireField()
{
    TempDirGuard tmp("quality");
    std::string inPath = tmp.path("in.jsonl");
    std::string outPath = tmp.path("out.jsonl");

    std::string data;
    data += "{\"id\":\"1\",\"text\":\"  This   is   a   good   training   sentence.  \"}\n";
    data += "{\"id\":\"2\",\"text\":\"hi\"}\n";                                                      // too_short
    data += "{\"id\":\"3\",\"text\":\"one two\"}\n";                                                 // too_few_words
    data += "{\"id\":\"4\",\"text\":\"!@#$% ^&*() !@#$%^&*() !@#$%^&*()\"}\n";                         // high_symbol_ratio
    data += "{\"id\":\"5\",\"text\":\"alpha beta gamma delta alpha beta gamma delta alpha beta\"}\n"; // high_repetition
    data += "{\"id\":\"\",\"text\":\"empty required id field\"}\n";                                  // missing_required_field
    data += "{\"id\":\"7\",\"text\":\"contains forbidden_token inside\"}\n";                         // regex_match
    writeBytes(inPath, data);

    Result r = runForge({ "clean", inPath, "--apply", "--out", outPath, "--normalize-ws", "--min-chars", "5", "--min-words", "3",
                          "--max-symbol-ratio", "0.4", "--max-rep-ratio", "0.3", "--require-field", "id",
                          "--drop-regex", "forbidden_token" });
    CHECK(r.code == 0);
    auto rep = parseJson(r.out);
    CHECK(rep && rep->isObject());
    if (rep) {
        CHECK(rep->get("inputRecords")->intOr() == 7);
        CHECK(rep->get("keptRecords")->intOr() == 1);
        CHECK(rep->get("droppedRecords")->intOr() == 6);
        const JsonValue* reasons = rep->get("reasons");
        CHECK(reasons && reasons->get("too_short") && reasons->get("too_short")->intOr() == 1);
        CHECK(reasons && reasons->get("too_few_words") && reasons->get("too_few_words")->intOr() == 1);
        CHECK(reasons && reasons->get("high_symbol_ratio") && reasons->get("high_symbol_ratio")->intOr() == 1);
        CHECK(reasons && reasons->get("high_repetition") && reasons->get("high_repetition")->intOr() == 1);
        CHECK(reasons && reasons->get("missing_required_field") && reasons->get("missing_required_field")->intOr() == 1);
        CHECK(reasons && reasons->get("regex_match") && reasons->get("regex_match")->intOr() == 1);
    }

    std::string outBytes = readBytes(outPath);
    CHECK(outBytes == "{\"id\":\"1\",\"text\":\"This is a good training sentence.\"}\n");
}

void testCleanPiiDropAndRedact()
{
    TempDirGuard tmp("pii");
    std::string inPath = tmp.path("in.jsonl");
    std::string outDrop = tmp.path("drop.jsonl");
    std::string outRedact = tmp.path("redact.jsonl");

    std::string data;
    data += "{\"id\":1,\"text\":\"Contact alice@example.com for details.\"}\n";
    data += "{\"id\":2,\"text\":\"Server IP is 192.168.1.42 on port 8080.\"}\n";
    data += "{\"id\":3,\"text\":\"Token ghp_AbCdEf1234567890 leaked here.\"}\n";
    data += "{\"id\":4,\"text\":\"Clean sentence with no secrets or pii.\"}\n";
    writeBytes(inPath, data);

    Result rDrop = runForge({ "clean", inPath, "--pii", "drop", "--out", outDrop, "--apply" });
    CHECK(rDrop.code == 0);
    auto repDrop = parseJson(rDrop.out);
    CHECK(repDrop && repDrop->get("keptRecords")->intOr() == 1);
    CHECK(repDrop && repDrop->get("droppedRecords")->intOr() == 3);
    CHECK(repDrop && repDrop->get("reasons")->get("pii_detected")->intOr() == 3);

    Result rRedact = runForge({ "clean", inPath, "--pii", "redact", "--out", outRedact, "--apply" });
    CHECK(rRedact.code == 0);
    auto repRedact = parseJson(rRedact.out);
    CHECK(repRedact && repRedact->get("keptRecords")->intOr() == 4);
    CHECK(repRedact && repRedact->get("droppedRecords")->intOr() == 0);

    std::string redacted = readBytes(outRedact);
    CHECK(redacted.find("Contact [EMAIL] for details.") != std::string::npos);
    CHECK(redacted.find("Server IP is [IP] on port 8080.") != std::string::npos);
    CHECK(redacted.find("Token [SECRET] leaked here.") != std::string::npos);
    CHECK(redacted.find("alice@example.com") == std::string::npos);
    CHECK(redacted.find("192.168.1.42") == std::string::npos);
    CHECK(redacted.find("ghp_AbCdEf1234567890") == std::string::npos);
}

void testCleanExactAndMinHashDedup()
{
    TempDirGuard tmp("dedup");
    std::string inPath = tmp.path("in.jsonl");
    std::string quarPath = tmp.path("quar.jsonl");

    std::string base = "The deterministic streaming data cleaner validates UTF-8 bytes and filters low quality records efficiently.";
    std::string nearText = "The deterministic streaming data cleaner validates UTF-8 bytes and filters low quality entries efficiently.";
    std::string distinct = "Quantum chromodynamics describes the strong nuclear force between quarks and gluons in particle physics.";

    std::string data;
    data += "{\"text\":\"" + base + "\"}\n";
    data += "{\"text\":\"" + base + "\"}\n";     // exact_dup
    data += "{\"text\":\"" + nearText + "\"}\n"; // near_dup under minhash
    data += "{\"text\":\"" + distinct + "\"}\n"; // distinct, kept
    writeBytes(inPath, data);

    // Exact mode keeps near-duplicate
    Result rExact = runForge({ "clean", inPath, "--dedup", "exact" });
    CHECK(rExact.code == 0);
    auto repExact = parseJson(rExact.out);
    CHECK(repExact && repExact->get("keptRecords")->intOr() == 3);
    CHECK(repExact && repExact->get("reasons")->get("exact_dup")->intOr() == 1);

    // MinHash mode catches both exact_dup and near_dup, keeps distinct
    Result rMin = runForge({ "clean", inPath, "--near-dedup", "0.75", "--quarantine", quarPath, "--apply" });
    CHECK(rMin.code == 0);
    auto repMin = parseJson(rMin.out);
    CHECK(repMin && repMin->get("keptRecords")->intOr() == 2);
    CHECK(repMin && repMin->get("reasons")->get("exact_dup")->intOr() == 1);
    CHECK(repMin && repMin->get("reasons")->get("near_dup")->intOr() == 1);

    std::string quar = readBytes(quarPath);
    CHECK(quar.find("duplicateOfLine=1") != std::string::npos);

    // --dedup none keeps everything
    Result rNone = runForge({ "clean", inPath, "--dedup", "none" });
    CHECK(rNone.code == 0);
    auto repNone = parseJson(rNone.out);
    CHECK(repNone && repNone->get("keptRecords")->intOr() == 4);
}

void testCleanEvalContamination()
{
    TempDirGuard tmp("eval");
    std::string evalPath = tmp.path("eval.jsonl");
    std::string trainPath = tmp.path("train.jsonl");

    std::string evalDoc = "Evaluate whether the model memorizes benchmark questions from held out test sets.";
    std::string nearEval = "Evaluate whether the model memorizes benchmark questions from held out test suites.";
    std::string cleanDoc = "Completely unrelated training example about baking sourdough bread at home.";

    writeBytes(evalPath, "{\"text\":\"" + evalDoc + "\"}\n");
    writeBytes(trainPath,
               "{\"text\":\"" + evalDoc + "\"}\n" +
                   "{\"text\":\"" + nearEval + "\"}\n" +
                   "{\"text\":\"" + cleanDoc + "\"}\n");

    Result r = runForge({ "clean", trainPath, "--eval", evalPath, "--eval-threshold", "0.75" });
    CHECK(r.code == 0);
    auto rep = parseJson(r.out);
    CHECK(rep && rep->isObject());
    if (rep) {
        CHECK(rep->get("inputRecords")->intOr() == 3);
        CHECK(rep->get("keptRecords")->intOr() == 1);
        CHECK(rep->get("droppedRecords")->intOr() == 2);
        CHECK(rep->get("contaminationHits")->intOr() == 2);
        CHECK(rep->get("reasons")->get("eval_contamination")->intOr() == 2);
    }
}

void testCleanDryRunStdoutTextCsvAndReport()
{
    TempDirGuard tmp("io_formats");
    std::string txtPath = tmp.path("sample.txt");
    std::string outPath = tmp.path("should_not_exist.txt");
    std::string quarPath = tmp.path("should_not_exist_quar.jsonl");

    writeBytes(txtPath, "first line\nsecond line is longer\nfirst line\n");

    // Without --apply no --out or --quarantine file is created, and stderr says so
    Result rDry = runForge({ "clean", txtPath, "--out", outPath, "--quarantine", quarPath });
    CHECK(rDry.code == 0 && rDry.err.find("--apply") != std::string::npos);
    CHECK(!std::filesystem::exists(pathFromUtf8(outPath)));
    CHECK(!std::filesystem::exists(pathFromUtf8(quarPath)));
    auto repDry = parseJson(rDry.out);
    CHECK(repDry && repDry->get("dryRun")->boolOr(false) == true);
    CHECK(repDry && repDry->get("keptRecords")->intOr() == 2);
    CHECK(repDry && repDry->get("droppedRecords")->intOr() == 1);
    const JsonValue* ls = repDry ? repDry->get("lengthStats") : nullptr;
    CHECK(ls && ls->get("min")->intOr() == 10);
    CHECK(ls && ls->get("max")->intOr() == 21);
    CHECK(ls && ls->get("p50")->intOr() >= 10);
    CHECK(ls && ls->get("p90")->intOr() == 21);
    CHECK(ls && ls->get("p99")->intOr() == 21);

    // --out - streams cleaned records to out (not a change: no --apply needed) and the JSON report
    // to err
    Result rStdout = runForge({ "clean", txtPath, "--out", "-" });
    CHECK(rStdout.code == 0);
    CHECK(rStdout.out == "first line\nsecond line is longer\n");
    auto repErr = parseJson(rStdout.err);
    CHECK(repErr && repErr->get("keptRecords")->intOr() == 2 && repErr->get("dryRun")->boolOr(true) == false);

    // CSV auto-detection + --text-field
    std::string csvPath = tmp.path("data.csv");
    std::string csvOut = tmp.path("data_out.csv");
    writeBytes(csvPath, "id,prompt\n1,\"hello   world\"\n2,\"hello   world\"\n");
    Result rCsv = runForge({ "clean", csvPath, "--text-field", "prompt", "--normalize-ws", "--out", csvOut, "--apply" });
    CHECK(rCsv.code == 0);
    auto repCsv = parseJson(rCsv.out);
    CHECK(repCsv && repCsv->get("keptRecords")->intOr() == 2); // header + 1 unique row
    CHECK(repCsv && repCsv->get("droppedRecords")->intOr() == 1);
    CHECK(readBytes(csvOut) == "id,prompt\n1,hello world\n");
}

} // namespace cleanTests

void runCleanTestSuite()
{
    int before = checks, failedBefore = failures;
    cleanTests::testCleanHelpAndInvalidArgs();
    cleanTests::testCleanUtf8AndMalformedJson();
    cleanTests::testCleanQualityFiltersAndRequireField();
    cleanTests::testCleanPiiDropAndRedact();
    cleanTests::testCleanExactAndMinHashDedup();
    cleanTests::testCleanEvalContamination();
    cleanTests::testCleanDryRunStdoutTextCsvAndReport();
    std::fprintf(stderr, "clean: %d checks, %d failures\n", checks - before, failures - failedBefore);
}

int runCleanTests()
{
    int before = failures;
    runCleanTestSuite();
    return failures == before ? 0 : 1;
}
