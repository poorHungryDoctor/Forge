#include "forge.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <system_error>

namespace
{
bool space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string normalized(std::string_view text)
{
    std::string result;
    for (char c : text)
    {
        if (space(c))
        {
            if (!result.empty() && result.back() != ' ')
                result += ' ';
        }
        else
            result += c;
    }
    if (!result.empty() && result.back() == ' ')
        result.pop_back();
    return result;
}

struct Token
{
    std::string word;
    std::size_t begin;
    std::size_t end;
};

std::vector<Token> tokens(std::string_view text)
{
    std::vector<Token> result;
    for (std::size_t i = 0; i < text.size();)
    {
        if (space(text[i]) || text[i] == ',')
        {
            ++i;
            continue;
        }
        std::size_t begin = i;
        while (i < text.size() && !space(text[i]) && text[i] != ',')
            ++i;
        result.push_back({lowered(text.substr(begin, i - begin)), begin, i});
    }
    return result;
}

template <std::size_t N>
bool contains(const std::string_view (&words)[N], std::string_view word)
{
    return std::find(std::begin(words), std::end(words), word) != std::end(words);
}

std::expected<ClaimProposition, std::string> proposition(std::string_view text)
{
    ClaimProposition result{normalized(text), false};
    auto words = tokens(result.text);
    if (words.empty())
        return std::unexpected("A conditional needs two nonempty clauses.");
    constexpr std::string_view auxiliaries[] = {"am", "is", "are", "was", "were", "do", "does", "did",
                                               "has", "have", "had", "can", "will"};
    std::optional<std::size_t> negative;
    std::string replacement;
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        const Token& word = words[i];
        if (word.word == "not")
        {
            if (i == 0 || !contains(auxiliaries, words[i - 1].word))
                return std::unexpected("The scope of 'not' is outside the supported auxiliary + not form.");
            if (negative)
                return std::unexpected("Multiple negations in one clause need scope analysis.");
            negative = i;
        }
        else if (word.word == "cannot" || word.word.ends_with("n't"))
        {
            if (negative)
                return std::unexpected("Multiple negations in one clause need scope analysis.");
            if (word.word == "cannot" || word.word == "can't")
                replacement = "can";
            else if (word.word == "won't")
                replacement = "will";
            else
            {
                replacement = word.word.substr(0, word.word.size() - 3);
                if (!contains(auxiliaries, replacement))
                    return std::unexpected("This negative contraction needs modal or scope analysis.");
            }
            negative = i;
        }
    }
    if (negative)
    {
        const Token& word = words[*negative];
        if (*negative + 1 == words.size())
            return std::unexpected("A negated clause needs a predicate after its negation.");
        result.text.replace(word.begin, word.end - word.begin, replacement);
        result.text = normalized(result.text);
        result.negated = true;
    }
    return result;
}

ClaimProposition opposite(ClaimProposition value)
{
    value.negated = !value.negated;
    return value;
}

