// Tests of opt.cpp, run by tests.cpp.
#include "tests.h"

// --- forge opt: the structural IR reader and the loop analysis ---

namespace {
// A hand-written unit for readIrModule. Expected values below are read off this text: three unnamed
// parameters make the unlabelled entry block %3; !18 is a call inlined from a header whose DIFile
// names an absolute path, so its directory is ignored; !16 sits in a lexical block of !8. The
// invoke's destinations and the landingpad's clause sit on lines of their own, as clang prints
// them, and use-list order directives (`-emit-llvm-uselists`) end the body.
const char* const irStructure = R"IR(
define dso_local float @dot(ptr noalias noundef %0, ptr noundef %1, i32 noundef %2) local_unnamed_addr #0 !dbg !8 {
  %4 = icmp sgt i32 %2, 0, !dbg !15
  br i1 %4, label %5, label %20, !dbg !16

5:                                                ; preds = %3
  %6 = zext nneg i32 %2 to i64, !dbg !15
  br label %7

7:                                                ; preds = %7, %5
  %8 = phi i64 [ 0, %5 ], [ %14, %7 ]
  %9 = phi float [ 0.000000e+00, %5 ], [ %13, %7 ]
  %10 = getelementptr inbounds nuw [4 x i8], ptr %0, i64 %8, !dbg !17
  %11 = load float, ptr %10, align 4, !dbg !17
  %12 = tail call float @llvm.fmuladd.f32(float %11, float %11, float %9), !dbg !18
  %13 = fadd reassoc nsz float %12, 1.000000e+00, !dbg !19
  %14 = add nuw nsw i64 %8, 1, !dbg !20
  %15 = icmp eq i64 %14, %6, !dbg !16
  br i1 %15, label %16, label %7, !dbg !16, !llvm.loop !21

16:
  %17 = call float %1(float %13) #2
  store float %17, ptr %0, align 4
  invoke void @thrower()
          to label %18 unwind label %19

18:
  ret float %17

19:
  %lp = landingpad { ptr, i32 }
          cleanup
  resume { ptr, i32 } %lp

20:
  ret float 0.000000e+00

; uselistorder directives
  uselistorder i64 %8, { 1, 0 }
  uselistorder label %7, { 1, 0 }
}

declare float @llvm.fmuladd.f32(float, float, float) #1
declare void @thrower() #2

attributes #0 = { nounwind "target-features"="+avx,+fma" }
attributes #1 = { memory(none) }
attributes #2 = { nounwind memory(none) }

!1 = !DIFile(filename: "k.c", directory: "C:\\proj")
!2 = !DIFile(filename: "C:\\proj\\inc\\h.h", directory: "C:\\elsewhere")
!8 = distinct !DISubprogram(name: "dot", scope: !1, file: !1, line: 1, scopeLine: 2)
!9 = distinct !DILexicalBlock(scope: !8, file: !1, line: 4, column: 5)
!10 = distinct !DISubprogram(name: "inl", scope: !2, file: !2, line: 30)
!15 = !DILocation(line: 4, column: 23, scope: !8)
!16 = !DILocation(line: 4, column: 5, scope: !9)
!17 = !DILocation(line: 5, column: 14, scope: !9)
!18 = !DILocation(line: 31, column: 7, scope: !10, inlinedAt: !17)
!19 = !DILocation(line: 5, column: 11, scope: !9)
!20 = !DILocation(line: 4, column: 28, scope: !9)
!21 = distinct !{!21, !16, !22, !23}
!22 = !DILocation(line: 5, column: 24, scope: !9)
!23 = !{!"llvm.loop.mustprogress"}
)IR";

bool sameLocation(const IrLocation& location, std::string_view file, int line, int column)
{
    return location.file == file && location.line == line && location.column == column;
}

std::vector<std::string> operandValues(const IrInstruction& instruction)
{
    std::vector<std::string> values;
    for (const IrOperand& operand : instruction.operands)
        values.push_back(operand.value);
    return values;
}
} // namespace

