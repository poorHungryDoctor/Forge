// Tests of shake.cpp, run by tests.cpp.
#include "tests.h"

int runShakeTests()
{
    const int before = failures;
    const std::string dir = makeTempDir();
    const std::string worker = testExecutablePath();

    withCurrentDirectory(dir, [&] {
        std::error_code ec;
        std::filesystem::create_directories("in", ec);
        writeFixture("in/a.txt", "alpha");
        writeFixture("in/b.txt", "beta");

        // 1. Deterministic command passes all factors (exit 0)
        auto pure = runForge({ "shake", "--in", "in", "--out", "out", "--", worker, "--child", "shake-probe", "pure" });
        CHECK(pure.code == 0);
        if (auto j = parseJson(pure.out)) {
            CHECK(j->get("deterministic")->boolOr() == true);
            CHECK(j->get("differingFactors")->arrVal.empty());
            CHECK(j->get("minimalDiffPair")->isNull());
        }

        // 2. Timezone-sensitive command caught by 'tz' factor (exit 3)
        auto tz = runForge({ "shake", "--factors", "repeat,tz", "--out", "out", "--", worker, "--child", "shake-probe", "tz" });
        CHECK(tz.code == 3);
        if (auto j = parseJson(tz.out)) {
            CHECK(j->get("deterministic")->boolOr() == false);
            CHECK(j->get("differingFactors")->arrVal.size() == 1 &&
                  j->get("differingFactors")->arrVal[0].strOr() == "tz");
            CHECK(j->get("minimalDiffPair")->get("factor")->strOr() == "tz");
        }

        // 3. Input creation/mtime order sensitivity caught by 'order' factor, and thread sensitivity by 'threads'
        auto ord = runForge({ "shake", "--in", "in", "--factors", "order", "--", worker, "--child", "shake-probe", "order" });
        CHECK(ord.code == 3);

        auto thr = runForge({ "shake", "--factors", "threads", "--threads-var", "FORGE_TEST_THREADS", "--",
                              worker, "--child", "shake-probe", "threads" });
        CHECK(thr.code == 3);

        // 4. Failing baseline command rejected with exit 1 instead of false-positive determinism
        auto badBase = runForge({ "shake", "--factors", "repeat", "--", worker, "--child", "fail" });
        CHECK(badBase.code == 1 && badBase.out.empty());

        // 5. init is opt-in, and an unknown factor is a usage error.
        if (auto j = parseJson(pure.out)) {
            for (const auto& f : j->get("factors")->arrVal)
                CHECK(f.get("factor")->strOr() != "init");
        }
        auto badFactor = runForge({ "shake", "--factors", "bogus", "--", worker, "--child", "shake-probe", "pure" });
        CHECK(badFactor.code == 2);

        // 6. init: a program built by the command under shake. An uninitialized local reads 0 under
        // the baseline's zero fill and 0xAAAAAAAA under the pattern fill (exit 3); a program that
        // reads none is identical (exit 0); a command that compiles nothing has no proof (exit 1).
        writeFixture("uninit.cpp",
                     "#include <cstdio>\n"
                     "__attribute__((noinline)) int f(int n) { int x; if (n > 100) x = 1; return x; }\n"
                     "int main(int argc, char**) { std::printf(\"%d\\n\", f(argc)); }\n");
        writeFixture("clean.cpp",
                     "#include <cstdio>\n"
                     "int main(int argc, char**) { int x = argc; std::printf(\"%d\\n\", x); }\n");
        auto bad = runForge({ "shake", "--factors", "init", "--in", "uninit.cpp", "--out", "none", "--",
                              worker, "--child", "shake-build", "uninit.cpp" });
        CHECK(bad.code == 3);
        if (auto j = parseJson(bad.out)) {
            CHECK(j->get("differingFactors")->arrVal.size() == 1 &&
                  j->get("differingFactors")->arrVal[0].strOr() == "init");
            CHECK(j->get("minimalDiffPair")->get("diff")->get("stdoutChanged")->boolOr() == true);
            CHECK(j->get("minimalDiffPair")->get("baseline")->get("env")->get("CCC_OVERRIDE_OPTIONS")->strOr() ==
                  "+-ftrivial-auto-var-init=zero");
            CHECK(j->get("minimalDiffPair")->get("perturbed")->get("env")->get("CCC_OVERRIDE_OPTIONS")->strOr() ==
                  "+-ftrivial-auto-var-init=pattern");
#ifdef _WIN32
            CHECK(j->get("factors")->arrVal[0].get("note")->strOr().find("heap is not varied") != std::string::npos);
#endif
        }
        auto good = runForge({ "shake", "--factors", "init", "--in", "clean.cpp", "--out", "none", "--",
                               worker, "--child", "shake-build", "clean.cpp" });
        CHECK(good.code == 0);
        auto nothing = runForge({ "shake", "--factors", "init", "--out", "none", "--", worker, "--child", "shake-probe", "pure" });
        CHECK(nothing.code == 1 && nothing.out.empty());
    });

    removeAll(dir);
    return failures == before ? 0 : 1;
}
