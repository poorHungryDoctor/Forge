// Tests of claims.cpp, run by tests.cpp.
#include "tests.h"

// --- forge claims ---

void claimsRecognizesConnectivesAndTheirDirections()
{
    struct Case {
        std::string_view text;
        std::string_view pattern;
        std::string_view antecedent;
        std::string_view consequent;
        bool negated;
        std::size_t directions;
    };
    const Case cases[] = {
        { "If P, Q.", "if", "P", "Q", false, 1 },
        { "If P, then Q.", "if", "P", "Q", false, 1 },
        { "Q if P.", "if", "P", "Q", false, 1 },
        { "Q, if P.", "if", "P", "Q", false, 1 },
        { "Q only if P.", "only if", "Q", "P", false, 1 },
        { "Q if and only if P.", "if and only if", "P", "Q", false, 2 },
        { "If and only if P, Q.", "if and only if", "P", "Q", false, 2 },
        { "Q unless P.", "unless", "P", "Q", true, 1 },
        { "Unless P, Q.", "unless", "P", "Q", true, 1 },
        { "IF P, Q.", "if", "P", "Q", false, 1 },
    };
    for (const Case& c : cases) {
        auto found = inspectClaims(c.text);
        CHECK(found.size() == 1);
        if (found.size() != 1)
            continue;
        CHECK(found[0].status == ClaimStatus::recognized);
        CHECK(found[0].pattern == c.pattern);
        CHECK(found[0].implications.size() == c.directions);
        if (found[0].implications.empty())
            continue;
        const auto& implication = found[0].implications[0];
        CHECK(implication.antecedent.text == c.antecedent);
        CHECK(implication.antecedent.negated == c.negated);
        CHECK(implication.consequent.text == c.consequent);
        CHECK(!implication.consequent.negated);
        if (found[0].implications.size() == 2) {
            CHECK(found[0].implications[1].antecedent.text == implication.consequent.text);
            CHECK(found[0].implications[1].consequent.text == implication.antecedent.text);
        }
    }
}

void claimsHandlesExplicitNegationWithoutInventingItsScope()
{
    struct Case {
        std::string_view sentence;
        std::string_view positive;
    };
    const Case cases[] = {
        { "The function does not modify the buffer unless validation succeeds.", "The function does modify the buffer" },
        { "The buffer isn't empty if validation succeeds.", "The buffer is empty" },
        { "The buffer cannot change if validation succeeds.", "The buffer can change" },
        { "The buffer can't change if validation succeeds.", "The buffer can change" },
        { "The buffer won't change if validation succeeds.", "The buffer will change" },
        { "The buffer hasn't changed if validation succeeds.", "The buffer has changed" },
    };
    for (const Case& c : cases) {
        auto found = inspectClaims(c.sentence);
        CHECK(found.size() == 1 && found[0].status == ClaimStatus::recognized);
        if (found.size() != 1 || found[0].implications.empty())
            continue;
        CHECK(found[0].implications[0].consequent.text == c.positive);
        CHECK(found[0].implications[0].consequent.negated);
    }
    auto negativeCondition = inspectClaims("If the buffer is not empty, the operation does not fail.");
    CHECK(negativeCondition.size() == 1 && negativeCondition[0].status == ClaimStatus::recognized);
    if (negativeCondition.size() == 1 && !negativeCondition[0].implications.empty()) {
        CHECK(negativeCondition[0].implications[0].antecedent.negated);
        CHECK(negativeCondition[0].implications[0].consequent.negated);
    }
}

void claimsImplicationsMatchTruthTables()
{
    for (std::string_view connective : { "if", "only if", "if and only if", "unless" })
        for (bool negativeP : { false, true })
            for (bool negativeQ : { false, true }) {
                std::string p = negativeP ? "P is not valid" : "P is valid";
                std::string q = negativeQ ? "Q is not valid" : "Q is valid";
                auto found = inspectClaims(q + " " + std::string(connective) + " " + p + ".");
                CHECK(found.size() == 1 && found[0].status == ClaimStatus::recognized);
                if (found.size() != 1 || found[0].implications.empty())
                    continue;
                for (bool pValue : { false, true })
                    for (bool qValue : { false, true }) {
                        auto value = [&](const ClaimProposition& proposition) {
                            bool base = proposition.text == "P is valid" ? pValue : qValue;
                            return base != proposition.negated;
                        };
                        bool actual = true;
                        for (const auto& implication : found[0].implications) {
                            bool a = value(implication.antecedent);
                            bool b = value(implication.consequent);
                            bool forward = !a || b;
                            bool contrapositive = b || !a;
                            CHECK(forward == contrapositive);
                            actual = actual && forward;
                        }
                        bool pClause = pValue != negativeP;
                        bool qClause = qValue != negativeQ;
                        bool expected = connective == "if" ? !pClause || qClause : connective == "only if" ? !qClause || pClause
                                                                               : connective == "unless"    ? pClause || qClause
                                                                                                           : pClause == qClause;
                        CHECK(actual == expected);
                    }
            }
}