ClaimFinding parseSentence(std::string text)
{
    ClaimFinding result;
    result.sentence = std::move(text);
    std::string_view sentence = result.sentence;
    if (!sentence.empty() && (sentence.back() == '.' || sentence.back() == '!' || sentence.back() == '?'))
    {
        if (sentence.back() != '.')
        {
            result.reason = "Questions and exclamations are outside the declarative conditional grammar.";
            return result;
        }
        sentence.remove_suffix(1);
    }
    auto words = tokens(sentence);
    struct Connector
    {
        std::size_t first;
        std::size_t last;
        std::string_view name;
    };
    std::vector<Connector> connectors;
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        if (words[i].word == "if")
        {
            if (i + 3 < words.size() && words[i + 1].word == "and" && words[i + 2].word == "only" &&
                words[i + 3].word == "if")
            {
                connectors.push_back({i, i + 3, "if and only if"});
                i += 3;
            }
            else if (i > 0 && words[i - 1].word == "only")
                connectors.push_back({i - 1, i, "only if"});
            else
                connectors.push_back({i, i, "if"});
        }
        else if (words[i].word == "unless")
            connectors.push_back({i, i, "unless"});
    }
    if (connectors.empty())
    {
        result.reason = "No supported conditional connective (if, only if, if and only if, unless).";
        return result;
    }
    if (connectors.size() != 1)
    {
        result.status = ClaimStatus::ambiguous;
        result.reason = "Nested or multiple conditional connectives need scope analysis.";
        return result;
    }
    const Connector& connector = connectors[0];
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        if (i >= connector.first && i <= connector.last)
            continue;
        constexpr std::string_view scopeWords[] = {"all", "any", "every", "each", "some", "none", "no",
                                                  "never", "always", "neither", "nor", "and", "or", "only", "except",
                                                  "without", "until", "when", "while", "because", "whether", "that", "which",
                                                  "who", "whose", "must", "should", "would", "could", "might", "even", "as",
                                                  "but", "else", "otherwise"};
        if (contains(scopeWords, words[i].word))
        {
            result.status = ClaimStatus::ambiguous;
            result.reason = "Quantifiers, coordination, relative clauses or additional conditions/modals need scope analysis.";
            return result;
        }
    }
    if (sentence.find_first_of(".!?;:()[]{}\"`/\\=<>+*%|&^~#@$") != std::string_view::npos ||
        std::any_of(sentence.begin(), sentence.end(), [](unsigned char c) { return c >= 0x7F || c < 0x20; }) ||
        std::any_of(words.begin(), words.end(), [](const Token& token)
                    { return token.word.starts_with('\'') || token.word.ends_with('\''); }))
    {
        result.reason = "Quoted/code-like text, non-ASCII text and complex punctuation are not supported.";
        return result;
    }
    std::string_view left;
    std::string_view right;
    bool leading = connector.first == 0;
    if (leading)
    {
        if (connector.name == "only if")
        {
            result.reason = "Leading 'only if' is not supported; use 'Q only if P'.";
            return result;
        }
        std::size_t comma = sentence.find(',', words[connector.last].end);
        if (comma == std::string_view::npos)
        {
            result.status = ClaimStatus::ambiguous;
            result.reason = "A leading condition needs a comma to separate its two clauses.";
            return result;
        }
        left = trim(sentence.substr(words[connector.last].end, comma - words[connector.last].end));
        right = trim(sentence.substr(comma + 1));
        if (lowered(right).starts_with("then "))
            right.remove_prefix(5);
    }
    else
    {
        left = trim(sentence.substr(0, words[connector.first].begin));
        if (left.ends_with(','))
            left = trim(left.substr(0, left.size() - 1));
        right = trim(sentence.substr(words[connector.last].end));
    }
    if (left.find(',') != std::string_view::npos || right.find(',') != std::string_view::npos)
    {
        result.status = ClaimStatus::ambiguous;
        result.reason = "Additional comma-separated clauses need scope analysis.";
        return result;
    }
    for (std::string_view clause : {left, right})
        for (const Token& token : tokens(clause))
            if (token.word == "then")
            {
                result.status = ClaimStatus::ambiguous;
                result.reason = "'Then' is supported only immediately after a leading condition's comma.";
                return result;
            }
    auto a = proposition(left);
    auto b = proposition(right);
    if (!a || !b)
    {
        result.status = left.empty() || right.empty() ? ClaimStatus::unsupported : ClaimStatus::ambiguous;
        result.reason = !a ? a.error() : b.error();
        return result;
    }
    result.status = ClaimStatus::recognized;
    result.pattern = connector.name;
    ClaimImplication implication{*a, *b};
    if (connector.name == "unless")
        implication = leading ? ClaimImplication{opposite(*a), *b} : ClaimImplication{opposite(*b), *a};
    else if (!leading && connector.name != "only if")
        implication = {*b, *a};
    result.implications.push_back(implication);
    if (connector.name == "if and only if")
        result.implications.push_back({implication.consequent, implication.antecedent});
    return result;
}

void locate(ClaimFinding& finding, std::string_view source, std::size_t offset, std::span<const std::size_t> lines)
{
    auto line = std::upper_bound(lines.begin(), lines.end(), offset);
    finding.line = static_cast<int>(line - lines.begin());
    finding.column = 1;
    for (std::size_t i = *(line - 1); i < offset; ++i)
        if ((static_cast<unsigned char>(source[i]) & 0xC0) != 0x80)
            ++finding.column;
}

std::vector<std::size_t> lineStarts(std::string_view text)
{
    std::vector<std::size_t> result{0};
    for (std::size_t i = 0; i < text.size(); ++i)
        if (text[i] == '\n')
            result.push_back(i + 1);
    return result;
}

