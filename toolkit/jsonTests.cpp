// Tests of json.cpp, run by tests.cpp.
#include "tests.h"

namespace {
struct JsonRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

JsonRunCapture runJson(std::span<const std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    JsonRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    cap.code = runJsonWithIo(args, out, err, io);
    return cap;
}

JsonRunCapture runJson(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    return runJson(std::span<const std::string_view>(args.begin(), args.size()), std::move(stdinText), stdinTty);
}

void jsonParserDetailedDiagnosticsAndNumRaw()
{
    // Exact numeric lexeme preservation (bit-for-bit round-trip) without breaking numVal/intVal
    for (std::string_view lex : { "1.5", "1.0", "-0.0", "1e20", "18446744073709551615", "9223372036854775807", "0" }) {
        auto parsed = parseJsonDetailed(lex);
        CHECK(parsed.has_value() && parsed->isNumber() && parsed->numRaw == lex);
    }

    // Multi-line LF and CRLF error positions (1-based line and column, 0-based offset)
    {
        auto err = parseJsonDetailed("{\n  \"a\": 1,\n  \"b\": @\n}");
        CHECK(!err.has_value());
        if (!err) {
            CHECK(err.error().line == 3);
            CHECK(err.error().column == 8);
            CHECK(err.error().offset == 19);
            CHECK(!err.error().message.empty());
        }
    }
    {
        auto err = parseJsonDetailed("{\r\n  \"a\" 1\r\n}");
        CHECK(!err.has_value());
        if (!err) {
            CHECK(err.error().line == 2);
            CHECK(err.error().column == 7);
            CHECK(err.error().message.find(':') != std::string::npos || err.error().message.find("colon") != std::string::npos);
        }
    }
    // Trailing garbage reports exact position
    {
        auto err = parseJsonDetailed("{\"a\":1}  extra");
        CHECK(!err.has_value());
        if (!err) {
            CHECK(err.error().line == 1);
            CHECK(err.error().column == 10);
            CHECK(err.error().message.find("trailing") != std::string::npos);
        }
    }
    // RFC 8259 string strictness: invalid escape and unescaped control character
    {
        auto badEsc = parseJsonDetailed("\"bad\\xescape\"");
        CHECK(!badEsc.has_value());
        if (!badEsc) CHECK(badEsc.error().line == 1 && badEsc.error().column == 6);

        std::string withCtrl = "\"a";
        withCtrl.push_back('\x07');
        withCtrl += "b\"";
        auto badCtrl = parseJsonDetailed(withCtrl);
        CHECK(!badCtrl.has_value());
        if (!badCtrl) CHECK(badCtrl.error().line == 1 && badCtrl.error().column == 3);
    }
    // Strings are scanned 16 bytes at a time: the closing quote, an escape, a control byte and a
    // byte >= 0x80 (which must not read as a control byte when compared unsigned) are each found at
    // every offset across two 16-byte blocks and the scalar tail.
    for (std::size_t k = 0; k < 40; ++k) {
        const std::string run(k, 'a');
        auto plain = parseJson("\"" + run + "\"");
        CHECK(plain && plain->strVal == run);
        auto escaped = parseJson("\"" + run + "\\n" + run + "\"");
        CHECK(escaped && escaped->strVal == run + "\n" + run);
        auto high = parseJson("\"" + run + "\xC3\xA9" + run + "\"");
        CHECK(high && high->strVal == run + "\xC3\xA9" + run);
        auto ctrl = parseJsonDetailed("\"" + run + "\x1F" + run + "\"");
        CHECK(!ctrl && ctrl.error().column == k + 2);
        auto open = parseJsonDetailed("\"" + run);
        CHECK(!open && open.error().message == "unterminated string");
        std::string written;
        appendJsonString(written, run + "\"\\\x01\n\xC3\xA9" + run);
        CHECK(written == "\"" + run + "\\\"\\\\\\u0001\\n\xC3\xA9" + run + "\"");
    }
    // JsonDocument: lookups, iteration and lazy decoding on the flat node array; parsing the next
    // text into the same document reuses it, and toValue matches parseJson.
    {
        JsonDocument doc;
        const std::string first = R"({"a":[1,{"b":"x\ny"},true],"key":"v","n":-2.5e1,"s":"42abc","e":{},"z":null})";
        auto root = doc.parse(first);
        CHECK(root && root->isObject() && root->size() == 6);
        if (root) {
            JsonRef a = root->get("a");
            CHECK(a.isArray() && a.size() == 3);
            CHECK(a.at(0).intOr(-1) == 1 && a.at(2).boolOr(false) && !a.at(3));
            CHECK(a.at(1).get("b").str() == "x\ny");     // escaped: decoded on read
            CHECK(a.at(1).get("b").str() == "x\ny");     // read twice: the same decoded slot
            CHECK(root->get("key").str() == "v");        // escaped key matches decoded
            CHECK(root->get("n").doubleOr() == -25.0 && root->get("n").intOr(7) == -25);
            CHECK(root->get("s").intOr() == 42);         // a string's leading integer, as JsonValue
            CHECK(root->get("e").isObject() && root->get("e").size() == 0);
            CHECK(root->get("z").isNull());
            JsonRef none = root->get("missing");
            CHECK(!none && !none.isNull() && !none.isObject() && none.str().empty() && none.size() == 0);
            CHECK(!root->get("a").get("b") && !root->get("n").at(0)); // wrong kinds give none
            std::string order;
            for (auto [key, value] : root->members())
                order += std::string(key) + (value.isArray() ? "[]" : "") + ",";
            CHECK(order == "a[],key,n,s,e,z,");
            std::size_t count = 0;
            for (JsonRef item : a.items())
                count += item ? 1 : 0;
            CHECK(count == 3);

            auto owned = parseJson(first);
            JsonValue copy = root->toValue();
            CHECK(owned && copy.objKeys == owned->objKeys);
            CHECK(copy.get("a")->arrVal[1].get("b")->strVal == "x\ny");
            CHECK(copy.get("n")->numRaw == "-2.5e1" && copy.get("n")->intVal == -25);
        }
        auto second = doc.parse(R"(["p\tq", "r"])");
        CHECK(second && second->at(0).str() == "p\tq" && second->at(1).str() == "r" && second->size() == 2);
        auto bad = doc.parse("[1,]");
        auto badValue = parseJsonDetailed("[1,]");
        CHECK(!bad && !badValue && bad.error().offset == badValue.error().offset &&
              bad.error().message == badValue.error().message);
    }
    // Depth limit (>128) gives named error
    {
        std::string deep(130, '[');
        deep.append(130, ']');
        auto err = parseJsonDetailed(deep);
        CHECK(!err.has_value());
        if (!err) CHECK(err.error().message.find("depth") != std::string::npos);
    }
    // Empty / whitespace-only input fails at end
    {
        auto err = parseJsonDetailed("   \n  ");
        CHECK(!err.has_value());
        if (!err) CHECK(err.error().line == 2 && err.error().column == 3);
    }
}

void jsonFormatCompactPrettyAndSortKeys()
{
    auto doc = parseJsonDetailed(
        "{\"z\":18446744073709551615,\"a\":{\"d\":1.0,\"c\":1.5,\"e\":1e20,\"empty\":{},\"arr\":[]},\"m\":\"hi\\n\\\"you\\\"\"}");
    CHECK(doc.has_value());
    if (!doc) return;

    std::string compact = formatJsonValue(*doc, 0, false);
    CHECK(compact == "{\"z\":18446744073709551615,\"a\":{\"d\":1.0,\"c\":1.5,\"e\":1e20,\"empty\":{},\"arr\":[]},\"m\":\"hi\\n\\\"you\\\"\"}");

    std::string compactSorted = formatJsonValue(*doc, 0, true);
    CHECK(compactSorted == "{\"a\":{\"arr\":[],\"c\":1.5,\"d\":1.0,\"e\":1e20,\"empty\":{}},\"m\":\"hi\\n\\\"you\\\"\",\"z\":18446744073709551615}");

    auto simple = parseJsonDetailed("{\"b\":2,\"a\":[1,true,null,{}]}");
    CHECK(simple.has_value());
    if (simple) {
        std::string pretty2 = formatJsonValue(*simple, 2, true);
        std::string expected =
            "{\n"
            "  \"a\": [\n"
            "    1,\n"
            "    true,\n"
            "    null,\n"
            "    {}\n"
            "  ],\n"
            "  \"b\": 2\n"
            "}";
        CHECK(pretty2 == expected);
    }

    // Programmatic JsonValue without numRaw falls back cleanly
    JsonValue prog;
    prog.kind = JsonValue::Kind::number;
    prog.numVal = 42.0;
    prog.intVal = 42;
    CHECK(formatJsonValue(prog, 0, false) == "42");
    prog.intVal.reset();
    prog.numVal = 3.25;
    CHECK(formatJsonValue(prog, 0, false) == "3.25");
}

void jsonQueryPathsWildcardsSlicesAndFilters()
{
    const std::string sample = R"({
        "name": "forge",
        "a.b": { "with space": 99, "": "emptyKey" },
        "nums": [10, 20, 30, 40, 50],
        "meta": { "ver": 2, "active": true },
        "procs": [
            {"pid": 100, "name": "Node.exe", "mem": 80, "elevated": false, "tag": "web", "info": {"ok": true}},
            {"pid": 200, "name": "worker.exe", "mem": 200, "elevated": true, "tag": null, "info": {"ok": false}},
            {"pid": 300, "name": "node-helper", "mem": 40, "elevated": false, "tag": "cli", "info": {"ok": true}}
        ],
        "dup": {"x": 1, "x": 2}
    })";
    auto doc = parseJsonDetailed(sample);
    CHECK(doc.has_value());
    if (!doc) return;

    // Root and concrete fields / bracket keys / duplicate last-write semantics
    {
        auto r = jsonQuery(*doc, ".");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0] == &(*doc));
    }
    {
        auto r = jsonQuery(*doc, ".name");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0]->strOr() == "forge");
    }
    {
        auto r = jsonQuery(*doc, ".[\"a.b\"][\"with space\"]");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0]->intOr() == 99);
    }
    {
        auto r = jsonQuery(*doc, "[\"a.b\"][\"\"]");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0]->strOr() == "emptyKey");
    }
    {
        auto r = jsonQuery(*doc, ".dup.x");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0]->intOr() == 2);
    }
    // Indices: positive, negative, out-of-bounds
    {
        auto r0 = jsonQuery(*doc, ".nums[0]");
        auto rm1 = jsonQuery(*doc, ".nums[-1]");
        auto rm5 = jsonQuery(*doc, ".nums[-5]");
        auto oob1 = jsonQuery(*doc, ".nums[5]");
        auto oob2 = jsonQuery(*doc, ".nums[-6]");
        CHECK(r0 && r0->values[0]->intOr() == 10);
        CHECK(rm1 && rm1->values[0]->intOr() == 50);
        CHECK(rm5 && rm5->values[0]->intOr() == 10);
        CHECK(!oob1.has_value() && !oob2.has_value());
    }
    // Wildcards: [] and .*
    {
        auto r = jsonQuery(*doc, ".procs[].pid");
        CHECK(r && r->isMulti && r->values.size() == 3);
        if (r && r->values.size() == 3) {
            CHECK(r->values[0]->intOr() == 100 && r->values[1]->intOr() == 200 && r->values[2]->intOr() == 300);
        }
        auto rm = jsonQuery(*doc, ".meta.*");
        CHECK(rm && rm->isMulti && rm->values.size() == 2);
    }
    // Slices: [start:end], [:end], [start:], negative indices, empty slice
    {
        auto s1 = jsonQuery(*doc, ".nums[1:4]");
        CHECK(s1 && s1->isMulti && s1->values.size() == 3 && s1->values[0]->intOr() == 20 && s1->values[2]->intOr() == 40);
        auto s2 = jsonQuery(*doc, ".nums[:2]");
        CHECK(s2 && s2->isMulti && s2->values.size() == 2 && s2->values[1]->intOr() == 20);
        auto s3 = jsonQuery(*doc, ".nums[-2:]");
        CHECK(s3 && s3->isMulti && s3->values.size() == 2 && s3->values[0]->intOr() == 40 && s3->values[1]->intOr() == 50);
        auto s4 = jsonQuery(*doc, ".nums[4:2]");
        CHECK(s4 && s4->isMulti && s4->values.empty());
    }
    // Filters: ==, !=, <, <=, >, >=, ~=, truthy presence, nested dotted field
    {
        auto fGt = jsonQuery(*doc, ".procs[?mem > 50].pid");
        CHECK(fGt && fGt->isMulti && fGt->values.size() == 2 && fGt->values[0]->intOr() == 100 && fGt->values[1]->intOr() == 200);

        auto fGe = jsonQuery(*doc, ".procs[?mem >= 80].pid");
        CHECK(fGe && fGe->isMulti && fGe->values.size() == 2);

        auto fLt = jsonQuery(*doc, ".procs[?mem < 80].pid");
        CHECK(fLt && fLt->isMulti && fLt->values.size() == 1 && fLt->values[0]->intOr() == 300);

        auto fLe = jsonQuery(*doc, ".procs[?mem <= 80].pid");
        CHECK(fLe && fLe->isMulti && fLe->values.size() == 2);

        auto fEqStr = jsonQuery(*doc, ".procs[?tag == \"web\"].pid");
        CHECK(fEqStr && fEqStr->isMulti && fEqStr->values.size() == 1 && fEqStr->values[0]->intOr() == 100);

        auto fEqBare = jsonQuery(*doc, ".procs[?tag == cli].pid");
        CHECK(fEqBare && fEqBare->isMulti && fEqBare->values.size() == 1 && fEqBare->values[0]->intOr() == 300);

        auto fEqNull = jsonQuery(*doc, ".procs[?tag == null].pid");
        CHECK(fEqNull && fEqNull->isMulti && fEqNull->values.size() == 1 && fEqNull->values[0]->intOr() == 200);

        auto fNeBool = jsonQuery(*doc, ".procs[?elevated != false].pid");
        CHECK(fNeBool && fNeBool->isMulti && fNeBool->values.size() == 1 && fNeBool->values[0]->intOr() == 200);

        auto fSub = jsonQuery(*doc, ".procs[?name ~= NODE].pid");
        CHECK(fSub && fSub->isMulti && fSub->values.size() == 2 && fSub->values[0]->intOr() == 100 && fSub->values[1]->intOr() == 300);

        auto fTruthy = jsonQuery(*doc, ".procs[?elevated].pid");
        CHECK(fTruthy && fTruthy->isMulti && fTruthy->values.size() == 1 && fTruthy->values[0]->intOr() == 200);

        auto fNested = jsonQuery(*doc, ".procs[?info.ok == true].pid");
        CHECK(fNested && fNested->isMulti && fNested->values.size() == 2);
    }
    // Invalid path syntax rejected
    for (std::string_view bad : { "", "..", ".a.", ".a[", ".a[abc]", ".a[-]", ".a[?]", ".a[?x ~~ y]", "foo" }) {
        auto r = jsonQuery(*doc, bad);
        CHECK(!r.has_value());
    }
}

