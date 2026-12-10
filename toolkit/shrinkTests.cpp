// Tests of shrink.cpp, run by tests.cpp.
#include "tests.h"

int runShrinkTests()
{
    const int before = failures;
    const std::string dir = makeTempDir();
    const std::string worker = testExecutablePath();

    // 1. Retains two non-adjacent JSONL records that only fail together while avoiding syntax-error exit code
    const std::string jsonlIn = dir + "failing.jsonl";
    const std::string jsonlOut = dir + "min.jsonl";
    std::string content;
    for (int i = 0; i < 24; ++i) {
        if (i == 4)
            content += "{\"idx\":4,\"tag\":\"TRIGGER_ALPHA\"}\n";
        else if (i == 19)
            content += "{\"idx\":19,\"tag\":\"TRIGGER_BETA\"}\n";
        else
            content += "{\"idx\":0,\"noise\":\"same_repeated_row\"}\n";
    }
    writeFixture(jsonlIn, content);

    auto shrunk = runForge({ "shrink", "--out", jsonlOut, "--err-grep", "alpha+beta", jsonlIn, "--",
                             worker, "--child", "shrink-bug", "{}" });
    CHECK(shrunk.code == 0);
    if (auto j = parseJson(shrunk.out)) {
        CHECK(j->get("mode")->strOr() == "jsonl");
        CHECK(j->get("targetExitCode")->intOr() == 42);
        CHECK(j->get("originalUnits")->intOr() == 24);
        CHECK(j->get("minimizedUnits")->intOr() == 2);
        CHECK(j->get("oneMinimal")->boolOr() == true);
        const auto* kept = j->get("keptIndices");
        CHECK(kept && kept->arrVal.size() == 2 && kept->arrVal[0].intOr() == 4 && kept->arrVal[1].intOr() == 19);
    }
    auto minText = readFile(jsonlOut);
    CHECK(minText && minText->find("TRIGGER_ALPHA") != std::string::npos &&
          minText->find("TRIGGER_BETA") != std::string::npos && minText->find("same_repeated_row") == std::string::npos);

    // 2. Stdin delivery + --in-place atomic replacement + exit 1 when initial input does not fail
    const std::string textIn = dir + "lines.txt";
    writeFixture(textIn, "noise\nTRIGGER_ALPHA\nmiddle\nTRIGGER_BETA\ntail\n");
    auto inPlace = runForge({ "shrink", "--in-place", textIn, "--", worker, "--child", "shrink-bug" });
    CHECK(inPlace.code == 0);
    CHECK(readFile(textIn) == "TRIGGER_ALPHA\nTRIGGER_BETA\n");

    const std::string passingIn = dir + "passing.txt";
    writeFixture(passingIn, "harmless line\n");
    auto noFail = runForge({ "shrink", passingIn, "--", worker, "--child", "shrink-bug" });
    CHECK(noFail.code == 1 && noFail.out.empty());

    removeAll(dir);
    return failures == before ? 0 : 1;
}
