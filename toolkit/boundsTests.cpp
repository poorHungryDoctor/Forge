// Tests of bounds.cpp, run by tests.cpp.
#include "tests.h"

std::string boundsFunction(std::string_view body, std::string_view type = "double",
                           std::string_view parameters = "double %a, double %b")
{
    return "define " + std::string(type) + " @test(" + std::string(parameters) + ") {\nentry:\n" +
           std::string(body) + "\n}\n";
}

void boundsArithmeticMatchesHandDerivedBudgets(const std::string& clang)
{
    constexpr double u = 0x1p-53;
    for (std::string_view opcode : { "fadd", "fsub", "fmul" }) {
        auto report = boundIr(clang, boundsFunction("%v = " + std::string(opcode) + " double %a, %b\nret double %v"),
                              "test", std::vector<double>{ 2, 3 });
        CHECK(report.has_value());
        if (!report)
            continue;
        double scale = opcode == "fmul" ? 6 : 5;
        CHECK(report->result.magnitude >= scale);
        CHECK(report->result.magnitude < scale * (1 + 1e-12));
        CHECK(report->result.absoluteError >= scale * u);
        CHECK(report->result.absoluteError < scale * u * (1 + 1e-12));
        CHECK(report->roundingOperations == 1);
        CHECK(report->steps.size() == 1 && report->steps[0].irLine > 0);
    }
    auto cancellation = boundIr(clang, boundsFunction("%v = fsub double %a, %a\nret double %v"),
                                "test", std::vector<double>{ 1, 1 });
    CHECK(cancellation && cancellation->result.magnitude == 0 && cancellation->result.absoluteError == 0);
    auto shared = boundIr(clang, boundsFunction("%p = fmul double %a, %b\n%v = fsub double %p, %p\nret double %v"),
                          "test", std::vector<double>{ 1, 1 });
    CHECK(shared && shared->result.magnitude == 0 && shared->result.absoluteError == 0);
    auto negated = boundIr(clang, boundsFunction("%v = fneg double %a\nret double %v"),
                           "test", std::vector<double>{ 2, 3 });
    CHECK(negated && negated->result.magnitude == 2 && negated->result.absoluteError == 0 &&
          negated->roundingOperations == 0);
    auto zero = boundIr(clang, boundsFunction("%v = fmul double %a, 0.0\nret double %v"),
                        "test", std::vector<double>{ 1, 1 });
    CHECK(zero && zero->result.magnitude == 0 && zero->result.absoluteError == 0);
    auto constant = boundIr(clang, boundsFunction("ret double 0x3FF8000000000000", "double", ""),
                            "test", std::vector<double>{});
    CHECK(constant && constant->result.magnitude == 1.5 && constant->result.absoluteError == 0);

    auto addition = boundIr(clang, boundsFunction("%v = fadd double %a, %b\nret double %v"),
                            "test", std::vector<double>{ 0x1p53, 1 });
    volatile double large = 0x1p53, one = 1;
    CHECK(large + one == large); // Exact real sum is 2^53 + 1: observed absolute error is 1.
    CHECK(addition && addition->result.absoluteError >= 1 && addition->result.absoluteError < 1.01);

    auto sequential = boundIr(clang, boundsFunction("%s0 = fadd double %a, %b\n%s1 = fadd double %s0, %c\n%v = fadd double %s1, %d\nret double %v", "double", "double %a, double %b, double %c, double %d"), "test", std::vector<double>(4, 1));
    auto pairwise = boundIr(clang, boundsFunction("%s0 = fadd double %a, %b\n%s1 = fadd double %c, %d\n%v = fadd double %s0, %s1\nret double %v", "double", "double %a, double %b, double %c, double %d"), "test", std::vector<double>(4, 1));
    CHECK(sequential && sequential->result.absoluteError >= 9 * u &&
          sequential->result.absoluteError < 9 * u * (1 + 1e-12));
    CHECK(pairwise && pairwise->result.absoluteError >= 8 * u &&
          pairwise->result.absoluteError < 8 * u * (1 + 1e-12));
    CHECK(sequential && pairwise && pairwise->result.absoluteError < sequential->result.absoluteError);
}