void jsonShapeSummarizationAndCaps()
{
    auto doc = parseJsonDetailed(R"({
        "n": 1,
        "s": "hi",
        "b": true,
        "z": null,
        "emptyArr": [],
        "items": [
            {"id": 1, "exe": "a.exe", "nested": {"x": 1}},
            {"id": 2, "exe": null, "nested": {"x": 2}}
        ]
    })");
    CHECK(doc.has_value());
    if (!doc) return;

    JsonValue sh = jsonShape(*doc, 4, 32);
    CHECK(sh.get("type") && sh.get("type")->strOr() == "object");
    CHECK(sh.get("keyCount") && sh.get("keyCount")->intOr() == 6);
    CHECK(!sh.get("omittedKeys"));
    const JsonValue* keys = sh.get("keys");
    CHECK(keys && keys->get("n")->strOr() == "number");
    CHECK(keys && keys->get("s")->strOr() == "string");
    CHECK(keys && keys->get("b")->strOr() == "bool");
    CHECK(keys && keys->get("z")->strOr() == "null");
    CHECK(keys && keys->get("emptyArr")->get("length")->intOr() == 0);
    const JsonValue* items = keys ? keys->get("items") : nullptr;
    CHECK(items && items->get("type")->strOr() == "array" && items->get("length")->intOr() == 2);
    const JsonValue* elem = items ? items->get("element") : nullptr;
    CHECK(elem && elem->get("type")->strOr() == "object");
    CHECK(elem && elem->get("keys")->get("id")->strOr() == "number");
    CHECK(elem && elem->get("keys")->get("exe")->strOr() == "string|null");

    // --max-keys cap adds omittedKeys
    JsonValue cappedKeys = jsonShape(*doc, 4, 2);
    CHECK(cappedKeys.get("keyCount") && cappedKeys.get("keyCount")->intOr() == 6);
    CHECK(cappedKeys.get("keys") && cappedKeys.get("keys")->objKeys.size() == 2);
    CHECK(cappedKeys.get("omittedKeys") && cappedKeys.get("omittedKeys")->intOr() == 4);

    // --depth cap omits keys beyond depth
    JsonValue shallow = jsonShape(*doc, 1, 32);
    const JsonValue* shallowItems = shallow.get("keys") ? shallow.get("keys")->get("items") : nullptr;
    CHECK(shallowItems && shallowItems->get("type") && shallowItems->get("type")->strOr() == "array" &&
          shallowItems->get("length") && shallowItems->get("length")->intOr() == 2 && !shallowItems->get("element"));
    JsonValue depth0 = jsonShape(*doc, 0, 32);
    CHECK(depth0.get("type") && depth0.get("type")->strOr() == "object" && depth0.get("keyCount") &&
          depth0.get("keyCount")->intOr() == 6 && !depth0.get("keys"));
}