void claimsReportsUnsupportedAndAmbiguousRatherThanGuessing()
{
    for (std::string_view text : {
             "If P Q.",
             "Q if P unless R.",
             "If P, Q if R.",
             "All entries are valid if P.",
             "Q if P and R.",
             "Q if P or R.",
             "Q if the buffer that is not empty returns.",
             "Q if P, R.",
             "If P, Q, R.",
             "Q if the buffer is not not empty.",
             "Q if the buffer never changes.",
             "Q if not empty.",
             "Q if the buffer must not change.",
             "Q if the buffer mustn't change.",
             "Q if the buffer isn't.",
             "Q if the buffer does not.",
             "Q if P then R.",
             "Q even if P.",
             "Q as if P.",
             "Q if P but R.",
             "Q if P else R.",
         }) {
        auto found = inspectClaims(text);
        CHECK(found.size() == 1);
        if (found.size() == 1) {
            CHECK(found[0].status == ClaimStatus::ambiguous);
            CHECK(!found[0].reason.empty() && found[0].implications.empty());
        }
    }
    for (std::string_view text : { "A plain sentence.", "Q if.", "If , Q.", "Only if P, Q.",
                                   "Q if (P).", "Q if P?", "Q if `P`.", "Q if \"P\".", "Q if 'the buffer is not empty'.",
                                   "Q if x == 0.", "Q if ...", "Q if P\x1A.", "Q if \xC3\xA9." }) {
        auto found = inspectClaims(text);
        CHECK(found.size() == 1);
        if (found.size() == 1) {
            CHECK(found[0].status == ClaimStatus::unsupported);
            CHECK(!found[0].reason.empty() && found[0].implications.empty());
        }
    }
    CHECK(inspectClaims("").empty());
    CHECK(inspectClaims(" \n\t ").empty());
}

void claimsPreservesSentenceAndCommentLocations()
{
    auto plain = inspectClaims("  If P,\n Q.\n\nQ only if P.\nOrdinary text");
    CHECK(plain.size() == 3);
    if (plain.size() == 3) {
        CHECK(plain[0].sentence == "If P, Q." && plain[0].line == 1 && plain[0].column == 3);
        CHECK(plain[1].line == 4 && plain[1].column == 1);
        CHECK(plain[2].status == ClaimStatus::unsupported && plain[2].line == 5);
    }
    std::string source = "const char* s = \"If P, Q.\";\n"
                         "const char* r = R\"(Q unless P.)\";\n"
                         "// If P,\n"
                         "// Q.\n"
                         "int value; // Q only if P.\n"
                         "/**\n"
                         " * Unless P,\n"
                         " * Q.\n"
                         " */\n"
                         "// If P,\n"
                         "int unrelated;\n"
                         "// Q.\n";
    auto comments = inspectCommentClaims(source);
    CHECK(comments.has_value());
    if (!comments)
        return;
    CHECK(comments->size() == 5);
    if (comments->size() == 5) {
        CHECK((*comments)[0].sentence == "If P, Q." && (*comments)[0].line == 3 && (*comments)[0].column == 4);
        CHECK((*comments)[1].sentence == "Q only if P." && (*comments)[1].line == 5 && (*comments)[1].column == 15);
        CHECK((*comments)[2].sentence == "Unless P, Q." && (*comments)[2].line == 7 && (*comments)[2].column == 4);
        CHECK((*comments)[3].status != ClaimStatus::recognized);
        CHECK((*comments)[4].status == ClaimStatus::unsupported && (*comments)[4].line == 12);
    }
    auto unicode = inspectCommentClaims("int \xC3\xA9; /* Q if P. */");
    CHECK(unicode && unicode->size() == 1 && (*unicode)[0].column == 11);
    auto unicodeSentence = inspectCommentClaims("/* \xC3\xA9. If P, Q. */");
    CHECK(unicodeSentence && unicodeSentence->size() == 2 && (*unicodeSentence)[1].column == 7);
    auto badComment = inspectCommentClaims("/* If P, Q.");
    CHECK(!badComment && badComment.error().find("unterminated") != std::string::npos);
}