// readIrModule's fields, each checked against irStructure as written.
void optReadsIrStructure()
{
    auto module = readIrModule(irStructure);
    CHECK(module.has_value());
    if (!module || module->functions.size() != 1) {
        CHECK(!module || module->functions.size() == 1);
        return;
    }
    const IrDefinition& dot = module->functions[0];
    CHECK(dot.name == "dot" && dot.parameters.size() == 3);
    CHECK(dot.parameters[0].type == "ptr" && dot.parameters[0].attributes == "noalias noundef" && dot.parameters[0].value == "%0");
    CHECK(dot.parameters[2].type == "i32" && dot.parameters[2].value == "%2");
    CHECK(dot.attributes == "local_unnamed_addr nounwind \"target-features\"=\"+avx,+fma\"");
    CHECK(dot.subprogram == "dot" && sameLocation(dot.location, "C:/proj/k.c", 1, 0));
    std::vector<std::string> labels;
    for (const IrBlock& block : dot.blocks)
        labels.push_back(block.label);
    CHECK((labels == std::vector<std::string>{ "3", "5", "7", "16", "18", "19", "20" }));
    if (labels.size() != 7)
        return;

    const IrInstruction& compare = dot.blocks[0].instructions[0];
    CHECK(compare.result == "%4" && compare.opcode == "icmp" && compare.flags == std::vector<std::string>{ "sgt" });
    CHECK(compare.type == "i32" && operandValues(compare) == (std::vector<std::string>{ "%2", "0" }) && compare.operands[1].type == "i32");
    CHECK(sameLocation(compare.location, "C:/proj/k.c", 4, 23));
    const IrInstruction& branch = dot.blocks[0].instructions[1];
    CHECK(branch.opcode == "br" && branch.type.empty() && operandValues(branch) == std::vector<std::string>{ "%4" });
    CHECK((branch.blocks == std::vector<std::string>{ "5", "20" }));
    const IrInstruction& widen = dot.blocks[1].instructions[0];
    CHECK(widen.opcode == "zext" && widen.type == "i64" && widen.flags == std::vector<std::string>{ "nneg" });
    CHECK(widen.operands.size() == 1 && widen.operands[0].type == "i32" && widen.operands[0].value == "%2");

    const std::vector<IrInstruction>& body = dot.blocks[2].instructions;
    CHECK(body.size() == 9);
    if (body.size() != 9)
        return;
    CHECK(body[0].opcode == "phi" && body[0].type == "i64" && operandValues(body[0]) == (std::vector<std::string>{ "0", "%14" }));
    CHECK((body[0].blocks == std::vector<std::string>{ "5", "7" }));
    CHECK(body[2].opcode == "getelementptr" && body[2].type == "[4 x i8]" && (body[2].flags == std::vector<std::string>{ "inbounds", "nuw" }));
    CHECK(operandValues(body[2]) == (std::vector<std::string>{ "%0", "%8" }) && body[2].operands[1].type == "i64");
    CHECK(body[3].opcode == "load" && body[3].type == "float" && operandValues(body[3]) == std::vector<std::string>{ "%10" });
    CHECK(body[4].opcode == "call" && body[4].callee == "@llvm.fmuladd.f32" && body[4].type == "float");
    CHECK(operandValues(body[4]) == (std::vector<std::string>{ "%11", "%11", "%9" }) && body[4].operands[2].type == "float");
    CHECK(sameLocation(body[4].location, "C:/proj/inc/h.h", 31, 7));
    CHECK(body[5].opcode == "fadd" && (body[5].flags == std::vector<std::string>{ "reassoc", "nsz" }) && body[5].type == "float");
    CHECK(operandValues(body[5]) == (std::vector<std::string>{ "%12", "1.000000e+00" }) && body[5].operands[1].type == "float");
    CHECK(sameLocation(body[5].location, "C:/proj/k.c", 5, 11));
    CHECK(body[8].opcode == "br" && (body[8].blocks == std::vector<std::string>{ "16", "7" }) && body[8].loop == 21);
    auto loop = module->loops.find(21);
    CHECK(loop != module->loops.end() && sameLocation(loop->second.start, "C:/proj/k.c", 4, 5));
    CHECK(loop != module->loops.end() && loop->second.properties == std::vector<std::string>{ "llvm.loop.mustprogress" });

    const std::vector<IrInstruction>& exit = dot.blocks[3].instructions;
    CHECK(exit.size() == 3 && exit[0].callee == "%1" && exit[0].attributes == "nounwind memory(none)");
    CHECK(exit.size() == 3 && exit[1].opcode == "store" && exit[1].type == "float" && operandValues(exit[1]) == (std::vector<std::string>{ "%17", "%0" }));
    const std::vector<std::string> normalAndUnwind{ "18", "19" };
    CHECK(exit.size() == 3 && exit[2].opcode == "invoke" && exit[2].callee == "@thrower" && exit[2].blocks == normalAndUnwind);
    CHECK(module->declarations["thrower"] == "nounwind memory(none)" && module->declarations["llvm.fmuladd.f32"] == "memory(none)");
    // The use-list order directives after block 20's ret are not its instructions.
    CHECK(dot.blocks[6].instructions.size() == 1 && dot.blocks[6].instructions[0].opcode == "ret");

    std::string text = irStructure;
    std::string unterminated = text.substr(0, text.rfind("}\n\ndeclare")) + text.substr(text.rfind("}\n\ndeclare") + 1);
    auto open = readIrModule(unterminated);
    CHECK(!open && open.error().find("unterminated function @dot") != std::string::npos);
    std::string dangling = text;
    dangling.replace(dangling.find("!dbg !19"), 8, "!dbg !99");
    auto missing = readIrModule(dangling);
    CHECK(!missing && missing.error().find("!99") != std::string::npos);
}