void boundsDotCrossAndMatvecMatchKnownAnswers(const std::string& clang)
{
    constexpr double u = 0x1p-53;
    auto dotIr = readFile(fixturesDirectory() + "bounds/dot3.ll");
    CHECK(dotIr.has_value());
    if (!dotIr)
        return;
    auto dot = boundIr(clang, *dotIr, "dot3", std::vector<double>(6, 1));
    CHECK(dot.has_value());
    if (dot) {
        // Three product errors plus sums of magnitudes 2 and 3: first-order total 8u.
        CHECK(dot->result.absoluteError >= 8 * u);
        CHECK(dot->result.absoluteError < 8 * u * (1 + 1e-12));
        CHECK(dot->result.absoluteError < 3 * (3 * u / (1 - 3 * u)) * (1 + 1e-12));
        CHECK(dot->roundingOperations == 5);
    }
    std::string cross = boundsFunction(
        "%p = fmul double %a, %d\n%q = fmul double %b, %c\n%v = fsub double %p, %q\nret double %v",
        "double", "double %a, double %b, double %c, double %d");
    auto crossReport = boundIr(clang, cross, "test", std::vector<double>(4, 1));
    CHECK(crossReport && crossReport->result.absoluteError >= 4 * u &&
          crossReport->result.absoluteError < 4 * u * (1 + 1e-12));

    std::string dot2 = boundsFunction(
        "%p = fmul double %a, %c\n%q = fmul double %b, %d\n%v = fadd double %p, %q\nret double %v",
        "double", "double %a, double %b, double %c, double %d");
    auto cancelled = boundIr(clang, dot2, "test", std::vector<double>{ 0x1p27 + 1, 0x1p27, 0x1p27 - 1, 0x1p27 });
    volatile double a = 0x1p27 + 1, b = 0x1p27 - 1, c = 0x1p27;
    double p = a * b, q = -(c * c);
    CHECK(p + q == 0); // Exact real dot product is -1, not zero.
    CHECK(cancelled && cancelled->result.absoluteError >= 1);

    auto source = readFile(fixturesDirectory() + "bounds/operations.cpp");
    CHECK(source.has_value());
    if (!source)
        return;
    auto compiled = runProcess(clang, std::vector<std::string>{ "-x", "c++", "-O1", "-ffp-contract=off", "-fno-vectorize", "-fno-slp-vectorize", "-S", "-emit-llvm", "-o", "-", "-" }, *source);
    CHECK(compiled && compiled->exitCode == 0);
    if (!compiled || compiled->exitCode != 0)
        return;
    auto realDot = boundIr(clang, compiled->out, "dot3", std::vector<double>(6, 1));
    CHECK(realDot && realDot->roundingOperations == 5 &&
          realDot->result.absoluteError >= 8 * u && realDot->result.absoluteError < 8 * u * (1 + 1e-12));
    for (std::string_view name : { "cross_x", "cross_y", "cross_z" }) {
        auto report = boundIr(clang, compiled->out, name, std::vector<double>(4, 1));
        CHECK(report && report->roundingOperations == 3 && report->result.absoluteError >= 4 * u &&
              report->result.absoluteError < 4 * u * (1 + 1e-12));
    }
    // A = [[1,2,3],[-4,5,-6],[7,-8,9]], |x| <= [4,5,6].
    // |A||x| = [32,77,122]; gamma_3 |A||x| bounds each computed row.
    for (unsigned row = 0; row < 3; ++row) {
        auto report = boundIr(clang, compiled->out, "matvec_row" + std::to_string(row), std::vector<double>{ 4, 5, 6 });
        double scale = std::array<double, 3>{ 32, 77, 122 }[row];
        CHECK(report && report->result.magnitude >= scale && report->result.magnitude < scale * (1 + 1e-12));
        CHECK(report && report->result.absoluteError > 0 &&
              report->result.absoluteError < scale * (3 * u / (1 - 3 * u)) * (1 + 1e-12));
    }
}