void claimsCliReportsAnalysisAndInputErrors()
{
    Result text = runForge({ "claims", "--text", "Q only if P." });
    CHECK(text.code == 0);
    CHECK(text.out == "<text>:1:1: recognized: Q only if P.\n"
                      "  pattern: only if (conditional reading; clauses are opaque)\n"
                      "  implication: [Q] => [P]\n"
                      "  contrapositive: NOT [P] => NOT [Q]\n"
                      "  converse not implied by this conditional alone: [P] => [Q]\n"
                      "  inverse not implied by this conditional alone: NOT [Q] => NOT [P]\n");
    CHECK(text.err == "forge claims: 1 recognized, 0 ambiguous, 0 unsupported, 0 errors\n");
    Result unless = runForge({ "claims", "--text", "The function does not modify the buffer unless validation succeeds." });
    CHECK(unless.code == 0);
    CHECK(unless.out.find("implication: NOT [validation succeeds] => NOT [The function does modify the buffer]") != std::string::npos);
    Result iff = runForge({ "claims", "--text", "Q if and only if P." });
    CHECK(iff.code == 0 && iff.out.find("converse not implied") == std::string::npos);
    CHECK(iff.out.find("implication: [Q] => [P]") != std::string::npos);
    Result identical = runForge({ "claims", "--text", "Q if Q." });
    CHECK(identical.code == 0 && identical.out.find("converse not implied") == std::string::npos);
    CHECK(identical.out.find("identical propositions:") != std::string::npos);
    Result uncertain = runForge({ "claims", "--text", "If P Q.\n\nOrdinary text." });
    CHECK(uncertain.code == 0 && uncertain.out.find("ambiguous:") != std::string::npos);
    CHECK(uncertain.out.find("unsupported:") != std::string::npos);
    Result help = runForge({ "claims", "--help" });
    CHECK(help.code == 0 && help.err.empty() && help.out.find("--stdin") != std::string::npos);
    Result literalHelp = runForge({ "claims", "--text", "--help" });
    CHECK(literalHelp.code == 0 && literalHelp.out.find("unsupported: --help") != std::string::npos);
    for (const auto& args : std::vector<std::vector<std::string_view>>{
             { "claims" },
             { "claims", "--text" },
             { "claims", "--stdin", "x.cpp" },
             { "claims", "--text", "Q if P", "x.cpp" },
             { "claims", "notes.txt" },
             { "claims", "--unknown" },
             { "claims", "x.cpp", "--stdin" },
         }) {
        Result invalid = runForge(args);
        CHECK(invalid.code == 1 && invalid.out.empty() && !invalid.err.empty());
    }
    Result badEncoding = runForge({ "claims", "--text", "\xFF" });
    CHECK(badEncoding.code == 1 && badEncoding.out.empty() && badEncoding.err.find("UTF-8") != std::string::npos);
    std::string dir = makeTempDir();
    std::string path = dir + "claims.cpp";
    std::string original = "\xEF\xBB\xBF// If P,\r\n// Q.\r\n";
    writeFixture(path, original);
    Result file = runForge({ "claims", path });
    CHECK(file.code == 0 && file.out.find(path + ":1:4: recognized: If P, Q.") != std::string::npos);
    CHECK(readFile(path) == original);
    Result missing = runForge({ "claims", dir + "missing.cpp", path });
    CHECK(missing.code == 1 && missing.out == file.out && missing.err.find("1 errors") != std::string::npos);
    writeFixture(path, "/* If P, Q.");
    Result malformed = runForge({ "claims", path });
    CHECK(malformed.code == 1 && malformed.err.find("unterminated") != std::string::npos);
    removeAll(dir);
}

void claimsCliReadsActualStdin()
{
    std::string program = testExecutablePath();
    program.erase(program.find_last_of("/\\") + 1);
#ifdef _WIN32
    program += "forge.exe";
#else
    program += "forge";
#endif
    const std::vector<std::string> arguments{ "claims", "--stdin" };
    for (std::string_view input : { "Q only if P.\r\n", "", "\xFF", "Q if P.\x1A\n" }) {
        auto child = runProcess(program, arguments, input);
        CHECK(child.has_value());
        if (!child)
            continue;
        auto expected = runForge({ "claims", "--text", input });
        CHECK(child->exitCode == expected.code);
        auto canonical = [](std::string text) {
            for (auto pos = text.find("<stdin>"); pos != std::string::npos; pos = text.find("<stdin>"))
                text.replace(pos, 7, "<text>");
            return text;
        };
        CHECK(canonical(child->out) == expected.out);
        CHECK(canonical(child->err) == expected.err);
    }
}