void jsonDiffSemanticAndLimit()
{
    // Key order, whitespace, and numeric representation equivalence
    auto a = parseJsonDetailed("{\"b\": 1.0, \"a\": [1, 2], \"dup\": 1, \"dup\": 2}");
    auto b = parseJsonDetailed("{\n  \"dup\": 2,\n  \"a\": [1e0, 2],\n  \"b\": 1\n}");
    CHECK(a && b);
    if (a && b) {
        JsonDiffResult d = jsonDiff(*a, *b);
        CHECK(d.equal && d.totalChanges == 0 && !d.truncated && d.changes.empty());
    }

    // Precision boundary: distinct 64-bit integers (both signed and unsigned) that round to the
    // same double MUST differ!
    auto bigA = parseJsonDetailed("{\"id\": 9007199254740992, \"u\": 18446744073709551614}");
    auto bigB = parseJsonDetailed("{\"id\": 9007199254740993, \"u\": 18446744073709551615}");
    CHECK(bigA && bigB);
    if (bigA && bigB) {
        JsonDiffResult d = jsonDiff(*bigA, *bigB);
        CHECK(!d.equal && d.totalChanges == 2 && d.changes[0].op == "replace" && d.changes[0].path == ".id" &&
              d.changes[1].op == "replace" && d.changes[1].path == ".u");
    }

    // Add, remove, replace across objects, canonical bracket keys, and arrays + --top
    auto x = parseJsonDetailed("{\"keep\":1,\"gone\":2,\"a.b\":{\"x\":10},\"arr\":[1,2,3]}");
    auto y = parseJsonDetailed("{\"keep\":1,\"added\":9,\"a.b\":{\"x\":20},\"arr\":[1,20]}");
    CHECK(x && y);
    if (x && y) {
        JsonDiffResult full = jsonDiff(*x, *y);
        CHECK(!full.equal && full.totalChanges == 5 && !full.truncated && full.changes.size() == 5);

        bool sawBracket = false, sawArrReplace = false, sawArrRemove = false, sawAdd = false, sawRemove = false;
        for (const auto& c : full.changes) {
            if (c.path == ".[\"a.b\"].x" && c.op == "replace" && c.oldVal && c.oldVal->intOr() == 10 && c.newVal && c.newVal->intOr() == 20)
                sawBracket = true;
            if (c.path == ".arr[1]" && c.op == "replace") sawArrReplace = true;
            if (c.path == ".arr[2]" && c.op == "remove" && c.oldVal && c.oldVal->intOr() == 3 && !c.newVal) sawArrRemove = true;
            if (c.path == ".added" && c.op == "add" && !c.oldVal && c.newVal && c.newVal->intOr() == 9) sawAdd = true;
            if (c.path == ".gone" && c.op == "remove" && c.oldVal && c.oldVal->intOr() == 2 && !c.newVal) sawRemove = true;
        }
        CHECK(sawBracket && sawArrReplace && sawArrRemove && sawAdd && sawRemove);

        JsonDiffResult limited = jsonDiff(*x, *y, 2);
        CHECK(!limited.equal && limited.totalChanges == 5 && limited.truncated && limited.changes.size() == 2);
    }
}