// forge opt --loops end to end on C kernels, where the pinned clang's choices matter: bounds from a
// hand-written machine file, counterfactual compiles, the errno and spill patterns, and a profile.
void optAnalysesLoops()
{
    const std::string dir = makeTempDir();
    std::string source = "float dot(const float *x, const float *y, int n)\n"
                         "{\n"
                         "    float s = 0;\n"
                         "    for (int i = 0; i < n; ++i)\n"
                         "        s += x[i] * y[i];\n"
                         "    return s;\n"
                         "}\n"
                         "void rows(float **r, const float *x, int n)\n"
                         "{\n"
                         "    for (int i = 0; i < n; ++i)\n"
                         "        r[0][i] = x[i] * 2.0f;\n"
                         "}\n"
                         "float sqrtf(float);\n"
                         "void roots(float *x, int n)\n"
                         "{\n"
                         "    for (int i = 0; i < n; ++i)\n"
                         "        x[i] = sqrtf(x[i]);\n"
                         "}\n"
                         "double spill(const double *x, const double *y, int n)\n"
                         "{\n";
    // 24 sums of products with gathered operands: more live values than SSE's 16 registers.
    std::string sum = "    return 0";
    for (int k = 0; k < 24; ++k) {
        source += "    double s" + std::to_string(k) + " = 0;\n";
        sum += " + s" + std::to_string(k) + " * " + std::to_string(k + 3);
    }
    source += "    for (int i = 0; i < n; ++i) {\n";
    const int spillLine = static_cast<int>(std::ranges::count(source, '\n'));
    for (int k = 0; k < 24; ++k)
        source += "        s" + std::to_string(k) + " += x[i + " + std::to_string(k) + "] * y[i * " + std::to_string(k + 1) + " % 97];\n";
    source += "    }\n" + sum + ";\n}\n";
    // A sum through a pointer, which reassociation vectorizes behind a runtime check that s and x
    // do not overlap.
    source += "void accumulate(double *s, const double *x, int n)\n{\n    for (int i = 0; i < n; ++i)\n";
    const int accumulateLine = static_cast<int>(std::ranges::count(source, '\n'));
    source += "        *s += x[i];\n}\n";
    // A loop that vectorizes behind a runtime check that x and y do not overlap.
    source += "void saxpy(float a, const float *x, float *y, int n)\n{\n    for (int i = 0; i < n; ++i)\n";
    const int saxpyLine = static_cast<int>(std::ranges::count(source, '\n'));
    source += "        y[i] = a * x[i] + y[i];\n}\n";
    writeFixture(dir + "k.c", source);
    // -fno-strict-aliasing, clang's default for Windows targets, everywhere: with type-based alias
    // analysis (the default elsewhere) a float store cannot change the float* r[0], so rows' copy
    // vectorizes without `__restrict` and `noalias` has nothing to change.
    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(slashes(dir)).key("file").string("k.c").key("arguments").beginArray();
    db.string("clang").string("-c").string("-O2").string("-fmath-errno").string("-fno-strict-aliasing").string("k.c").endArray().endObject().endArray();
    writeFixture(dir + "compile_commands.json", db.text());
    writeFixture(dir + "machine.json", R"({"schema":"forge-machine-1","ops":{"fadd.scalar":{"latency":4.25,"perCycle":2},"fmul.scalar":{"latency":4,"perCycle":2},)"
                                       R"("iadd.scalar":{"latency":1,"perCycle":4}},"issue":{"perCycle":5},)"
                                       R"("caches":[{"level":1,"kind":"data","latencyCycles":5,"readBytesPerCycle":64,"writeBytesPerCycle":32}]})");
    JsonWriter profile;
    profile.beginObject().key("schemaVersion").integer(3).key("functions").beginArray();
    for (auto [name, hits, line] : { std::tuple{ "k.exe!roots", 30, 14 }, std::tuple{ "k.exe!dot", 70, 1 }, std::tuple{ "k.exe!rows", 0, 8 } })
        profile.beginObject().key("name").string(name).key("selfHits").integer(hits).key("sourcePath").string(dir + "k.c").key("sourceLine").integer(line).endObject();
    profile.endArray().endObject();
    writeFixture(dir + "profile.json", profile.text());

    withCurrentDirectory(dir, [&] {
        // A pointer into doc itself: iterating `loops ? loops->arrVal : std::vector<JsonValue>{}`
        // would iterate a copy, and the pointer would dangle once the loop ends.
        auto loopAt = [](const std::optional<JsonValue>& doc, int line) -> const JsonValue* {
            const JsonValue* loops = doc ? doc->get("loops") : nullptr;
            if (loops != nullptr)
                for (const JsonValue& loop : loops->arrVal)
                    if (loop.get("line") && loop.get("line")->intOr() == line)
                        return &loop;
            return nullptr;
        };
        auto patterns = [](const JsonValue* loop) {
            std::vector<std::string> names;
            if (const JsonValue* findings = loop != nullptr ? loop->get("findings") : nullptr)
                for (const JsonValue& finding : findings->arrVal)
                    names.emplace_back(finding.get("pattern") ? finding.get("pattern")->strOr() : "");
            return names;
        };
        // The dot product: unrolled four times, one fmuladd chain through the addend: 4 x 4.25 = 17
        // cycles per 4 elements; ceil(4.25 x 2) = 9 accumulators would keep fadd busy, it has 1.
        // Its machine loop, from the back end's assembly: 4 loads of x, 4 multiplies by y in
        // memory, 4 adds, the index's add, and the compare fused with its jump: 14 issue slots.
        auto run = runForge({ "opt", "k.c", "--machine", "machine.json" });
        auto doc = parseJson(run.out);
        CHECK(run.code == 0);
        const JsonValue* dot = loopAt(doc, 4);
        const JsonValue* versions = dot != nullptr ? dot->get("versions") : nullptr;
        const JsonValue* main = nullptr;
        if (versions != nullptr)
            for (const JsonValue& version : versions->arrVal)
                if (version.get("elementsPerIteration") && version.get("elementsPerIteration")->intOr() == 4)
                    main = &version;
        const JsonValue* bounds = main != nullptr ? main->get("bounds") : nullptr;
        CHECK(main && main->get("qualifiedName") && main->get("qualifiedName")->strOr() == "dot");
        CHECK(bounds && bounds->get("recurrence")->numVal == 17 && bounds->get("binds")->strOr() == "recurrence" && bounds->get("cyclesPerElement")->numVal == 4.25);
        const JsonValue* issue = bounds != nullptr ? bounds->get("uses")->get("issue") : nullptr;
        CHECK(issue && issue->numVal == 14 && !bounds->get("slotsUnknown"));
        const JsonValue* accumulators = bounds != nullptr ? bounds->get("accumulators") : nullptr;
        CHECK(accumulators && accumulators->get("class")->strOr() == "fadd.scalar" && accumulators->get("needed")->intOr() == 9 && accumulators->get("chosen")->intOr() == 1);
        CHECK(patterns(dot).empty());
        // --text lists the main version, 4 elements per iteration, before the remainder, and gives
        // its prediction per element too.
        auto text = runForge({ "opt", "k.c", "--machine", "machine.json", "--text" });
        CHECK(text.out.contains("k.c:4:5: loop, 2 versions\n  dot: depth 1, vector width 1, 4 elements per iteration") &&
              text.out.contains("predicts 17.00 cycles per iteration, 4.25 per element"));
        CHECK(patterns(loopAt(doc, 16)) == std::vector<std::string>{ "errnoCall" });
        CHECK(patterns(loopAt(doc, spillLine)) == std::vector<std::string>{ "spills" });

        // Counterfactuals: reassociation vectorizes the sum, a trip count that is a multiple of the
        // unrolled 4 leaves no remainder loop, and `__restrict` vectorizes the copy through r[0].
        auto whatIf = [&](std::string_view where, int line, int baseWidth, bool machine = false) -> std::optional<JsonValue> {
            std::vector<std::string_view> arguments{ "opt", "--what-if", where };
            if (machine)
                arguments.insert(arguments.end(), { "--machine", "machine.json" });
            auto result = runForge(arguments);
            CHECK(result.code == 0);
            auto parsed = parseJson(result.out);
            const JsonValue* loop = loopAt(parsed, line);
            const JsonValue* found = loop != nullptr ? loop->get("whatIf") : nullptr;
            CHECK(found && found->get("base") && found->get("base")->get("vectorWidth")->intOr() == baseWidth);
            return found != nullptr ? std::optional<JsonValue>(*found) : std::nullopt;
        };
        auto changed = [](const std::optional<JsonValue>& found, std::string_view name) -> const JsonValue* {
            if (const JsonValue* list = found ? found->get("changed") : nullptr)
                for (const JsonValue& entry : list->arrVal)
                    if (entry.get("name") && entry.get("name")->strOr() == name)
                        return &entry;
            return nullptr;
        };
        auto sum = whatIf("k.c:4", 4, 1);
        const JsonValue* reassociate = changed(sum, "reassociate");
        CHECK(reassociate && reassociate->get("vectorWidth")->intOr() == 4 && reassociate->get("changesResults")->boolVal);
        const JsonValue* multiple = changed(sum, "tripMultiple");
        CHECK(sum && sum->get("base")->get("versions")->intOr() == 2 && multiple && multiple->get("versions")->intOr() == 1);
        // The sum as compiled copies its body 4 times per iteration on its 1 chain (`chosen`
        // above): copies are `unrolled`, chains are accumulators, and the two counts differ here.
        const JsonValue* unrolled = sum ? sum->get("base")->get("unrolled") : nullptr;
        CHECK(unrolled && unrolled->intOr() == 4);
        auto copy = whatIf("k.c:10", 10, 1);
        const JsonValue* noalias = changed(copy, "noalias");
        CHECK(noalias && noalias->get("vectorWidth")->intOr() == 4 && !noalias->get("changesResults")->boolVal);
        // Under -fmath-errno `sqrtf` may set errno, so it stays a scalar call. --loops gives the
        // fix -fno-math-errno, and --what-if tries that fix, which lets the square roots run 4 to a
        // vector; it does not offer `[[gnu::const]]` on `sqrtf`, whose promise (no memory written)
        // is false while `sqrtf` writes errno.
        auto roots = whatIf("k.c:16", 16, 1, true);
        const JsonValue* noMathErrno = changed(roots, "noMathErrno");
        CHECK(noMathErrno && noMathErrno->get("vectorWidth")->intOr() == 4 && !noMathErrno->get("changesResults")->boolVal);
        const JsonValue* errnoFindings = loopAt(doc, 16) != nullptr ? loopAt(doc, 16)->get("findings") : nullptr;
        CHECK(noMathErrno && errnoFindings && errnoFindings->arrVal.size() == 1 &&
              errnoFindings->arrVal[0].get("fix")->strOr().starts_with(noMathErrno->get("spelling")->strOr()));
        const JsonValue* rootsNotTried = roots ? roots->get("notTried") : nullptr;
        CHECK(roots && !changed(roots, "const") && rootsNotTried && std::ranges::any_of(rootsNotTried->arrVal, [](const JsonValue& entry) {
                  return entry.get("name")->strOr() == "const";
              }));
        // With --machine the base has the cycles per element --loops predicts for its main version,
        // each variant that changes the shape has its own, and the cheapest comes first: the
        // widened roots before tripMultiple, which only drops the remainder and is tried first.
        const JsonValue* rootsMain = nullptr;
        if (const JsonValue* rootsVersions = loopAt(doc, 16) != nullptr ? loopAt(doc, 16)->get("versions") : nullptr)
            for (const JsonValue& version : rootsVersions->arrVal)
                if (rootsMain == nullptr || version.get("elementsPerIteration")->intOr() > rootsMain->get("elementsPerIteration")->intOr())
                    rootsMain = &version;
        const JsonValue* baseCycles = roots ? roots->get("base")->get("cyclesPerElement") : nullptr;
        CHECK(rootsMain && baseCycles && baseCycles->numVal == rootsMain->get("bounds")->get("cyclesPerElement")->numVal);
        std::vector<std::pair<double, std::string>> costs;
        if (const JsonValue* list = roots ? roots->get("changed") : nullptr)
            for (const JsonValue& entry : list->arrVal)
                costs.emplace_back(entry.get("cyclesPerElement") ? entry.get("cyclesPerElement")->numVal : -1, entry.get("name")->strOr());
        auto rank = [&](std::string_view name) { return std::ranges::find(costs, name, &std::pair<double, std::string>::second) - costs.begin(); };
        CHECK(std::ranges::none_of(costs, [](const std::pair<double, std::string>& cost) { return cost.first < 0; }) &&
              std::ranges::is_sorted(costs, {}, &std::pair<double, std::string>::first) && rank("noMathErrno") < rank("tripMultiple") &&
              rank("tripMultiple") < std::ssize(costs));
        // Reassociated, the sum through a pointer runs 2 to a vector. That vector body keeps no
        // location in its `!llvm.loop`, and its preheader's branch is at the `x[i]` on the line
        // after the `for`; its test is at the `for`, so it is still a version of this loop.
        auto through = whatIf("k.c:" + std::to_string(accumulateLine), accumulateLine, 1, true);
        const JsonValue* reordered = changed(through, "reassociate");
        CHECK(reordered && reordered->get("vectorWidth")->intOr() == 2);
        // Promises that help only together: alignment does nothing for the scalar sum, but once
        // reassociation vectorizes it the vector adds read x in place, 2 instructions fewer per
        // iteration. The compile with every promise beats each alone where issue slots bind (this
        // machine file leaves vector adds unmeasured), and comes first.
        const JsonValue* throughChanged = through ? through->get("changed") : nullptr;
        const JsonValue* every = throughChanged && !throughChanged->arrVal.empty() ? &throughChanged->arrVal[0] : nullptr;
        CHECK(every && reordered && every->get("name")->strOr().find("reassociate") != std::string::npos &&
              every->get("name")->strOr().find("aligned") != std::string::npos && every->get("vectorWidth")->intOr() == 2 &&
              every->get("changesResults")->boolVal && every->get("cyclesPerElement")->numVal < reordered->get("cyclesPerElement")->numVal);
        // Without --machine the ranking counts the optimized IR's instructions per element, and the
        // dot product's vector body has as many with every promise as with reassociation alone
        // (alignment changes how its loads are aligned, not how many there are): not listed.
        const JsonValue* sumChanged = sum ? sum->get("changed") : nullptr;
        CHECK(sumChanged && std::ranges::none_of(sumChanged->arrVal, [](const JsonValue& entry) { return entry.get("name")->strOr().contains('+'); }));
        // `__restrict` takes saxpy's runtime check away: the loop keeps its shape and its function
        // loses instructions, so noalias changes the code, where reassociation, with no sum across
        // iterations to reorder, leaves it the same.
        auto saxpy = whatIf("k.c:" + std::to_string(saxpyLine), saxpyLine, 4);
        const JsonValue* unchecked = changed(saxpy, "noalias");
        const JsonValue* saxpyBase = saxpy ? saxpy->get("base") : nullptr;
        CHECK(unchecked && saxpyBase && unchecked->get("versions")->intOr() == saxpyBase->get("versions")->intOr() &&
              unchecked->get("vectorWidth")->intOr() == saxpyBase->get("vectorWidth")->intOr() &&
              unchecked->get("unrolled")->intOr() == saxpyBase->get("unrolled")->intOr() &&
              unchecked->get("instructionsPerElement")->numVal == saxpyBase->get("instructionsPerElement")->numVal &&
              unchecked->get("machineInstructions")->intOr() < saxpyBase->get("machineInstructions")->intOr());
        const JsonValue* sameCode = saxpy ? saxpy->get("sameCode") : nullptr;
        CHECK(sameCode && std::ranges::any_of(sameCode->arrVal, [](const JsonValue& name) { return name.strOr() == "reassociate"; }));
        auto missing = runForge({ "opt", "--what-if", "k.c:3" });
        CHECK(missing.code == 2 && missing.err.find("no loop") != std::string::npos);

        // A profile keeps the loops of functions with samples, the most sampled first, and the
        // remarks of those functions: rows' copy that aliasing keeps scalar and spill's spills are
        // missed remarks of functions without samples, so at least 2 are left out.
        auto ranked = runForge({ "opt", "k.c", "--profile", "profile.json" });
        auto rankedDoc = parseJson(ranked.out);
        const JsonValue* loops = rankedDoc ? rankedDoc->get("loops") : nullptr;
        CHECK(ranked.code == 0 && loops && loops->arrVal.size() == 2);
        CHECK(loops && loops->arrVal.size() == 2 && loops->arrVal[0].get("line")->intOr() == 4 && loops->arrVal[0].get("samples")->intOr() == 70 &&
              loops->arrVal[1].get("line")->intOr() == 16);
        const JsonValue* listed = rankedDoc ? rankedDoc->get("remarks") : nullptr;
        const JsonValue* leftOut = rankedDoc && rankedDoc->get("summary") ? rankedDoc->get("summary")->get("leftOut") : nullptr;
        CHECK(listed && !listed->arrVal.empty() && std::ranges::all_of(listed->arrVal, [](const JsonValue& remark) {
                  return remark.get("function") && (remark.get("function")->strOr() == "dot" || remark.get("function")->strOr() == "roots");
              }));
        CHECK(leftOut && leftOut->intOr() >= 2);
    });
    removeAll(dir);
}