std::vector<ClaimFinding> sentences(std::string_view text)
{
    std::vector<ClaimFinding> result;
    const auto lines = lineStarts(text);
    std::size_t begin = 0;
    auto flush = [&](std::size_t end)
    {
        while (begin < end && space(text[begin]))
            ++begin;
        if (begin < end)
        {
            ClaimFinding finding = parseSentence(normalized(text.substr(begin, end - begin)));
            locate(finding, text, begin, lines);
            result.push_back(std::move(finding));
        }
        begin = end;
    };
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if ((text[i] == '.' || text[i] == '?' || text[i] == '!') && (i + 1 == text.size() || space(text[i + 1])))
            flush(i + 1);
        else if (text[i] == '\n')
        {
            std::size_t next = i + 1;
            while (next < text.size() && (text[next] == ' ' || text[next] == '\t'))
                ++next;
            if (next < text.size() && text[next] == '\n')
                flush(i + 1);
        }
    }
    flush(text.size());
    return result;
}

std::string display(const ClaimProposition& value)
{
    return std::string(value.negated ? "NOT [" : "[") + value.text + "]";
}

std::string display(const ClaimImplication& value)
{
    return display(value.antecedent) + " => " + display(value.consequent);
}

std::string_view numberName(GrammarNumber number)
{
    return number == GrammarNumber::singular ? "singular" : "plural";
}

void reportGrammar(std::string_view name, const ClaimFinding& sentence, const GrammarAnalysis& analysis, Sink out)
{
    std::string status = analysis.status == ClaimStatus::recognized ? "recognized" :
                         analysis.status == ClaimStatus::ambiguous ? "ambiguous" : "unsupported";
    say(out, std::string(name) + ":" + std::to_string(sentence.line) + ":" + std::to_string(sentence.column) +
                 ": grammar " + status + ": " + sentence.sentence + "\n");
    if (!analysis.parse)
    {
        say(out, "  reason: " + analysis.reason + "\n");
        return;
    }
    const GrammarParse& parse = *analysis.parse;
    say(out, "  subject head: " + parse.subject.text + " (" + std::string(numberName(parse.subject.number)) + ")\n");
    if (parse.ofObject)
        say(out, "  of-phrase head: " + parse.ofObject->text + " (" +
                     std::string(numberName(parse.ofObject->number)) + "; not the subject)\n");
    say(out, "  finite verb: " + parse.finiteVerb + " (" + std::string(numberName(parse.verbNumber)) + ")\n");
    say(out, "  predicate adjective: " + parse.predicate + "\n");
    say(out, parse.negated ? "  negation: not (predicate scope)\n" : "  negation: none\n");
    if (analysis.diagnostics.empty())
        say(out, "  agreement: no subject-verb number mismatch in this supported pattern\n");
    for (const GrammarDiagnostic& diagnostic : analysis.diagnostics)
        say(out, "  finding [" + diagnostic.rule + "]: " + diagnostic.message + "\n");
}

void report(std::string_view name, std::span<const ClaimFinding> findings, Sink out)
{
    for (const ClaimFinding& finding : findings)
    {
        std::string status = finding.status == ClaimStatus::recognized ? "recognized" :
                             finding.status == ClaimStatus::ambiguous ? "ambiguous" : "unsupported";
        say(out, std::string(name) + ":" + std::to_string(finding.line) + ":" + std::to_string(finding.column) +
                     ": " + status + ": " + finding.sentence + "\n");
        if (finding.status != ClaimStatus::recognized)
        {
            say(out, "  reason: " + finding.reason + "\n");
            continue;
        }
        say(out, "  pattern: " + finding.pattern + " (conditional reading; clauses are opaque)\n");
        for (const ClaimImplication& implication : finding.implications)
        {
            say(out, "  implication: " + display(implication) + "\n");
            say(out, "  contrapositive: " + display(ClaimImplication{opposite(implication.consequent),
                                                                  opposite(implication.antecedent)}) + "\n");
        }
        if (finding.implications.size() == 1)
        {
            const auto& implication = finding.implications[0];
            if (implication.antecedent.text == implication.consequent.text &&
                implication.antecedent.negated == implication.consequent.negated)
                say(out, "  identical propositions: the converse and inverse are equivalent here.\n");
            else
            {
                say(out, "  converse not implied by this conditional alone: " +
                             display(ClaimImplication{implication.consequent, implication.antecedent}) + "\n");
                say(out, "  inverse not implied by this conditional alone: " +
                             display(ClaimImplication{opposite(implication.antecedent), opposite(implication.consequent)}) + "\n");
            }
        }
    }
}
} // namespace