void jsonSetAndDelMutations()
{
    auto doc = parseJsonDetailed("{\"a\":1,\"arr\":[10,20],\"dup\":1,\"dup\":2,\"big\":18446744073709551615}");
    CHECK(doc.has_value());
    if (!doc) return;

    JsonValue v99;
    v99.kind = JsonValue::Kind::number;
    v99.numVal = 99;
    v99.intVal = 99;
    v99.numRaw = "99";

    // Update existing key, create new key, replace array element, negative index, append [-]
    CHECK(jsonSet(*doc, ".a", v99).has_value());
    CHECK(doc->get("a")->intOr() == 99);
    CHECK(jsonSet(*doc, ".created", v99).has_value());
    CHECK(doc->get("created")->intOr() == 99);
    CHECK(jsonSet(*doc, ".arr[-1]", v99).has_value());
    CHECK(doc->get("arr")->arrVal[1].intOr() == 99);
    CHECK(jsonSet(*doc, ".arr[-]", v99).has_value());
    CHECK(doc->get("arr")->arrVal.size() == 3 && doc->get("arr")->arrVal[2].intOr() == 99);
    // Exact numRaw preserved on untouched sibling
    CHECK(formatJsonValue(*doc).find("\"big\":18446744073709551615") != std::string::npos);

    // Duplicate key deduplication on set and del
    CHECK(jsonSet(*doc, ".dup", v99).has_value());
    {
        auto q = jsonQuery(*doc, ".dup");
        CHECK(q && q->values[0]->intOr() == 99);
    }
    CHECK(jsonDel(*doc, ".dup").has_value());
    CHECK(!jsonQuery(*doc, ".dup").has_value());

    // Delete array element with negative index
    CHECK(jsonDel(*doc, ".arr[-1]").has_value());
    CHECK(doc->get("arr")->arrVal.size() == 2);

    // Root replacement works for set, rejected for del
    CHECK(!jsonDel(*doc, ".").has_value());
    CHECK(!jsonDel(*doc, ".arr[-]").has_value());

    // Wildcards, slices, filters, non-final [-], missing parents rejected
    for (std::string_view nonConcrete : { ".arr[]", ".*", ".arr[0:1]", ".arr[?x == 1]", ".arr[-].x", ".missing.x", ".arr[99]" }) {
        CHECK(!jsonSet(*doc, nonConcrete, v99).has_value());
        CHECK(!jsonDel(*doc, nonConcrete).has_value());
    }

    CHECK(jsonSet(*doc, ".", v99).has_value());
    CHECK(doc->isNumber() && doc->intOr() == 99);
}

