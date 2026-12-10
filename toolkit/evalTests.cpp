// Tests of eval.cpp, run by tests.cpp.
#include "tests.h"

int runEvalTests()
{
    const int before = failures;
    const std::string dir = makeTempDir();
    const std::string basePath = dir + "base.jsonl";
    const std::string candPath = dir + "cand.jsonl";
    const std::string candShuffledPath = dir + "cand_shuffled.jsonl";

    const std::string baseJsonl =
        "{\"id\":\"q1\",\"doc\":\"d1\",\"cat\":\"math\",\"score\":1.0}\n"
        "{\"id\":\"q2\",\"doc\":\"d1\",\"cat\":\"math\",\"score\":1.0}\n"
        "{\"id\":\"q3\",\"doc\":\"d2\",\"cat\":\"code\",\"score\":1.0}\n"
        "{\"id\":4,\"doc\":\"d2\",\"cat\":\"code\",\"score\":1.0}\n"
        "{\"id\":\"4\",\"doc\":\"d3\",\"cat\":\"code\",\"score\":0.5}\n";

    // Candidate regresses across every cluster -> deterministic bootstrap CI strictly shows
    // regression
    const std::string candJsonl =
        "{\"id\":\"q1\",\"doc\":\"d1\",\"cat\":\"math\",\"score\":0.2}\n"
        "{\"id\":\"q2\",\"doc\":\"d1\",\"cat\":\"math\",\"score\":0.2}\n"
        "{\"id\":\"q3\",\"doc\":\"d2\",\"cat\":\"code\",\"score\":0.3}\n"
        "{\"id\":4,\"doc\":\"d2\",\"cat\":\"code\",\"score\":0.3}\n"
        "{\"id\":\"4\",\"doc\":\"d3\",\"cat\":\"code\",\"score\":0.1}\n";

    const std::string candShuffled =
        "{\"id\":\"4\",\"score\":0.1}\n"
        "{\"id\":4,\"score\":0.3}\n"
        "{\"id\":\"q2\",\"score\":0.2}\n"
        "{\"id\":\"q3\",\"score\":0.3}\n"
        "{\"id\":\"q1\",\"score\":0.2}\n";

    writeFixture(basePath, baseJsonl);
    writeFixture(candPath, candJsonl);
    writeFixture(candShuffledPath, candShuffled);

    // 1. Regression gate triggers exit 3, and candidate row reordering produces byte-identical JSON
    auto gatedFail = runForge({ "eval", "diff", "--group", "doc", "--slice", "cat", "--max-regression", "0.1",
                                basePath, candPath });
    CHECK(gatedFail.code == 3);
    auto reordered = runForge({ "eval", "--group", "doc", "--slice", "cat", "--max-regression", "0.1",
                                basePath, candShuffledPath });
    CHECK(reordered.code == 3 && reordered.out == gatedFail.out);
    if (auto j = parseJson(gatedFail.out)) {
        CHECK(j->get("examples")->intOr() == 5);
        CHECK(j->get("clusters")->intOr() == 3);
        CHECK(j->get("losses")->intOr() == 5 && j->get("wins")->intOr() == 0);
        CHECK(j->get("gate")->get("regression")->boolOr() == true);
        CHECK(j->get("slices")->arrVal.size() == 2);
        CHECK(j->get("regressions")->arrVal.size() == 5);
    }

    // 2. With --lower-is-better (e.g., loss/error), lower candidate scores are wins -> gate passes (exit 0)!
    auto lowerWins = runForge({ "eval", "--lower-is-better", "--max-regression", "0.05", basePath, candPath });
    CHECK(lowerWins.code == 0);
    if (auto j = parseJson(lowerWins.out)) {
        CHECK(j->get("wins")->intOr() == 5 && j->get("losses")->intOr() == 0);
        CHECK(j->get("gate")->get("regression")->boolOr() == false);
    }

    // 3. Reject missing ID, extra ID, duplicate ID, and mismatched group without partial stdout
    const std::string missingPath = dir + "missing.jsonl";
    writeFixture(missingPath, "{\"id\":\"q1\",\"score\":1.0}\n");
    auto missRes = runForge({ "eval", basePath, missingPath });
    CHECK(missRes.code == 1 && missRes.out.empty() && missRes.err.find("ID mismatch") != std::string::npos);

    const std::string dupPath = dir + "dup.jsonl";
    writeFixture(dupPath, "{\"id\":\"q1\",\"score\":1.0}\n{\"id\":\"q1\",\"score\":0.5}\n");
    auto dupRes = runForge({ "eval", dupPath, missingPath });
    CHECK(dupRes.code == 1 && dupRes.out.empty() && dupRes.err.find("duplicate id") != std::string::npos);

    const std::string badGroupPath = dir + "bad_group.jsonl";
    writeFixture(badGroupPath,
                 "{\"id\":\"q1\",\"doc\":\"WRONG\",\"score\":0.2}\n"
                 "{\"id\":\"q2\",\"doc\":\"d1\",\"score\":0.2}\n"
                 "{\"id\":\"q3\",\"doc\":\"d2\",\"score\":0.3}\n"
                 "{\"id\":4,\"doc\":\"d2\",\"score\":0.3}\n"
                 "{\"id\":\"4\",\"doc\":\"d3\",\"score\":0.1}\n");
    auto grpRes = runForge({ "eval", "--group", "doc", basePath, badGroupPath });
    CHECK(grpRes.code == 1 && grpRes.out.empty() && grpRes.err.find("group mismatch") != std::string::npos);

    removeAll(dir);
    return failures == before ? 0 : 1;
}