// forge opt --loops hands the optimizer's IR to the back end as text, which keeps the order of each
// value's uses only when the optimizer writes it out, and the back end's choices depend on that
// order: without it the back end of this matrix product gave 78 machine instructions to a whole
// compile's 77. So the staged back end's count for the function (asm-printer's InstructionCount
// remark) must equal the whole compile's (forge opt without --loops).
void optStagesMatchWholeCompile()
{
    const std::string dir = makeTempDir();
    writeFixture(dir + "m.c", "void matmulIjk(int n, const float *a, const float *b, float *c)\n"
                              "{\n"
                              "    for (int i = 0; i < n; i++)\n"
                              "        for (int j = 0; j < n; j++) {\n"
                              "            float s = 0.0f;\n"
                              "            for (int k = 0; k < n; k++)\n"
                              "                s += a[i * n + k] * b[k * n + j];\n"
                              "            c[i * n + j] = s;\n"
                              "        }\n"
                              "}\n");
    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(slashes(dir)).key("file").string("m.c").key("arguments").beginArray();
    db.string("clang").string("-c").string("-O2").string("m.c").endArray().endObject().endArray();
    writeFixture(dir + "compile_commands.json", db.text());
    withCurrentDirectory(dir, [&] {
        auto counts = [](std::vector<std::string_view> args) {
            Result run = runForge(std::move(args));
            CHECK(run.code == 0);
            std::vector<std::string> found;
            auto doc = parseJson(run.out);
            if (const JsonValue* remarks = doc ? doc->get("remarks") : nullptr)
                for (const JsonValue& remark : remarks->arrVal)
                    if (remark.get("name") && remark.get("name")->strOr() == "InstructionCount")
                        found.push_back(std::string(remark.get("function")->strOr()) + ": " + std::string(remark.get("reason")->strOr()));
            return found;
        };
        const std::vector<std::string> whole = counts({ "opt", "m.c", "--all-remarks", "--pass", "asm-printer" });
        CHECK(whole.size() == 1 && whole == counts({ "opt", "m.c", "--loops", "--all-remarks", "--pass", "asm-printer" }));
    });
    removeAll(dir);
}