void jsonCliAndEndToEndTests()
{
    // Help & top-level forge --help wiring
    {
        auto r = runJson({ "--help" });
        CHECK(r.code == 0 && r.err.empty());
        CHECK(r.out.find("usage: forge json") != std::string::npos);
        CHECK(r.out.find("shape") != std::string::npos && r.out.find("diff") != std::string::npos);
        CHECK(runForge({ "--help" }).out.find("  json ") != std::string::npos);
        CHECK(runForge({ "json", "-h" }).code == 0);
    }

    // TTY guard: interactive TTY with no file fails immediately with exit 2
    {
        auto r = runJson({ "shape" }, "{\"a\":1}", true);
        CHECK(r.code == 2 && r.out.empty() && r.err.find("stdin") != std::string::npos);
        auto rc = runJson({ "check" }, "{\"a\":1}", true);
        CHECK(rc.code == 2 && rc.out.empty());
    }

    // Piped stdin (omitted file and explicit "-")
    {
        std::string payload = "{\"items\":[{\"k\":\"a\",\"v\":1},{\"k\":\"b\",\"v\":2},{\"k\":\"c\",\"v\":3}]}";
        auto r1 = runJson({ "get", ".items[].k", "--raw" }, payload, false);
        CHECK(r1.code == 0 && r1.out == "a\nb\nc\n");

        auto r2 = runJson({ "get", ".items[].k", "-", "--count" }, payload, false);
        CHECK(r2.code == 0 && r2.out == "3\n");

        auto r3 = runJson({ "get", ".items[].k", "--first", "--raw" }, payload, false);
        CHECK(r3.code == 0 && r3.out == "a\n");

        auto r4 = runJson({ "get", ".items[].k", "--top", "2" }, payload, false);
        CHECK(r4.code == 0);
        auto d4 = parseJson(r4.out);
        CHECK(d4 && d4->get("totalMatches")->intOr() == 3 && d4->get("truncated")->boolOr() == true &&
              d4->get("matches")->arrVal.size() == 2);

        auto r4Raw = runJson({ "get", ".items[].k", "--top", "2", "--raw" }, payload, false);
        CHECK(r4Raw.code == 0 && r4Raw.out == "a\nb\n" && r4Raw.err.find("truncated") != std::string::npos);
    }

    // Bad arguments -> exit 2
    const std::vector<std::vector<std::string_view>> badArgs = {
        {},
        { "bogus" },
        { "pretty", "--indent", "0" },
        { "pretty", "--indent", "9" },
        { "pretty", "--in-place", "-" },
        { "compact", "--in-place" },
        { "get" },
        { "get", ".a", "--count", "--first" },
        { "get", ".a", "--top", "0" },
        { "diff", "onlyOne.json" },
        { "diff", "-", "-" },
        { "set", ".a" },
        { "set", ".a", "not_json", "-" },
        { "del" },
    };
    for (const auto& args : badArgs) {
        auto r = runJson(args, "{\"a\":1}", false);
        CHECK(r.code == 2 && r.out.empty() && r.err.starts_with("forge json:"));
    }

    // Real temp directory: check (valid + invalid), pretty/compact --in-place, diff, set
    // --in-place, del --in-place
    std::string dir = makeTempDir();
    std::string goodPath = dir + "good.json";
    std::string badPath = dir + "bad.json";
    std::string otherPath = dir + "other.json";
    writeFixture(goodPath, "{\"b\":18446744073709551615,\"a\":1.5}");
    writeFixture(badPath, "{\n  \"a\": [1, 2,\n}");
    writeFixture(otherPath, "{\"a\":1.5,\"b\":18446744073709551615}");

    {
        auto rValid = runJson({ "check", goodPath });
        CHECK(rValid.code == 0 && rValid.err.empty());
        auto doc = parseJson(rValid.out);
        CHECK(doc && doc->get("checked")->intOr() == 1 && doc->get("valid")->intOr() == 1 && doc->get("invalid")->intOr() == 0);

        auto rMix = runJson({ "check", goodPath, badPath });
        CHECK(rMix.code == 1 && rMix.err.find(":3:1:") != std::string::npos);
        auto docMix = parseJson(rMix.out);
        CHECK(docMix && docMix->get("checked")->intOr() == 2 && docMix->get("valid")->intOr() == 1 && docMix->get("invalid")->intOr() == 1);
    }
    {
        auto rEq = runJson({ "diff", goodPath, otherPath });
        CHECK(rEq.code == 0);
        auto d = parseJson(rEq.out);
        CHECK(d && d->get("equal")->boolOr() == true && d->get("totalChanges")->intOr() == 0);

        // diff with "-" stdin vs file
        auto rStdinDiff = runJson({ "diff", "-", goodPath }, "{\"a\":2,\"b\":18446744073709551615}", false);
        CHECK(rStdinDiff.code == 1);
        auto dd = parseJson(rStdinDiff.out);
        CHECK(dd && dd->get("equal")->boolOr() == false && dd->get("totalChanges")->intOr() == 1);
    }
    {
        auto rPretty = runJson({ "pretty", goodPath, "--indent", "4", "--sort-keys", "--in-place" });
        CHECK(rPretty.code == 0 && rPretty.out.empty() && rPretty.err.empty());
        auto content = readFile(goodPath);
        CHECK(content && *content == "{\n    \"a\": 1.5,\n    \"b\": 18446744073709551615\n}\n");

        auto rSet = runJson({ "set", ".note", "hello world", goodPath, "--raw", "--in-place" });
        CHECK(rSet.code == 0);
        auto rSetNeg = runJson({ "set", ".neg", "-42", goodPath, "--in-place" });
        CHECK(rSetNeg.code == 0);
        auto rGetNeg = runJson({ "get", ".neg", goodPath });
        CHECK(rGetNeg.code == 0 && rGetNeg.out == "-42\n");
        auto rDelNeg = runJson({ "del", ".neg", goodPath, "--in-place" });
        CHECK(rDelNeg.code == 0);
        auto rGet = runJson({ "get", ".note", goodPath, "--raw" });
        CHECK(rGet.code == 0 && rGet.out == "hello world\n");

        auto rDel = runJson({ "del", ".note", goodPath, "--in-place" });
        CHECK(rDel.code == 0);
        auto rMissing = runJson({ "get", ".note", goodPath });
        CHECK(rMissing.code == 2);

        auto rCompact = runJson({ "compact", goodPath, "--in-place" });
        CHECK(rCompact.code == 0);
        auto compacted = readFile(goodPath);
        CHECK(compacted && *compacted == "{\"a\":1.5,\"b\":18446744073709551615}\n");
    }

    // Real subprocess end-to-end test: actual `forge` binary reading piped stdin (including Ctrl-Z
    // 0x1A test on Windows)
    {
        std::string program = testExecutablePath();
        program.erase(program.find_last_of("/\\") + 1);
#ifdef _WIN32
        program += "forge.exe";
#else
        program += "forge";
#endif
        std::string liveInput = "{\"host\":\"ok\",\"items\":[{\"v\":10},{\"v\":50}],\"big\":18446744073709551615}\n";
        auto child = runProcess(program, std::vector<std::string>{ "json", "get", ".items[?v > 20].v", "--first" }, liveInput);
        CHECK(child.has_value());
        if (child) {
            CHECK(child->exitCode == 0 && child->err.empty() && child->out == "50\n");
        }
        auto childShape = runProcess(program, std::vector<std::string>{ "json", "shape" }, liveInput);
        CHECK(childShape.has_value() && childShape->exitCode == 0);
        if (childShape) {
            auto sdoc = parseJson(childShape->out);
            CHECK(sdoc && sdoc->get("keyCount") && sdoc->get("keyCount")->intOr() == 3);
        }
#ifdef _WIN32
        // Live Windows output from `forge hardware` piped into `forge json`
        auto hw = runProcess(program, std::vector<std::string>{ "hardware", "storage" }, "");
        CHECK(hw.has_value() && hw->exitCode == 0);
        if (hw && hw->exitCode == 0) {
            auto piped = runProcess(program, std::vector<std::string>{ "json", "get", ".storage.status", "--raw" }, hw->out);
            CHECK(piped.has_value() && piped->exitCode == 0 && !piped->out.empty());
        }
#endif
    }

    removeAll(dir);
}
} // namespace

int runJsonTests()
{
    int before = checks, failedBefore = failures;
    jsonParserDetailedDiagnosticsAndNumRaw();
    jsonFormatCompactPrettyAndSortKeys();
    jsonQueryPathsWildcardsSlicesAndFilters();
    jsonShapeSummarizationAndCaps();
    jsonDiffSemanticAndLimit();
    jsonSetAndDelMutations();
    jsonCliAndEndToEndTests();
    std::fprintf(stderr, "json: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