void grammarStubExposesStructureAndAgreement()
{
    for (std::string_view text : { "The list of entries are empty.", "The lists of entries is empty.",
                                   "The buffer were not valid.", "These children was ready." }) {
        GrammarAnalysis analysis = inspectGrammarSentence(text);
        CHECK(analysis.status == ClaimStatus::recognized && analysis.parse.has_value());
        CHECK(analysis.reason.empty());
        CHECK(analysis.diagnostics.size() == 1);
        if (analysis.parse && analysis.diagnostics.size() == 1) {
            CHECK(analysis.parse->subject.number != analysis.parse->verbNumber);
            CHECK(analysis.diagnostics[0].rule == "subject-verb-number");
            CHECK(analysis.diagnostics[0].message.find("Possible") != std::string::npos);
        }
    }
    GrammarAnalysis list = inspectGrammarSentence("The list of entries are empty.");
    CHECK(list.parse && list.parse->subject.text == "list" && list.parse->subject.number == GrammarNumber::singular);
    CHECK(list.parse && list.parse->ofObject && list.parse->ofObject->text == "entries" &&
          list.parse->ofObject->number == GrammarNumber::plural);
    CHECK(list.parse && list.parse->finiteVerb == "are" && list.parse->predicate == "empty" && !list.parse->negated);
    for (std::string_view text : { "The list of entries is empty.", "The lists of the entry are not empty.",
                                   "This buffer is valid.", "That buffer was full.", "Those buffers were unchanged.",
                                   "Children are safe.", "The indices are ready.", "THE BUFFER IS NOT EMPTY.",
                                   " \tThe\nbuffer is empty. \n" }) {
        GrammarAnalysis analysis = inspectGrammarSentence(text);
        CHECK(analysis.status == ClaimStatus::recognized && analysis.parse.has_value());
        CHECK(analysis.diagnostics.empty());
    }
    GrammarAnalysis negative = inspectGrammarSentence("The buffer is not empty.");
    CHECK(negative.parse && negative.parse->negated && negative.parse->predicate == "empty");
    for (bool plural : { false, true })
        for (std::string_view verb : { "is", "are", "was", "were" })
            for (bool negated : { false, true }) {
                std::string text = plural ? "The lists of the entry " : "The list of entries ";
                text += verb;
                text += negated ? " not empty." : " empty.";
                GrammarAnalysis analysis = inspectGrammarSentence(text);
                bool pluralVerb = verb == "are" || verb == "were";
                CHECK(analysis.status == ClaimStatus::recognized && analysis.parse.has_value());
                CHECK(analysis.diagnostics.size() == (plural != pluralVerb ? 1u : 0u));
                CHECK(analysis.parse && analysis.parse->negated == negated);
            }
}

void grammarStubDoesNotGuessUnsupportedGrammar()
{
    for (std::string_view text : { "The data is valid.", "The fish are ready.", "These buffer is empty.",
                                   "The buffers and entries are empty.", "The buffer is empty if the list is valid.",
                                   "The buffer that is empty is valid.", "The list of entries of items is empty.",
                                   "The buffer is not not empty.", "Every buffer is empty.",
                                   "The buffer of entries is valid.", "The buffer is never empty." }) {
        GrammarAnalysis analysis = inspectGrammarSentence(text);
        CHECK(analysis.status == ClaimStatus::ambiguous);
        CHECK(!analysis.parse && analysis.diagnostics.empty() && !analysis.reason.empty());
    }
    for (std::string_view text : { "", "The widget is empty.", "The glass is empty.", "Buffer is empty.",
                                   "The buffer contains entries.", "The buffer is", "The buffer is not",
                                   "The buffer is very empty.", "The buffer is frobnicated.", "The buffer.",
                                   "The", "The list of", "The buffer isn't empty.", "Is the buffer empty?",
                                   "The buffer is empty!", "The buffer is empty. The list is valid.",
                                   "The \xC3\xA9 is empty.", "The buffer is `empty`.", "The buffer is empty\x1A." }) {
        GrammarAnalysis analysis = inspectGrammarSentence(text);
        CHECK(analysis.status == ClaimStatus::unsupported);
        CHECK(!analysis.parse && analysis.diagnostics.empty() && !analysis.reason.empty());
    }
}