void boundsFmaCastsAndHigherOrderTerms(const std::string& clang)
{
    constexpr double u = 0x1p-53;
    std::string parameters = "double %a, double %b, double %c";
    std::string fused = "declare double @llvm.fma.f64(double, double, double)\n" +
                        boundsFunction("%v = call double @llvm.fma.f64(double %a, double %b, double %c)\nret double %v",
                                       "double", parameters);
    auto fma = boundIr(clang, fused, "test", std::vector<double>(3, 1));
    auto separate = boundIr(clang, boundsFunction("%p = fmul double %a, %b\n%v = fadd double %p, %c\nret double %v", "double", parameters),
                            "test", std::vector<double>(3, 1));
    CHECK(fma && fma->roundingOperations == 1 && fma->result.absoluteError >= 2 * u &&
          fma->result.absoluteError < 2 * u * (1 + 1e-12));
    CHECK(separate && separate->roundingOperations == 2 && separate->result.absoluteError >= 3 * u &&
          separate->result.absoluteError < 3 * u * (1 + 1e-12));
    CHECK(fma && separate && fma->result.absoluteError < 0.68 * separate->result.absoluteError);
    // Clang -O2 emits this form for C++ `std::fma(float, float, float)`.
    auto floatFma = boundIr(clang, "declare float @llvm.fma.f32(float, float, float)\n" + boundsFunction("%v = tail call noundef float @llvm.fma.f32(float %a, float %b, float %c) #0\nret float %v", "float", "float %a, float %b, float %c") + "attributes #0 = { nounwind }\n", "test", std::vector<double>(3, 1));
    CHECK(floatFma && floatFma->result.absoluteError >= 2 * 0x1p-24 &&
          floatFma->result.absoluteError < 2 * 0x1p-24 * (1 + 1e-12));
    auto extended = boundIr(clang, boundsFunction("%v = fpext float %a to double\nret double %v", "double", "float %a"), "test", std::vector<double>{ 1 });
    CHECK(extended && extended->roundingOperations == 0 && extended->result.absoluteError == 0);
    auto narrowed = boundIr(clang, boundsFunction("%v = fptrunc double %a to float\nret float %v", "float", "double %a"), "test", std::vector<double>{ 1 });
    CHECK(narrowed && narrowed->roundingOperations == 1 && narrowed->result.absoluteError >= 0x1p-24 &&
          narrowed->result.absoluteError < 0x1p-24 * (1 + 1e-12));
    auto mixed = boundIr(clang, boundsFunction("%p = fmul float %a, %b\n%v = fpext float %p to double\nret double %v", "double", "float %a, float %b"), "test", std::vector<double>{ 1, 1 });
    CHECK(mixed && mixed->result.absoluteError >= 0x1p-24 && mixed->roundingOperations == 1);

    std::string body, previous = "%a";
    for (unsigned i = 0; i < 8; ++i) {
        std::string next = "%v" + std::to_string(i);
        body += next + " = fmul float " + previous + ", " + previous + "\n";
        previous = next;
    }
    auto powers = boundIr(clang, boundsFunction(body + "ret float " + previous, "float", "float %a"),
                          "test", std::vector<double>{ 1 });
    // Eight squarings have multiplicative perturbation exponent 1+2+...+128 = 255.
    double full = std::expm1(255 * std::log1p(0x1p-24));
    CHECK(powers && powers->result.absoluteError >= full &&
          powers->result.absoluteError < full * (1 + 1e-9));
    CHECK(powers && powers->result.absoluteError > 255 * 0x1p-24);
}

