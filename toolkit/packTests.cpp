// Tests of pack.cpp, run by tests.cpp.
#include "tests.h"

Result runPackFixture(std::vector<std::string_view> args, std::string_view input)
{
    Result result;
    JsonIo io{ [=] { return std::string(input); }, [] { return false; } };
    result.code = runPackWithIo(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString }, io);
    return result;
}

void packKeepsGroupAssignmentsAcrossReorderedAndAddedRows()
{
    const std::string_view x = R"({"g":"x","id":1})";
    const std::string_view y = R"({"g":"y","id":2})";
    const std::string_view z = R"({"g":"z","id":3})";
    const std::string_view escaped = R"({"g":"\u0078","id":4})";
    const std::string_view numeric = R"({"g":1,"id":5})";
    const std::string_view text = R"({"g":"1","id":6})";
    const std::string argsText = "\xEF\xBB\xBF" + std::string(x) + "\r\n\r\n" + std::string(y) + "\n" + std::string(z);
    auto first = runPackFixture({ "--group", "g", "--ratios", "60:20:20" }, argsText);
    CHECK(first.code == 0);
    auto expected = [](std::string_view split, std::string_view record) {
        return "{\"split\":\"" + std::string(split) + "\",\"record\":" + std::string(record) + "}\n";
    };
    CHECK(first.out == expected("val", x) + expected("test", y) + expected("train", z));
    auto more = runPackFixture({ "--group", "g", "--ratios", "60:20:20" },
                               std::string(y) + "\n" + std::string(escaped) + "\n" + std::string(text) + "\n" + std::string(x) + "\n" + std::string(numeric) + "\n" + std::string(z));
    CHECK(more.code == 0);
    CHECK(more.out == expected("test", y) + expected("val", escaped) + expected("train", text) + expected("val", x) + expected("val", numeric) + expected("train", z));
}

void packUsesFirstFittingWindowAndDoesNotMixSplits()
{
    auto result = runPackFixture({ "--group", "g", "--ctx", "10", "--length-field", "n" },
                                 R"({"g":"z","n":2,"id":"first small"})"
                                 "\n"
                                 R"({"g":"z","n":8})"
                                 "\n"
                                 R"({"g":"y","n":1})"
                                 "\n"
                                 R"({"g":"z","n":7})"
                                 "\n"
                                 R"({"g":"z","n":4})"
                                 "\n"
                                 R"({"g":"z","n":2,"id":"second small"})"
                                 "\n"
                                 R"({"g":"z","n":5})"
                                 "\n");
    CHECK(result.code == 0);
    CHECK(result.out ==
          R"({"split":"train","tokens":10,"padding":0,"records":[{"g":"z","n":8},{"g":"z","n":2,"id":"first small"}]})"
          "\n"
          R"({"split":"train","tokens":9,"padding":1,"records":[{"g":"z","n":7},{"g":"z","n":2,"id":"second small"}]})"
          "\n"
          R"({"split":"train","tokens":9,"padding":1,"records":[{"g":"z","n":5},{"g":"z","n":4}]})"
          "\n"
          R"({"split":"val","tokens":1,"padding":9,"records":[{"g":"y","n":1}]})"
          "\n");
    auto single = runPackFixture({ "--ctx", "10" }, R"({"tokens":10,"id":9007199254740993})");
    CHECK(single.code == 0);
    CHECK(single.out == R"({"tokens":10,"padding":0,"records":[{"tokens":10,"id":9007199254740993}]})"
                        "\n");
}

void packRejectsInvalidRecordsWithoutPartialOutput()
{
    for (std::string_view invalid : { R"({"tokens":11,"g":"x"})", R"({"tokens":2.5,"g":"x"})",
                                      R"({"tokens":2,"g":"x","g":"y"})", R"({"tokens":2})", "{" }) {
        auto result = runPackFixture({ "--ctx", "10", "--group", "g" },
                                     "{\"tokens\":2,\"g\":\"x\"}\n\n" + std::string(invalid));
        CHECK(result.code == 1 && result.out.empty() && result.err.find("<stdin>:3:") != std::string::npos);
    }
    auto badRatio = runPackFixture({ "--group", "g", "--ratios", "80:10:9" }, "");
    CHECK(badRatio.code == 2 && badRatio.out.empty() && badRatio.err.find("--ratios") != std::string::npos);
}

int runPackTests()
{
    const int before = failures;
    packKeepsGroupAssignmentsAcrossReorderedAndAddedRows();
    packUsesFirstFittingWindowAndDoesNotMixSplits();
    packRejectsInvalidRecordsWithoutPartialOutput();
#ifdef _WIN32
    const auto exe = testExecutablePath();
    const auto forge = exe.substr(0, exe.find_last_of("/\\") + 1) + "forge.exe";
    auto piped = runProcess(forge, std::vector<std::string>{ "pack", "--ctx", "10" }, "{\"tokens\":2}\n\x1a\n");
    CHECK(piped && piped->exitCode == 1 && piped->out.empty() && piped->err.find("<stdin>:2:") != std::string::npos);
#endif
    return failures == before ? 0 : 1;
}