void grammarStubCliReusesClaimInputsAndLocations()
{
    Result mismatch = runForge({ "claims", "--grammar", "--text", "The list of entries are empty." });
    CHECK(mismatch.code == 0);
    CHECK(mismatch.out == "<text>:1:1: grammar recognized: The list of entries are empty.\n"
                          "  subject head: list (singular)\n"
                          "  of-phrase head: entries (plural; not the subject)\n"
                          "  finite verb: are (plural)\n"
                          "  predicate adjective: empty\n"
                          "  negation: none\n"
                          "  finding [subject-verb-number]: Possible subject-verb disagreement: subject head 'list' is singular, but 'are' is plural.\n");
    CHECK(mismatch.err == "forge claims: 1 recognized, 0 ambiguous, 0 unsupported, 0 errors\n");
    Result clean = runForge({ "claims", "--grammar", "--text", "The buffer is not empty." });
    CHECK(clean.code == 0 && clean.out.find("negation: not (predicate scope)") != std::string::npos);
    CHECK(clean.out.find("no subject-verb number mismatch") != std::string::npos);
    Result mixed = runForge({ "claims", "--grammar", "--text",
                              "The buffer is empty.\nThe data is valid.\nThe widget is ready." });
    CHECK(mixed.code == 0 && mixed.err == "forge claims: 1 recognized, 1 ambiguous, 1 unsupported, 0 errors\n");
    CHECK(mixed.out.find("<text>:2:1: grammar ambiguous:") != std::string::npos);
    CHECK(mixed.out.find("<text>:3:1: grammar unsupported:") != std::string::npos);
    Result defaultMode = runForge({ "claims", "--text", "The buffer is empty." });
    CHECK(defaultMode.code == 0 && defaultMode.out.find("grammar recognized") == std::string::npos);
    CHECK(defaultMode.out.find("unsupported:") != std::string::npos);
    Result help = runForge({ "claims", "--grammar", "--help" });
    CHECK(help.code == 0 && help.err.empty() && help.out.find("--grammar") != std::string::npos);
    for (const auto& args : std::vector<std::vector<std::string_view>>{
             { "claims", "--grammar" },
             { "claims", "--grammar", "--text" },
             { "claims", "--grammar", "--stdin", "x.cpp" },
             { "claims", "--grammar", "--grammar" },
             { "claims", "--grammar", "notes.txt" },
         }) {
        Result invalid = runForge(args);
        CHECK(invalid.code == 1 && invalid.out.empty() && !invalid.err.empty());
    }
    std::string dir = makeTempDir();
    std::string path = dir + "grammar.cpp";
    std::string original = "\xEF\xBB\xBF"
                           "int value; // The list of entries\r\n"
                           "// are empty.\r\nconst char* text = \"The buffer are empty.\";\r\n";
    writeFixture(path, original);
    Result file = runForge({ "claims", "--grammar", path });
    CHECK(file.code == 0 && file.out.find(path + ":1:15: grammar recognized: The list of entries are empty.") != std::string::npos);
    CHECK(file.err == "forge claims: 1 recognized, 0 ambiguous, 0 unsupported, 0 errors\n");
    CHECK(readFile(path) == original);
    removeAll(dir);
    std::string program = testExecutablePath();
    program.erase(program.find_last_of("/\\") + 1);
#ifdef _WIN32
    program += "forge.exe";
#else
    program += "forge";
#endif
    const std::vector<std::string> arguments{ "claims", "--grammar", "--stdin" };
    auto child = runProcess(program, arguments, "The list of entries are empty.\r\n");
    CHECK(child.has_value());
    if (child) {
        CHECK(child->exitCode == 0 && child->err == mismatch.err);
        std::string expected = mismatch.out;
        expected.replace(0, 6, "<stdin>");
        CHECK(child->out == expected);
    }
}

int runClaimsTests()
{
    int before = checks;
    claimsRecognizesConnectivesAndTheirDirections();
    claimsHandlesExplicitNegationWithoutInventingItsScope();
    claimsImplicationsMatchTruthTables();
    claimsReportsUnsupportedAndAmbiguousRatherThanGuessing();
    claimsPreservesSentenceAndCommentLocations();
    claimsCliReportsAnalysisAndInputErrors();
    claimsCliReadsActualStdin();
    grammarStubExposesStructureAndAgreement();
    grammarStubDoesNotGuessUnsupportedGrammar();
    grammarStubCliReusesClaimInputsAndLocations();
    std::fprintf(stderr, "claims: %d checks, %d total failures\n", checks - before, failures);
    return failures ? 1 : 0;
}