// The backend may evaluate `llvm.fmuladd` fused or unfused, so its bound must cover both.
void boundsFmuladdCoversFusedAndUnfusedEvaluation(const std::string& clang)
{
    constexpr double u = 0x1p-53;
    std::string parameters = "double %a, double %b, double %c";
    std::vector<double> magnitudes{ 2, 3, 5 };
    auto muladd = boundIr(clang, "declare double @llvm.fmuladd.f64(double, double, double)\n" + boundsFunction("%v = call double @llvm.fmuladd.f64(double %a, double %b, double %c)\nret double %v", "double", parameters), "test", magnitudes);
    auto fused = boundIr(clang, "declare double @llvm.fma.f64(double, double, double)\n" + boundsFunction("%v = call double @llvm.fma.f64(double %a, double %b, double %c)\nret double %v", "double", parameters), "test", magnitudes);
    auto unfused = boundIr(clang, boundsFunction("%p = fmul double %a, %b\n%v = fadd double %p, %c\nret double %v", "double", parameters), "test", magnitudes);
    CHECK(muladd && fused && unfused);
    if (!muladd || !fused || !unfused)
        return;
    // Hand derivation, |a| <= 2, |b| <= 3, |c| <= 5: unfused rounds the product (6u) and then the
    // sum (u*(6 + 6u + 5)), 17u to first order; fused rounds once, u*(6 + 5) = 11u.
    CHECK(muladd->roundingOperations == 2 && muladd->steps.size() == 1 && muladd->steps[0].opcode == "fmuladd");
    CHECK(muladd->result.magnitude >= 11 && muladd->result.magnitude < 11 * (1 + 1e-12));
    CHECK(muladd->result.absoluteError >= 17 * u && muladd->result.absoluteError < 17 * u * (1 + 1e-12));
    CHECK(muladd->result.absoluteError > fused->result.absoluteError);
    CHECK(muladd->result.absoluteError == unfused->result.absoluteError &&
          muladd->result.magnitude == unfused->result.magnitude);

    // fmuladd.c with Clang's default flags; fmuladd.ll is its committed x86_64-pc-windows-msvc
    // output, the live compile is the host target's.
    auto fixture = readFile(fixturesDirectory() + "bounds/fmuladd.ll");
    auto source = readFile(fixturesDirectory() + "bounds/fmuladd.c");
    CHECK(fixture && source);
    if (!fixture || !source)
        return;
    auto compiled = runProcess(clang, std::vector<std::string>{ "-x", "c", "-O2", "-S", "-emit-llvm", "-o", "-", "-" }, *source);
    CHECK(compiled && compiled->exitCode == 0);
    if (!compiled || compiled->exitCode != 0)
        return;
    for (const std::string& ir : { *fixture, compiled->out }) {
        CHECK(ir.find("tail call double @llvm.fmuladd.f64") != std::string::npos);
        CHECK(ir.find("tail call float @llvm.fmuladd.f32") != std::string::npos);
        // a1*b1 rounded once, then two multiply-adds of sums bounded by 2 and 3: 1 + (1+2) + (1+3)
        // = 8u. A single rounding per multiply-add would give 1 + 2 + 3 = 6u.
        auto dot = boundIr(clang, ir, "dot3", std::vector<double>(6, 1));
        CHECK(dot && dot->roundingOperations == 5 && dot->result.absoluteError >= 8 * u &&
              dot->result.absoluteError < 8 * u * (1 + 1e-12));
        // Binary32 second-order terms are relative O(u), u = 2^-24: bracket 1e-6, not 1e-12.
        auto dotf = boundIr(clang, ir, "dot3f", std::vector<double>(6, 1));
        CHECK(dotf && dotf->result.absoluteError >= 8 * 0x1p-24 &&
              dotf->result.absoluteError < 8 * 0x1p-24 * (1 + 1e-6));
        // |x| <= 1. Inner to outer: (1/8 + 3/8)u, then 1/2u inherited + (3/8 + 7/8)u, then
        // 7/4u inherited + (7/8 + 15/8)u: 36/8 = 4.5u, with magnitude 15/8.
        auto horner = boundIr(clang, ir, "horner", std::vector<double>{ 1 });
        CHECK(horner && horner->roundingOperations == 6 && horner->result.magnitude >= 1.875 &&
              horner->result.magnitude < 1.875 * (1 + 1e-12) && horner->result.absoluteError >= 4.5 * u &&
              horner->result.absoluteError < 4.5 * u * (1 + 1e-12));
    }

    // Both evaluations of dot3f's two multiply-adds against an exact binary64 reference.
    auto bound = boundIr(clang, *fixture, "dot3f", std::vector<double>(6, 2));
    CHECK(bound.has_value());
    if (!bound)
        return;
    // Products and sums of these k/2^14 values, and every float rounding of them, are multiples of
    // 2^-28 below 2^4, so binary64 holds them exactly and one cast to float is the fused result.
    auto fusedAdd = [](float a, float b, float c) { return static_cast<float>(static_cast<double>(a) * b + c); };
    auto unfusedAdd = [](float a, float b, float c) {
        volatile float product = a * b;
        return product + c;
    };
    std::mt19937 generator(5821);
    std::uniform_int_distribution<int> integers(-32768, 32768);
    bool observedError = false, observedDifference = false;
    for (unsigned sample = 0; sample < 1000; ++sample) {
        std::array<float, 6> x;
        for (float& value : x)
            value = static_cast<float>(integers(generator)) / 16384.0f;
        double exact = static_cast<double>(x[0]) * x[3] + static_cast<double>(x[1]) * x[4] +
                       static_cast<double>(x[2]) * x[5];
        volatile float right = x[1] * x[4];
        for (unsigned mask = 0; mask < 4; ++mask) {
            float sum = mask & 1 ? fusedAdd(x[0], x[3], right) : unfusedAdd(x[0], x[3], right);
            float actual = mask & 2 ? fusedAdd(x[2], x[5], sum) : unfusedAdd(x[2], x[5], sum);
            double error = std::abs(static_cast<double>(actual) - exact);
            observedError |= error != 0;
            CHECK(error <= bound->result.absoluteError);
        }
        observedDifference |= fusedAdd(x[0], x[3], right) != unfusedAdd(x[0], x[3], right);
    }
    CHECK(observedError && observedDifference);
}