std::vector<ClaimFinding> inspectClaims(std::string_view text)
{
    return sentences(text);
}

GrammarAnalysis inspectGrammarSentence(std::string_view sentence)
{
    GrammarAnalysis result;
    auto reject = [&](ClaimStatus status, std::string reason)
    {
        result.status = status;
        result.reason = std::move(reason);
        return result;
    };
    std::string text = normalized(sentence);
    if (text.ends_with('.'))
        text.pop_back();
    if (text.empty())
        return reject(ClaimStatus::unsupported, "Expected a declarative sentence.");
    if (std::any_of(text.begin(), text.end(), [](unsigned char c)
                    { return c != ' ' && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z'); }))
        return reject(ClaimStatus::unsupported, "This grammar stub accepts ASCII words and one optional final period only.");
    auto words = tokens(text);
    constexpr std::string_view scopeWords[] = {"and", "or", "but", "if", "unless", "when", "while", "which",
                                              "who", "all", "any", "every", "each", "some", "no", "none", "never",
                                              "always", "only", "without"};
    for (const Token& word : words)
        if (contains(scopeWords, word.word))
            return reject(ClaimStatus::ambiguous, "Coordination, conditions, quantifiers or relative clauses need a broader grammar.");
    for (std::size_t i = 1; i < words.size(); ++i)
        if (words[i].word == "that" && words[i - 1].word != "of")
            return reject(ClaimStatus::ambiguous, "Relative clauses need a broader grammar.");

    std::size_t position = 0;
    ClaimStatus nounStatus = ClaimStatus::unsupported;
    std::string nounReason;
    auto nounPhrase = [&]() -> std::optional<GrammarNoun>
    {
        std::string determiner;
        if (position < words.size())
        {
            constexpr std::string_view determiners[] = {"the", "a", "an", "this", "that", "these", "those"};
            if (contains(determiners, words[position].word))
                determiner = words[position++].word;
        }
        if (position == words.size())
        {
            nounReason = "Expected a noun from the grammar stub's fixed vocabulary.";
            return std::nullopt;
        }
        const Token& word = words[position++];
        constexpr std::string_view uncertain[] = {"data", "fish", "series", "means", "species"};
        if (contains(uncertain, word.word))
        {
            nounStatus = ClaimStatus::ambiguous;
            nounReason = "The noun's number depends on context or usage; this stub will not guess.";
            return std::nullopt;
        }
        struct NounPair
        {
            std::string_view singular;
            std::string_view plural;
        };
        constexpr NounPair nouns[] = {
            {"buffer", "buffers"}, {"list", "lists"}, {"entry", "entries"}, {"item", "items"},
            {"value", "values"}, {"result", "results"}, {"function", "functions"}, {"operation", "operations"},
            {"element", "elements"}, {"pointer", "pointers"}, {"child", "children"}, {"index", "indices"},
        };
        std::optional<GrammarNumber> number;
        for (const NounPair& noun : nouns)
            if (word.word == noun.singular || word.word == noun.plural)
            {
                number = word.word == noun.singular ? GrammarNumber::singular : GrammarNumber::plural;
                break;
            }
        if (!number)
        {
            nounReason = "Unknown noun '" + word.word + "'; number is not inferred from spelling.";
            return std::nullopt;
        }
        bool singularDeterminer = determiner == "a" || determiner == "an" || determiner == "this" || determiner == "that";
        bool pluralDeterminer = determiner == "these" || determiner == "those";
        if ((singularDeterminer && *number == GrammarNumber::plural) ||
            (pluralDeterminer && *number == GrammarNumber::singular))
        {
            nounStatus = ClaimStatus::ambiguous;
            nounReason = "Determiner and noun give conflicting number features; no subject-verb diagnostic is emitted.";
            return std::nullopt;
        }
        if (determiner.empty() && *number == GrammarNumber::singular)
        {
            nounReason = "A singular count noun needs an explicit determiner in this grammar.";
            return std::nullopt;
        }
        return GrammarNoun{std::string(text.substr(word.begin, word.end - word.begin)), *number};
    };
    auto subject = nounPhrase();
    if (!subject)
        return reject(nounStatus, nounReason);
    std::optional<GrammarNoun> ofObject;
    if (position < words.size() && words[position].word == "of")
    {
        ++position;
        ofObject = nounPhrase();
        if (!ofObject)
            return reject(nounStatus, nounReason);
        // Partitives need different agreement rules, so only a literal list-of modifier is supported.
        if (lowered(subject->text) != "list" && lowered(subject->text) != "lists")
            return reject(ClaimStatus::ambiguous, "Only list/lists of a noun phrase is supported; other of-phrases need agreement analysis.");
        if (position < words.size() && words[position].word == "of")
            return reject(ClaimStatus::ambiguous, "Nested of-phrases need a broader grammar.");
    }
    if (position == words.size())
        return reject(ClaimStatus::unsupported, "Expected is, are, was or were after the subject.");
    const Token& verb = words[position++];
    GrammarNumber verbNumber;
    if (verb.word == "is" || verb.word == "was")
        verbNumber = GrammarNumber::singular;
    else if (verb.word == "are" || verb.word == "were")
        verbNumber = GrammarNumber::plural;
    else
        return reject(ClaimStatus::unsupported, "Only is, are, was and were are supported finite verbs.");
    bool negated = position < words.size() && words[position].word == "not";
    if (negated)
        ++position;
    if (position < words.size() && words[position].word == "not")
        return reject(ClaimStatus::ambiguous, "Multiple negations need scope analysis.");
    constexpr std::string_view adjectives[] = {"empty", "valid", "ready", "available", "unchanged", "null", "full",
                                               "safe", "known", "complete", "enabled", "disabled"};
    if (position + 1 != words.size() || !contains(adjectives, words[position].word))
        return reject(ClaimStatus::unsupported, "Expected exactly one supported predicate adjective after the verb or not.");
    const Token& predicate = words[position];
    result.status = ClaimStatus::recognized;
    result.parse = GrammarParse{*subject, ofObject, std::string(text.substr(verb.begin, verb.end - verb.begin)),
                               verbNumber, std::string(text.substr(predicate.begin, predicate.end - predicate.begin)), negated};
    if (subject->number != verbNumber)
        result.diagnostics.push_back({"subject-verb-number", "Possible subject-verb disagreement: subject head '" +
            subject->text + "' is " + std::string(numberName(subject->number)) + ", but '" +
            result.parse->finiteVerb + "' is " + std::string(numberName(verbNumber)) + "."});
    return result;
}

std::expected<std::vector<ClaimFinding>, std::string> inspectCommentClaims(std::string_view source)
{
    auto comments = findComments(source);
    if (!comments)
        return std::unexpected(comments.error());
    std::vector<ClaimFinding> result;
    const auto lines = lineStarts(source);
    for (std::size_t index = 0; index < comments->size(); ++index)
    {
        const Comment& first = (*comments)[index];
        std::size_t endIndex = index;
        if (first.kind == CommentKind::line)
        {
            while (endIndex + 1 < comments->size() && (*comments)[endIndex + 1].kind == CommentKind::line)
            {
                std::string_view gap = source.substr((*comments)[endIndex].end,
                                                    (*comments)[endIndex + 1].begin - (*comments)[endIndex].end);
                if (!std::all_of(gap.begin(), gap.end(), space) || std::count(gap.begin(), gap.end(), '\n') != 1)
                    break;
                ++endIndex;
            }
        }
        const std::size_t start = first.begin;
        std::string text(source.substr(start, (*comments)[endIndex].end - start));
        auto erase = [&](std::size_t from, std::size_t to)
        {
            for (std::size_t i = from; i < to; ++i)
                if (text[i - start] != '\n')
                    text[i - start] = ' ';
        };
        for (std::size_t i = index; i <= endIndex; ++i)
        {
            const Comment& comment = (*comments)[i];
            erase(comment.begin, comment.begin + 2);
            if (comment.kind == CommentKind::block)
            {
                erase(comment.end - 2, comment.end);
                if (comment.begin + 2 < comment.end - 2 && source[comment.begin + 2] == '*')
                    erase(comment.begin + 2, comment.begin + 3);
                for (std::size_t p = comment.begin + 2; p < comment.end - 2; ++p)
                    if (source[p] == '\n')
                    {
                        std::size_t q = p + 1;
                        while (q < comment.end - 2 && (source[q] == ' ' || source[q] == '\t'))
                            ++q;
                        if (q < comment.end - 2 && source[q] == '*')
                            erase(q, q + 1);
                    }
            }
        }
        auto found = sentences(text);
        const auto localLines = lineStarts(text);
        for (ClaimFinding& finding : found)
        {
            std::size_t offset = localLines[static_cast<std::size_t>(finding.line - 1)];
            for (int column = 1; column < finding.column && offset < text.size(); ++offset)
                if ((static_cast<unsigned char>(text[offset]) & 0xC0) != 0x80)
                    ++column;
            locate(finding, source, start + offset, lines);
            result.push_back(std::move(finding));
        }
        index = endIndex;
    }
    return result;
}

int claimsCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    constexpr std::string_view help =
        "usage: forge claims <path>...\n"
        "       forge claims --text <text>\n"
        "       forge claims --stdin\n"
        "       forge claims --grammar <path>... | --text <text> | --stdin\n"
        "\n"
        "Inspect C/C++ comments or UTF-8 plain text without modifying it.\n"
        "Recognizes if, only if, if and only if, and unless with opaque clauses.\n"
        "A leading condition requires a comma. Plain not after an auxiliary and common\n"
        "negative contractions are supported; complex scope is ambiguous or unsupported.\n"
        "Reports implications, contrapositives and converses/inverses not implied by a\n"
        "conditional alone. Default mode interprets connectives, not grammatical\n"
        "correctness or code behavior.\n"
        "--grammar instead runs an experimental local grammar\n"
        "    stub: known noun phrases, is/are/was/were, optional not, and a known\n"
        "    adjective. Shows structure and possible subject-verb number disagreements.\n"
        "    No model downloads, rewrites or code verification.\n"
        "stdout: sentence locations and explanations. stderr: errors and a summary.\n"
        "Exit 0 on completed analysis (including ambiguous/unsupported), 1 on\n"
        "input/usage errors.\n";
    bool grammarMode = !args.empty() && args[0] == "--grammar";
    if (grammarMode)
        args = args.subspan(1);
    if (args.size() == 1 && (args[0] == "--help" || args[0] == "-h"))
    {
        sayHelp(out, help);
        return 0;
    }
    int errors = 0;
    auto fail = [&](const std::string& message)
    {
        say(err, "forge claims: " + message + "\n");
        ++errors;
    };
    bool textMode = !args.empty() && args[0] == "--text";
    bool stdinMode = !args.empty() && args[0] == "--stdin";
    if (args.empty() || (textMode && args.size() != 2) || (stdinMode && args.size() != 1))
    {
        fail("give C/C++ file paths, --text <text>, or --stdin (one mode only)");
        return 1;
    }
    if (!textMode && !stdinMode)
        for (std::string_view arg : args)
            if (arg.starts_with('-') || !hasFormatExtension(arg))
            {
                fail("expected a C/C++ file path, not '" + std::string(arg) + "'");
                return 1;
            }
    std::array<std::size_t, 3> counts{};
    auto analyze = [&](std::string_view name, std::string_view bytes, bool comments)
    {
        auto decoded = decodeSource(bytes);
        if (!decoded)
        {
            fail(std::string(name) + ": " + decoded.error());
            return;
        }
        auto findings = comments ? inspectCommentClaims(decoded->text) :
                                   std::expected<std::vector<ClaimFinding>, std::string>(inspectClaims(decoded->text));
        if (!findings)
        {
            fail(std::string(name) + ": " + findings.error());
            return;
        }
        if (grammarMode)
            for (const auto& finding : *findings)
            {
                GrammarAnalysis analysis = inspectGrammarSentence(finding.sentence);
                ++counts[static_cast<std::size_t>(analysis.status)];
                reportGrammar(name, finding, analysis, out);
            }
        else
        {
            for (const auto& finding : *findings)
                ++counts[static_cast<std::size_t>(finding.status)];
            report(name, *findings, out);
        }
    };
    if (textMode)
        analyze("<text>", args[1], false);
    else if (stdinMode)
    {
        std::string input;
        std::array<char, 8192> buffer;
        while (std::size_t read = std::fread(buffer.data(), 1, buffer.size(), stdin))
            input.append(buffer.data(), read);
        if (std::ferror(stdin))
            fail("cannot read stdin: " + std::error_code(errno, std::generic_category()).message());
        else
            analyze("<stdin>", input, false);
    }
    else
        for (std::string_view path : args)
        {
            auto bytes = readFile(path);
            if (!bytes)
                fail(bytes.error());
            else
                analyze(path, *bytes, true);
        }
    say(err, "forge claims: " + std::to_string(counts[0]) + " recognized, " + std::to_string(counts[1]) +
                 " ambiguous, " + std::to_string(counts[2]) + " unsupported, " + std::to_string(errors) + " errors\n");
    return errors == 0 ? 0 : 1;
}