void boundsUnderflowAndMeasuredFloatErrors(const std::string& clang)
{
    auto tiny = boundIr(clang, boundsFunction("%v = fmul double %a, %b\nret double %v"),
                        "test", std::vector<double>{ 0x1p-537, 0x1p-538 });
    CHECK(tiny && tiny->result.absoluteError >= std::numeric_limits<double>::denorm_min() &&
          tiny->result.absoluteError <= 8 * std::numeric_limits<double>::denorm_min());
    auto floatTiny = boundIr(clang, boundsFunction("%v = fmul float %a, %b\nret float %v", "float", "float %a, float %b"),
                             "test", std::vector<double>{ 0x1p-149, 0.5 });
    volatile float a = 0x1p-149f, b = 0.5f;
    CHECK(a * b == 0);
    CHECK(floatTiny && floatTiny->result.absoluteError >= 0x1p-150 &&
          floatTiny->result.absoluteError < 0x1p-150 * (1 + 1e-6));

    std::string body =
        "%p0 = fmul float %a0, %b0\n%p1 = fmul float %a1, %b1\n%s = fadd float %p0, %p1\n"
        "%p2 = fmul float %a2, %b2\n%v = fadd float %s, %p2\nret float %v";
    auto report = boundIr(clang, boundsFunction(body, "float", "float %a0, float %a1, float %a2, float %b0, float %b1, float %b2"),
                          "test", std::vector<double>(6, 2));
    CHECK(report.has_value());
    if (!report)
        return;
    std::mt19937 generator(71291);
    std::uniform_int_distribution<int> integers(-32768, 32768);
    bool observedError = false;
    for (unsigned sample = 0; sample < 1000; ++sample) {
        std::array<float, 6> x;
        for (float& value : x)
            value = static_cast<float>(integers(generator)) / 16384.0f;
        // Products and sums of these dyadic inputs are exact in binary64.
        double exact = static_cast<double>(x[0]) * x[3] + static_cast<double>(x[1]) * x[4] +
                       static_cast<double>(x[2]) * x[5];
        volatile float p0 = x[0] * x[3], p1 = x[1] * x[4], p2 = x[2] * x[5];
        volatile float sum = p0 + p1;
        float actual = sum + p2;
        double error = std::abs(static_cast<double>(actual) - exact);
        observedError |= error != 0;
        CHECK(error <= report->result.absoluteError);
    }
    CHECK(observedError);
}

void boundsRejectUnsupportedOrInvalidSemantics(const std::string& clang)
{
    struct Case {
        std::string ir;
        std::vector<double> inputs;
        std::string message;
    };
    std::vector<Case> cases{
        { boundsFunction("%v = fadd fast double %a, %b\nret double %v"), { 1, 1 }, "flags" },
        { boundsFunction("%v = fdiv double %a, %b\nret double %v"), { 1, 1 }, "fdiv" },
        { boundsFunction("%v = fmul double %a, %b\nret double %v"), { 1e308, 1e308 }, "overflow" },
        { boundsFunction("%v = fptrunc double %a to float\nret float %v", "float", "double %a"),
          { 1e100 },
          "overflow" },
        { boundsFunction("ret double %a"), { -1, 1 }, "magnitude" },
        { boundsFunction("ret double %a"), { std::numeric_limits<double>::infinity(), 1 }, "magnitude" },
        { boundsFunction("ret double %a"), { std::numeric_limits<double>::quiet_NaN(), 1 }, "magnitude" },
        { boundsFunction("ret double %a"), { 1 }, "every argument" },
        { boundsFunction("ret double %a"), { 1, 1, 1 }, "every argument" },
        { boundsFunction("ret double poison"), { 1, 1 }, "constant" },
        { boundsFunction("ret double 0x7FF0000000000000"), { 1, 1 }, "non-finite" },
        { boundsFunction("%v = fadd double %a, %missing\nret double %v"), { 1, 1 }, "validation" },
        { boundsFunction("br label %next\nnext:\nret double %a"), { 1, 1 }, "instruction" },
        { boundsFunction("%v = load double, ptr %a\nret double %v", "double", "ptr %a"),
          { 1 },
          "scalar" },
        { boundsFunction("%v = fadd <2 x double> %a, %a\nret <2 x double> %v",
                         "<2 x double>", "<2 x double> %a"),
          { 1 },
          "scalar" },
        { "define double @test(double %a) #0 { ret double %a }\n"
          "attributes #0 = { \"denormal-fp-math\"=\"preserve-sign,preserve-sign\" }\n",
          { 1 },
          "attributes" },
        { "define double @test(double %a) strictfp { ret double %a }\n", { 1 }, "attributes" },
        { boundsFunction("%v = fadd double %a, %b, !fpmath !0\nret double %v") + "!0 = !{float 2.0}\n",
          { 1, 1 },
          "metadata" },
        // Clang -fno-signed-zeros (and -ffinite-math-only, -fassociative-math) flags the call.
        { "declare double @llvm.fmuladd.f64(double, double, double)\n" +
              boundsFunction("%v = tail call nsz double @llvm.fmuladd.f64(double %a, double %b, double %a)\nret double %v"),
          { 1, 1 },
          "unflagged" },
        { "declare double @llvm.fma.f64(double, double, double)\n" +
              boundsFunction("%v = call double @llvm.fma.f64(double %a, double %b, double %a) #0\nret double %v") +
              "attributes #0 = { \"denormal-fp-math\"=\"positive-zero\" }\n",
          { 1, 1 },
          "attributes" }
    };
    for (const auto& test : cases) {
        auto result = boundIr(clang, test.ir, "test", test.inputs);
        CHECK(!result);
        if (!result)
            check(result.error().find(test.message) != std::string::npos, result.error().c_str(), __FILE__, __LINE__);
    }
    auto missing = boundIr(clang, boundsFunction("ret double %a"), "absent", std::vector<double>{ 1, 1 });
    CHECK(!missing && missing.error().find("not found") != std::string::npos);
    auto quoted = boundIr(clang, "define double @\"quoted name\"(double %\"a b\") { ret double %\"a b\" }\n",
                          "\"quoted name\"", std::vector<double>{ 2 });
    CHECK(quoted && quoted->result.magnitude == 2);
    int original = std::fegetround();
    CHECK(std::fesetround(FE_UPWARD) == 0);
    auto wrongHost = boundIr(clang, boundsFunction("ret double %a"), "test", std::vector<double>{ 1, 1 });
    CHECK(std::fesetround(original) == 0);
    CHECK(!wrongHost && wrongHost.error().find("analysis host") != std::string::npos);
}

void boundsCliAndScientificJson(const std::string& clang)
{
    JsonWriter number;
    number.beginArray().number(0x1p-53).number(std::numeric_limits<double>::denorm_min()).endArray();
    auto decoded = parseJson(number.text());
    CHECK(decoded && decoded->arrVal[0].numVal == 0x1p-53 &&
          decoded->arrVal[1].numVal == std::numeric_limits<double>::denorm_min());
    bool threw = false;
    try {
        JsonWriter invalid;
        invalid.number(std::numeric_limits<double>::infinity());
    } catch (const std::logic_error&) {
        threw = true;
    }
    CHECK(threw);
    Result help = runForge({ "bounds", "--help" });
    CHECK(help.code == 0 && help.out.starts_with("usage: forge bounds") && help.err.empty());
    CHECK(runForge({ "--help" }).out.find("bounds") != std::string::npos);
    std::string file = fixturesDirectory() + "bounds/dot3.ll";
    Result report = runForge({ "bounds", file, "--function", "dot3", "--magnitudes", "1,1,1,1,1,1" });
    CHECK(report.code == 0 && report.err.empty());
    auto json = parseJson(report.out);
    CHECK(json && json->get("status") && json->get("status")->strVal == "bounded");
    CHECK(json && json->get("assumptions") && json->get("assumptions")->arrVal.size() == 4);
    if (json && json->get("result")) {
        auto ir = readFile(file);
        auto direct = ir ? boundIr(clang, *ir, "dot3", std::vector<double>(6, std::nextafter(1.0, 2.0))) : std::expected<BoundsReport, std::string>(std::unexpected("missing fixture"));
        CHECK(direct && json->get("result")->get("absoluteError")->numVal > direct->result.absoluteError);
        CHECK(json->get("result")->get("absoluteError")->numVal < 8 * 0x1p-53 * (1 + 1e-12));
    }
    for (std::string_view input : { "-1,1,1,1,1,1", "nan,1,1,1,1,1", "1,", "1,,1", "1e-999", "1e999", "1junk" }) {
        Result invalid = runForge({ "bounds", file, "--function", "dot3", "--magnitudes", input });
        CHECK(invalid.code == 2 && invalid.out.empty() && invalid.err.starts_with("forge bounds:"));
    }
    Result missing = runForge({ "bounds", "missing-bounds-file.ll", "--function", "dot3", "--magnitudes", "1" });
    CHECK(missing.code == 2 && missing.out.empty() && missing.err.find("missing-bounds-file") != std::string::npos);
    Result syntax = runForge({ "bounds" });
    CHECK(syntax.code == 2 && syntax.out.empty() && syntax.err.starts_with("forge bounds:"));
    Result wrongCount = runForge({ "bounds", file, "--function", "dot3", "--magnitudes", "1" });
    CHECK(wrongCount.code == 2 && wrongCount.out.empty() && wrongCount.err.find("every argument") != std::string::npos);
}

int runBoundsTests()
{
    int before = checks, failedBefore = failures;
    CompileCommand command;
    command.file = "input.c";
    command.arguments = { "clang" };
    auto clang = findPinnedClang(command);
    CHECK(clang.has_value());
    if (clang) {
        boundsArithmeticMatchesHandDerivedBudgets(*clang);
        boundsDotCrossAndMatvecMatchKnownAnswers(*clang);
        boundsFmaCastsAndHigherOrderTerms(*clang);
        boundsFmuladdCoversFusedAndUnfusedEvaluation(*clang);
        boundsUnderflowAndMeasuredFloatErrors(*clang);
        boundsRejectUnsupportedOrInvalidSemantics(*clang);
        boundsCliAndScientificJson(*clang);
    }
    std::fprintf(stderr, "bounds: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
