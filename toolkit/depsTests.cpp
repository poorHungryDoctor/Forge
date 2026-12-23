// Tests of deps.cpp, run by tests.cpp.
#include "tests.h"

// --- forge deps & forge impact tests ---

namespace {
struct DepsRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

DepsRunCapture runDepsCmd(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    DepsRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    cap.code = runDepsWithIo(std::span<const std::string_view>(args.begin(), args.size()), out, err, io);
    return cap;
}

DepsRunCapture runImpactCmd(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    DepsRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    cap.code = runImpactWithIo(std::span<const std::string_view>(args.begin(), args.size()), out, err, io);
    return cap;
}

DepsRunCapture runPlanForDeps(std::initializer_list<std::string_view> args, std::string stdinText)
{
    DepsRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = []() -> bool { return false; };
    cap.code = runPlanWithIo(std::span<const std::string_view>(args.begin(), args.size()), out, err, io);
    return cap;
}

void depsEnsureDir(const std::string& baseDir, std::string_view relDir)
{
    std::string cur = baseDir;
    if (!cur.empty() && (cur.back() == '/' || cur.back() == '\\'))
        cur.pop_back();
    std::size_t pos = 0;
    while (pos < relDir.size()) {
        std::size_t slash = relDir.find('/', pos);
        if (slash == std::string_view::npos)
            slash = relDir.size();
        std::string_view part = relDir.substr(pos, slash - pos);
        if (!part.empty()) {
            cur += "/";
            cur.append(part);
            std::error_code ec;
            if (!std::filesystem::exists(pathFromUtf8(cur), ec))
                makeDirectory(cur);
        }
        pos = (slash == relDir.size()) ? slash : slash + 1;
    }
}

void depsWriteFile(const std::string& baseDir, std::string_view relPath, std::string_view content)
{
    std::size_t slash = relPath.rfind('/');
    if (slash != std::string_view::npos)
        depsEnsureDir(baseDir, relPath.substr(0, slash));
    std::string full = baseDir;
    if (!full.empty() && full.back() != '/' && full.back() != '\\')
        full += "/";
    full.append(relPath);
    writeFixture(full, content);
}

const JsonValue* depsFindNode(const JsonValue& doc, std::string_view file)
{
    const JsonValue* nodes = doc.get("nodes");
    if (nodes == nullptr || !nodes->isArray())
        return nullptr;
    for (const JsonValue& n : nodes->arrVal) {
        if (n.get("file") != nullptr && n.get("file")->strOr() == file)
            return &n;
    }
    return nullptr;
}

bool depsArrayHas(const JsonValue* arr, std::string_view target)
{
    if (arr == nullptr || !arr->isArray())
        return false;
    for (const JsonValue& v : arr->arrVal) {
        if (v.isString() && v.strVal == target)
            return true;
    }
    return false;
}

void depsCppParserAndCompileCommands()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    depsWriteFile(dir, "include/api.h", "#pragma once\n#include <vector>\n");
    depsWriteFile(dir, "quote_inc/local_q.h", "#pragma once\n");
    depsWriteFile(dir, "sys_inc/vendor.hpp", "#pragma once\n");
    depsWriteFile(dir, "cli_inc/extra.h", "#pragma once\n");
    depsWriteFile(dir, "src/util.h", "#pragma once\n#include \"api.h\"\n");
    depsWriteFile(dir, "src/main.cpp",
                  "// #include \"fake_line_comment.h\"\n"
                  "/*\n"
                  " #include \"fake_block_comment.h\"\n"
                  "*/\n"
                  "const char* a = \"#include \\\"fake_str.h\\\"\";\n"
                  "const char* b = R\"tag(\n"
                  "#include \"fake_raw.h\"\n"
                  ")tag\";\n"
                  "int digits = 1'000;\n"
                  "#include \"util.h\"\n"
                  "#include \"local_q.h\"\n"
                  "  #  include <vendor.hpp>\n"
                  "#include \"extra.h\"\n"
                  "#include <iostream>\n"
                  "#include \"missing_local.h\"\n"
                  "#define HDR \"util.h\"\n"
                  "#include HDR\n");
    depsWriteFile(dir, "src/cl_unit.cpp", "#include \"api.h\"\n#include <vendor.hpp>\n");

    // compile_commands.json testing GCC/Clang (-I, -iquote, -isystem) and cl-style (/I, /imsvc)
    JsonWriter cc;
    cc.beginArray()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/main.cpp")
        .key("arguments")
        .beginArray()
        .string("clang++")
        .string("-Iinclude")
        .string("-iquote")
        .string("quote_inc")
        .string("-isystem")
        .string("sys_inc")
        .string("-c")
        .string("src/main.cpp")
        .endArray()
        .endObject()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/cl_unit.cpp")
        .key("arguments")
        .beginArray()
        .string("clang-cl.exe")
        .string("/Iinclude")
        .string("/imsvc")
        .string("sys_inc")
        .string("/c")
        .string("src/cl_unit.cpp")
        .endArray()
        .endObject()
        .endArray();
    depsWriteFile(dir, "compile_commands.json", cc.text() + "\n");

    auto res = runDepsCmd({ "--root", root, "-I", "cli_inc" });
    CHECK(res.code == 0 && res.err.empty());
    auto doc = parseJson(res.out);
    CHECK(doc.has_value());
    if (doc) {
        CHECK(doc->get("stats")->get("compileCommandsUsed")->boolOr());
        CHECK(doc->get("stats")->get("dynamicImports")->intOr() == 1);

        const JsonValue* mainNode = depsFindNode(*doc, "src/main.cpp");
        CHECK(mainNode != nullptr);
        if (mainNode != nullptr) {
            CHECK(mainNode->get("language")->strOr() == "cpp");
            CHECK(mainNode->get("compileUnit")->boolOr());
            CHECK(mainNode->get("role")->strOr() == "entry");
            const JsonValue* deps = mainNode->get("deps");
            CHECK(depsArrayHas(deps, "src/util.h"));
            CHECK(depsArrayHas(deps, "quote_inc/local_q.h"));
            CHECK(depsArrayHas(deps, "sys_inc/vendor.hpp"));
            CHECK(depsArrayHas(deps, "cli_inc/extra.h"));
            CHECK(deps->arrVal.size() == 4);
            CHECK(depsArrayHas(mainNode->get("external"), "iostream"));
            CHECK(mainNode->get("dynamicImports")->intOr() == 1);
            const JsonValue* unres = mainNode->get("unresolved");
            CHECK(unres != nullptr && unres->arrVal.size() == 1);
            if (unres != nullptr && unres->arrVal.size() == 1) {
                CHECK(unres->arrVal[0].get("specifier")->strOr() == "missing_local.h");
                CHECK(unres->arrVal[0].get("line")->intOr() == 15);
            }
        }

        const JsonValue* clNode = depsFindNode(*doc, "src/cl_unit.cpp");
        CHECK(clNode != nullptr && clNode->get("compileUnit")->boolOr());
        if (clNode != nullptr) {
            CHECK(depsArrayHas(clNode->get("deps"), "include/api.h"));
            CHECK(depsArrayHas(clNode->get("deps"), "sys_inc/vendor.hpp"));
        }

        // include/api.h is shared by src/util.h and src/cl_unit.cpp -> fanIn 2 in sharedFiles
        const JsonValue* shared = doc->get("sharedFiles");
        CHECK(shared != nullptr && !shared->arrVal.empty());
        bool foundApiShared = false;
        if (shared != nullptr) {
            for (const JsonValue& sh : shared->arrVal) {
                if (sh.get("file")->strOr() == "include/api.h" && sh.get("fanIn")->intOr() == 2)
                    foundApiShared = true;
            }
        }
        CHECK(foundApiShared);
    }

    // --no-compile-commands disables compile_commands.json usage
    auto noDb = runDepsCmd({ "--root", root, "--no-compile-commands" });
    auto noDbDoc = parseJson(noDb.out);
    CHECK(noDb.code == 0 && noDbDoc && !noDbDoc->get("stats")->get("compileCommandsUsed")->boolOr());

    // Also verify "command" string fallback in compile_commands.json
    JsonWriter ccStr;
    ccStr.beginArray()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/main.cpp")
        .key("command")
        .string("clang++ -Iinclude -iquote quote_inc -isystem sys_inc -c src/main.cpp")
        .endObject()
        .endArray();
    depsWriteFile(dir, "cc_cmd.json", ccStr.text() + "\n");
    auto cmdRes = runDepsCmd({ "--root", root, "--compile-commands", "cc_cmd.json" });
    auto cmdDoc = parseJson(cmdRes.out);
    CHECK(cmdRes.code == 0 && cmdDoc && cmdDoc->get("stats")->get("compileCommandsUsed")->boolOr());
    if (cmdDoc) {
        const JsonValue* mainNode = depsFindNode(*cmdDoc, "src/main.cpp");
        CHECK(mainNode != nullptr && depsArrayHas(mainNode->get("deps"), "quote_inc/local_q.h"));
    }

    // A relative "directory" is relative to the database file's directory (here build/), not the
    // working directory.
    depsWriteFile(dir, "build/relative.json",
                  R"([{"directory": "..", "file": "src/cl_unit.cpp", "arguments": ["clang++", "-Iinclude", "-c", "src/cl_unit.cpp"]}])"
                  "\n");
    auto relative = runDepsCmd({ "--root", root, "--compile-commands", "build/relative.json" });
    auto relativeDoc = parseJson(relative.out);
    CHECK(relative.code == 0 && relativeDoc);
    if (relativeDoc) {
        const JsonValue* clNode = depsFindNode(*relativeDoc, "src/cl_unit.cpp");
        CHECK(clNode != nullptr && clNode->get("compileUnit")->boolOr());
        CHECK(clNode != nullptr && depsArrayHas(clNode->get("deps"), "include/api.h"));
    }

    removeAll(dir);
}

void depsJsTsParserAndTsconfig()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    // JSONC tsconfig.json with // comments, /* */ comments, trailing commas, baseUrl, and paths
    depsWriteFile(dir, "tsconfig.json",
                  "{\n"
                  "  // JSONC line comment\n"
                  "  \"compilerOptions\": {\n"
                  "    /* block comment */\n"
                  "    \"baseUrl\": \"./src\",\n"
                  "    \"paths\": {\n"
                  "      \"@core/*\": [\"core/*\"],\n"
                  "      \"@exact\": [\"utils/index.ts\"],\n"
                  "    },\n"
                  "  },\n"
                  "}\n");

    depsWriteFile(dir, "src/core/math.ts", "export const add = (a: number, b: number) => a + b;\n");
    depsWriteFile(dir, "src/utils/index.ts", "export const util = () => 1;\n");
    depsWriteFile(dir, "src/side.js", "globalThis.ready = true;\n");
    depsWriteFile(dir, "src/lazy.tsx", "export const Lazy = () => null;\n");
    depsWriteFile(dir, "src/baseMod.ts", "export const baseVal = 42;\n");
    depsWriteFile(dir, "src/reexp.ts",
                  "export { add } from '@core/math';\n"
                  "export type { Foo } from './types';\n");
    depsWriteFile(dir, "src/types.d.ts", "export interface Foo { x: number; }\n");
    depsWriteFile(dir, "src/app.ts",
                  "// import './fake_comment'\n"
                  "/* require('./fake_block') */\n"
                  "const s1 = \"import './fake_str'\";\n"
                  "const r = /import 'fake_regex'/;\n"
                  "const tmpl = `hello ${1 + 2} import './fake_tmpl'`;\n"
                  "import { add } from '@core/math';\n"
                  "import type { Foo } from './types';\n"
                  "import './side';\n"
                  "import { util } from '@exact';\n"
                  "import { baseVal } from 'baseMod';\n"
                  "import { add as add2 } from './core/math.js';\n" // NodeNext .js -> .ts
                  "import React from 'react';\n"
                  "const cjs = require('./utils');\n"
                  "obj.require('./not_cjs');\n"
                  "const p1 = import('./lazy');\n"
                  "const p2 = import(dynamicName);\n"
                  "import './missing_rel';\n");

    auto res = runDepsCmd({ "--root", root });
    CHECK(res.code == 0 && res.err.empty());
    auto doc = parseJson(res.out);
    CHECK(doc.has_value());
    if (doc) {
        CHECK(doc->get("stats")->get("tsconfigUsed")->boolOr());
        const JsonValue* app = depsFindNode(*doc, "src/app.ts");
        CHECK(app != nullptr);
        if (app != nullptr) {
            const JsonValue* deps = app->get("deps");
            CHECK(depsArrayHas(deps, "src/core/math.ts"));
            CHECK(depsArrayHas(deps, "src/types.d.ts"));
            CHECK(depsArrayHas(deps, "src/side.js"));
            CHECK(depsArrayHas(deps, "src/utils/index.ts"));
            CHECK(depsArrayHas(deps, "src/baseMod.ts"));
            CHECK(depsArrayHas(deps, "src/lazy.tsx"));
            CHECK(deps->arrVal.size() == 6);
            CHECK(depsArrayHas(app->get("external"), "react"));
            CHECK(app->get("dynamicImports")->intOr() == 1);
            CHECK(app->get("unresolved")->arrVal.size() == 1);
            if (app->get("unresolved")->arrVal.size() == 1)
                CHECK(app->get("unresolved")->arrVal[0].get("specifier")->strOr() == "./missing_rel");
        }
        const JsonValue* typesNode = depsFindNode(*doc, "src/types.d.ts");
        CHECK(typesNode != nullptr && typesNode->get("role")->strOr() == "header");

        const JsonValue* reexp = depsFindNode(*doc, "src/reexp.ts");
        CHECK(reexp != nullptr && depsArrayHas(reexp->get("deps"), "src/core/math.ts") &&
              depsArrayHas(reexp->get("deps"), "src/types.d.ts"));
    }

    removeAll(dir);
}

void depsPythonParserAndResolution()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    depsWriteFile(dir, "src/pkg/__init__.py", "VERSION = '1.0'\n");
    depsWriteFile(dir, "src/pkg/core.py", "def run(): pass\n");
    depsWriteFile(dir, "src/pkg/helper.py", "def help_fn(): pass\n");
    depsWriteFile(dir, "src/pkg/sub/__init__.py", "");
    depsWriteFile(dir, "src/pkg/sub/worker.py",
                  "# import fake_comment\n"
                  "\"\"\"\n"
                  "import fake_docstring\n"
                  "from .fake_doc import x\n"
                  "\"\"\"\n"
                  "import os, sys as system\n"
                  "import extra_mod\n"
                  "from .. import (\n"
                  "    core,\n"
                  "    helper as h,\n"
                  ")\n"
                  "from .missing_rel import nope\n"
                  "import importlib\n"
                  "m1 = importlib.import_module('pkg.core')\n"
                  "m2 = __import__('os')\n");
    depsWriteFile(dir, "extra_py/extra_mod.py", "X = 1\n");
    depsWriteFile(dir, "tests/test_worker.py",
                  "from pkg.sub import worker\n"
                  "from pkg import core\n");

    auto res = runDepsCmd({ "--root", root, "--python-path", "extra_py" });
    CHECK(res.code == 0 && res.err.empty());
    auto doc = parseJson(res.out);
    CHECK(doc.has_value());
    if (doc) {
        const JsonValue* worker = depsFindNode(*doc, "src/pkg/sub/worker.py");
        CHECK(worker != nullptr);
        if (worker != nullptr) {
            CHECK(worker->get("language")->strOr() == "python");
            const JsonValue* deps = worker->get("deps");
            CHECK(depsArrayHas(deps, "src/pkg/core.py"));
            CHECK(depsArrayHas(deps, "src/pkg/helper.py"));
            CHECK(depsArrayHas(deps, "extra_py/extra_mod.py"));
            CHECK(deps->arrVal.size() == 3);
            CHECK(depsArrayHas(worker->get("external"), "os"));
            CHECK(depsArrayHas(worker->get("external"), "sys"));
            CHECK(depsArrayHas(worker->get("external"), "importlib"));
            CHECK(worker->get("dynamicImports")->intOr() == 2);
            CHECK(worker->get("unresolved")->arrVal.size() == 1);
            if (worker->get("unresolved")->arrVal.size() == 1)
                CHECK(worker->get("unresolved")->arrVal[0].get("specifier")->strOr() == ".missing_rel");
        }
        const JsonValue* testNode = depsFindNode(*doc, "tests/test_worker.py");
        CHECK(testNode != nullptr && testNode->get("role")->strOr() == "test" &&
              depsArrayHas(testNode->get("deps"), "src/pkg/sub/worker.py") &&
              depsArrayHas(testNode->get("deps"), "src/pkg/core.py"));
    }

    removeAll(dir);
}

void depsCyclesIgnoreFocusAndDeterminism()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    // 3-node SCC {a.h, b.h, c.h} with shortcut a->b->a (shortest cycle has length 2, not 3) plus
    // self-loop self.h -> self.h, plus linear leaf.cpp -> a.h, plus ignored file
    depsWriteFile(dir, ".gitignore", "ignored_dir/\n*.gen.h\n");
    depsWriteFile(dir, "ignored_dir/skip.cpp", "#include \"../a.h\"\n");
    depsWriteFile(dir, "auto.gen.h", "#pragma once\n");
    depsWriteFile(dir, "a.h", "#include \"b.h\"\n");
    depsWriteFile(dir, "b.h", "#include \"a.h\"\n#include \"c.h\"\n");
    depsWriteFile(dir, "c.h", "#include \"a.h\"\n");
    depsWriteFile(dir, "self.h", "#include \"self.h\"\n");
    depsWriteFile(dir, "leaf.cpp", "#include \"a.h\"\n");

    // 1. Default honors .gitignore and finds 2 cycles; --fail-on-cycle exits 1
    auto res = runDepsCmd({ "--root", root, "--fail-on-cycle" });
    CHECK(res.code == 1);
    auto doc = parseJson(res.out);
    CHECK(doc.has_value());
    if (doc) {
        CHECK(depsFindNode(*doc, "ignored_dir/skip.cpp") == nullptr);
        CHECK(depsFindNode(*doc, "auto.gen.h") == nullptr);
        const JsonValue* cycles = doc->get("cycles");
        CHECK(cycles != nullptr && cycles->arrVal.size() == 2);
        if (cycles != nullptr && cycles->arrVal.size() == 2) {
            // Cycle 0: {a.h, b.h, c.h}, shortest witness is a.h -> b.h -> a.h
            const JsonValue& c0 = cycles->arrVal[0];
            CHECK(c0.get("shortestInScc")->boolOr());
            CHECK(c0.get("nodes")->arrVal.size() == 3);
            const JsonValue* w0 = c0.get("cycle");
            CHECK(w0->arrVal.size() == 3 && w0->arrVal[0].strOr() == "a.h" &&
                  w0->arrVal[1].strOr() == "b.h" && w0->arrVal[2].strOr() == "a.h");
            // Cycle 1: self.h -> self.h
            const JsonValue& c1 = cycles->arrVal[1];
            const JsonValue* w1 = c1.get("cycle");
            CHECK(w1->arrVal.size() == 2 && w1->arrVal[0].strOr() == "self.h" && w1->arrVal[1].strOr() == "self.h");
        }
    }

    // 2. --no-ignore includes ignored files
    auto noIg = runDepsCmd({ "--root", root, "--no-ignore" });
    auto noIgDoc = parseJson(noIg.out);
    CHECK(noIg.code == 0 && noIgDoc && depsFindNode(*noIgDoc, "ignored_dir/skip.cpp") != nullptr &&
          depsFindNode(*noIgDoc, "auto.gen.h") != nullptr);

    // 3. --of with --depth 1 restricts subgraph accurately
    auto focused = runDepsCmd({ "--root", root, "--of", "leaf.cpp", "--depth", "1" });
    auto focDoc = parseJson(focused.out);
    CHECK(focused.code == 0 && focDoc && focDoc->get("summary")->get("nodes")->intOr() == 2 &&
          depsFindNode(*focDoc, "leaf.cpp") != nullptr && depsFindNode(*focDoc, "a.h") != nullptr &&
          depsFindNode(*focDoc, "b.h") == nullptr);

    // 4. --rdeps-of a.h finds leaf.cpp, b.h, c.h
    auto rdepsFoc = runDepsCmd({ "--root", root, "--rdeps-of", "a.h", "--depth", "1" });
    auto rdepsDoc = parseJson(rdepsFoc.out);
    CHECK(rdepsFoc.code == 0 && rdepsDoc && depsFindNode(*rdepsDoc, "leaf.cpp") != nullptr &&
          depsFindNode(*rdepsDoc, "b.h") != nullptr && depsFindNode(*rdepsDoc, "c.h") != nullptr &&
          depsFindNode(*rdepsDoc, "self.h") == nullptr);

    // 5. Thread-count determinism (--jobs 1 == -j 4)
    auto t1 = runDepsCmd({ "--root", root, "--jobs", "1" });
    auto t4 = runDepsCmd({ "--root", root, "-j", "4" });
    CHECK(t1.code == 0 && t4.code == 0 && t1.out == t4.out);

    removeAll(dir);
}

void impactBlastRadiusGitAndEmitPlan()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    // Graph:
    //   core.h <- mid.cpp <- app.cpp (entry/compileUnit)
    //   core.h <- helper.cpp <- tests/app_test.cpp (test)
    //   mid.cpp <- tests/app_test.cpp (test)
    //   unrelated.cpp (not impacted)
    //   README.md (outsideGraph)
    depsWriteFile(dir, "src/core.h", "#pragma once\nint coreVal();\n");
    depsWriteFile(dir, "src/mid.h", "#pragma once\n#include \"core.h\"\n");
    depsWriteFile(dir, "src/mid.cpp", "#include \"mid.h\"\n");
    depsWriteFile(dir, "src/app.cpp", "#include \"mid.h\"\nint main() { return 0; }\n");
    depsWriteFile(dir, "src/helper.cpp", "#include \"core.h\"\n");
    depsWriteFile(dir, "tests/app_test.cpp", "#include \"../src/mid.h\"\n#include \"../src/helper.cpp\"\n");
    depsWriteFile(dir, "src/unrelated.cpp", "int ok() { return 1; }\n");
    depsWriteFile(dir, "README.md", "# Docs\n");

    JsonWriter cc;
    cc.beginArray()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/app.cpp")
        .key("arguments")
        .beginArray()
        .string("clang++")
        .string("-c")
        .string("src/app.cpp")
        .endArray()
        .endObject()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/unrelated.cpp")
        .key("arguments")
        .beginArray()
        .string("clang++")
        .string("-c")
        .string("src/unrelated.cpp")
        .endArray()
        .endObject()
        .endArray();
    depsWriteFile(dir, "compile_commands.json", cc.text() + "\n");

    // 1. Direct vs transitive blast radius, exact via witness, outsideGraph, affectedTests/Targets
    {
        auto res = runImpactCmd({ "--root", root, "src/core.h", "README.md" });
        CHECK(res.code == 0 && res.err.empty());
        auto doc = parseJson(res.out);
        CHECK(doc.has_value());
        if (doc) {
            CHECK(doc->get("source")->strOr() == "paths");
            CHECK(depsArrayHas(doc->get("changed"), "src/core.h"));
            CHECK(depsArrayHas(doc->get("outsideGraph"), "README.md"));
            // Direct dependents of core.h: src/helper.cpp, src/mid.h
            const JsonValue* direct = doc->get("directlyAffected");
            CHECK(direct != nullptr && direct->arrVal.size() == 2);
            // Transitive dependents: src/app.cpp (d=2), src/mid.cpp (d=2), tests/app_test.cpp (d=2)
            const JsonValue* trans = doc->get("transitivelyAffected");
            CHECK(trans != nullptr && trans->arrVal.size() == 3);
            // Verify shortest via witness for src/app.cpp: [src/core.h, src/mid.h, src/app.cpp]
            bool checkedAppVia = false;
            if (trans != nullptr) {
                for (const JsonValue& e : trans->arrVal) {
                    if (e.get("file")->strOr() == "src/app.cpp") {
                        const JsonValue* via = e.get("via");
                        CHECK(e.get("distance")->intOr() == 2 && via->arrVal.size() == 3 &&
                              via->arrVal[0].strOr() == "src/core.h" &&
                              via->arrVal[1].strOr() == "src/mid.h" &&
                              via->arrVal[2].strOr() == "src/app.cpp");
                        checkedAppVia = true;
                    }
                }
            }
            CHECK(checkedAppVia);
            CHECK(depsArrayHas(doc->get("affectedTests"), "tests/app_test.cpp"));
            CHECK(depsArrayHas(doc->get("affectedTargets"), "src/app.cpp"));
            CHECK(!depsArrayHas(doc->get("affectedTargets"), "src/unrelated.cpp"));
            CHECK(doc->get("summary")->get("totalImpacted")->intOr() == 6);
            CHECK(doc->get("summary")->get("totalNodes")->intOr() == 7);
            CHECK(!doc->get("truncated")->boolOr(true));
        }
    }

    // 2. --depth 1 stops at direct dependents; --top 1 truncates display while keeping summary exact
    {
        auto d1 = runImpactCmd({ "--root", root, "--depth", "1", "src/core.h" });
        auto d1Doc = parseJson(d1.out);
        CHECK(d1.code == 0 && d1Doc && d1Doc->get("directlyAffected")->arrVal.size() == 2 &&
              d1Doc->get("transitivelyAffected")->arrVal.empty());

        auto lim = runImpactCmd({ "--root", root, "--top", "1", "src/core.h" });
        auto limDoc = parseJson(lim.out);
        CHECK(lim.code == 0 && limDoc && limDoc->get("truncated")->boolOr() &&
              limDoc->get("directlyAffected")->arrVal.size() == 1 &&
              limDoc->get("transitivelyAffected")->arrVal.empty() &&
              limDoc->get("summary")->get("totalAffected")->intOr() == 5);
    }

    // 3. --stdin and TTY guard
    {
        auto tty = runImpactCmd({ "--root", root, "--stdin" }, "", true);
        CHECK(tty.code == 2 && tty.out.empty() && tty.err.find("terminal") != std::string::npos);

        auto piped = runImpactCmd({ "--root", root, "--stdin" }, "src/core.h\nREADME.md\n", false);
        auto pDoc = parseJson(piped.out);
        CHECK(piped.code == 0 && pDoc && pDoc->get("source")->strOr() == "stdin" &&
              depsArrayHas(pDoc->get("changed"), "src/core.h") &&
              depsArrayHas(pDoc->get("outsideGraph"), "README.md"));
    }

    // 4. Real git repo: --diff (unstaged + staged + untracked) and --base HEAD~1
    {
        makeRepository(root, { "src/core.h", "src/mid.h", "src/mid.cpp", "src/app.cpp", "src/helper.cpp", "tests/app_test.cpp", "src/unrelated.cpp", "README.md", "compile_commands.json" },
                       "init", __LINE__);
        // Commit 2 modifies src/unrelated.cpp
        depsWriteFile(dir, "src/unrelated.cpp", "int ok() { return 2; }\n");
        commitFiles(root, { "src/unrelated.cpp" }, "edit unrelated", __LINE__);

        // Verify --base HEAD~1 sees src/unrelated.cpp
        auto baseRes = runImpactCmd({ "--root", root, "--base", "HEAD~1" });
        auto baseDoc = parseJson(baseRes.out);
        CHECK(baseRes.code == 0 && baseDoc && baseDoc->get("source")->strOr() == "base" &&
              depsArrayHas(baseDoc->get("changed"), "src/unrelated.cpp") &&
              !depsArrayHas(baseDoc->get("changed"), "src/core.h"));

        // Working tree edits: modify src/core.h (unstaged), stage README.md, add untracked
        // src/new_mod.cpp
        depsWriteFile(dir, "src/core.h", "#pragma once\nint coreVal(); // edited\n");
        depsWriteFile(dir, "README.md", "# Updated Docs\n");
        runGit(root, { "-c", "core.autocrlf=false", "add", "README.md" }, __LINE__);
        depsWriteFile(dir, "src/new_mod.cpp", "#include \"core.h\"\n");

        auto diffRes = runImpactCmd({ "--root", root, "--diff" });
        auto diffDoc = parseJson(diffRes.out);
        CHECK(diffRes.code == 0 && diffDoc && diffDoc->get("source")->strOr() == "diff" &&
              depsArrayHas(diffDoc->get("changed"), "src/core.h") &&
              depsArrayHas(diffDoc->get("changed"), "src/new_mod.cpp") &&
              depsArrayHas(diffDoc->get("outsideGraph"), "README.md") &&
              depsArrayHas(diffDoc->get("affectedTests"), "tests/app_test.cpp"));

        // Default mode (no paths, no --diff) runs --diff automatically
        auto defRes = runImpactCmd({ "--root", root });
        CHECK(defRes.code == 0 && defRes.out == diffRes.out);
    }

    // 5. --emit-plan interoperability with forge plan (check, waves, schedule)
    {
        // Emit impact plan and validate through forge plan check, waves, and schedule
        auto impPlan = runImpactCmd({ "--root", root, "--emit-plan", "--lock-shared", "src/core.h" });
        CHECK(impPlan.code == 0 && impPlan.err.empty());
        auto chk = runPlanForDeps({ "check" }, impPlan.out);
        auto chkDoc = parseJson(chk.out);
        CHECK(chk.code == 0 && chkDoc && chkDoc->get("valid")->boolOr());

        auto wav = runPlanForDeps({ "waves" }, impPlan.out);
        auto wavDoc = parseJson(wav.out);
        CHECK(wav.code == 0 && wavDoc && wavDoc->get("waves")->arrVal.size() >= 2);
        // Bottom-up: src/core.h must be in wave 0 (ready first before dependents)
        if (wavDoc)
            CHECK(depsArrayHas(wavDoc->get("ready"), "src/core.h"));

        auto sch = runPlanForDeps({ "schedule", "--jobs", "2" }, impPlan.out);
        auto schDoc = parseJson(sch.out);
        CHECK(sch.code == 0 && schDoc && schDoc->get("status")->strOr() == "optimal");

        // Also test forge deps --emit-plan with a cycle (SCC collapsed) + --strict-acyclic +
        // --group-by dir
        depsWriteFile(dir, "cyc/x.h", "#include \"y.h\"\n");
        depsWriteFile(dir, "cyc/y.h", "#include \"x.h\"\n");
        depsWriteFile(dir, "cyc/user.cpp", "#include \"x.h\"\n");

        auto depsPlan = runDepsCmd({ "--root", root, "--emit-plan" });
        CHECK(depsPlan.code == 0 && depsPlan.err.empty());
        auto dChk = runPlanForDeps({ "check" }, depsPlan.out);
        auto dChkDoc = parseJson(dChk.out);
        CHECK(dChk.code == 0 && dChkDoc && dChkDoc->get("valid")->boolOr());
        // Collapsed SCC task ID should start with "scc:cyc/x.h"
        CHECK(depsPlan.out.find("\"scc:cyc/x.h\"") != std::string::npos);

        auto strictPlan = runDepsCmd({ "--root", root, "--emit-plan", "--strict-acyclic" });
        CHECK(strictPlan.code == 1 && strictPlan.out.empty() && strictPlan.err.find("cycle") != std::string::npos);

        auto dirPlan = runDepsCmd({ "--root", root, "--emit-plan", "--group-by", "dir", "--direction", "top-down" });
        CHECK(dirPlan.code == 0 && dirPlan.err.empty());
        auto dirChk = runPlanForDeps({ "check" }, dirPlan.out);
        CHECK(dirChk.code == 0 && parseJson(dirChk.out)->get("valid")->boolOr());
    }

    // 6. --text, --mermaid, --help, and CLI error handling
    {
        auto dHelp = runDepsCmd({ "--help" });
        CHECK(dHelp.code == 0 && dHelp.err.empty() && dHelp.out.starts_with("usage: forge deps"));
        auto iHelp = runImpactCmd({ "--help" });
        CHECK(iHelp.code == 0 && iHelp.err.empty() && iHelp.out.starts_with("usage: forge impact"));

        auto dText = runDepsCmd({ "--root", root, "--text" });
        CHECK(dText.code == 0 && dText.out.find("forge deps") != std::string::npos &&
              dText.out.find("Cycles:") != std::string::npos);
        auto dMer = runDepsCmd({ "--root", root, "--mermaid" });
        CHECK(dMer.code == 0 && dMer.out.starts_with("graph TD\n") && dMer.out.find(" --> ") != std::string::npos);

        auto iText = runImpactCmd({ "--root", root, "--text", "src/core.h" });
        CHECK(iText.code == 0 && iText.out.find("forge impact") != std::string::npos &&
              iText.out.find("Affected Tests:") != std::string::npos);
        auto iMer = runImpactCmd({ "--root", root, "--mermaid", "src/core.h" });
        CHECK(iMer.code == 0 && iMer.out.starts_with("graph TD\n") &&
              iMer.out.find("classDef changed") != std::string::npos);

        // CLI errors -> exit 2, empty stdout, named stderr
        CHECK(runDepsCmd({ "--bogus" }).code == 2);
        CHECK(runDepsCmd({ "--lang", "cobol" }).code == 2);
        CHECK(runDepsCmd({ "--text", "--mermaid" }).code == 2);
        CHECK(runDepsCmd({ "--direction", "sideways" }).code == 2);
        CHECK(runDepsCmd({ "--group-by", "module" }).code == 2);
        CHECK(runImpactCmd({ "--bogus" }).code == 2);
        CHECK(runImpactCmd({ "--diff", "--base", "HEAD" }).code == 2);
        CHECK(runImpactCmd({ "--diff", "src/core.h" }).code == 2);
        CHECK(runImpactCmd({ "--stdin", "src/core.h" }).code == 2);

        // Bad root -> exit 1
        auto badRoot = runDepsCmd({ "--root", root + "/does_not_exist_xyz" });
        CHECK(badRoot.code == 1 && badRoot.out.empty() && badRoot.err.find("does not exist") != std::string::npos);
        auto badImpactRoot = runImpactCmd({ "--root", root + "/does_not_exist_xyz", "a.cpp" });
        CHECK(badImpactRoot.code == 1 && badImpactRoot.out.empty());
    }

    removeAll(dir);
}

// --- forge deps --dsm ---

// Every eigenvalue of the symmetric n-by-n row-major matrix `a`, ascending, by cyclic Jacobi
// rotations (Golub and Van Loan, "Matrix Computations", section 8.5) until the off-diagonal
// Frobenius norm is below 1e-14 of the matrix's; each eigenvalue is then within that of a diagonal
// entry (Weyl). The independent reference for the Lanczos solver.
std::vector<double> jacobiEigenvalues(std::vector<double> a, std::size_t n)
{
    auto at = [&](std::size_t i, std::size_t j) -> double& { return a[i * n + j]; };
    double total = 0;
    for (double x : a)
        total += x * x;
    for (int sweep = 0; sweep < 100; ++sweep) {
        double off = 0;
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t j = 0; j < n; ++j)
                off += i == j ? 0.0 : at(i, j) * at(i, j);
        if (off <= 1e-28 * total)
            break;
        for (std::size_t p = 0; p + 1 < n; ++p) {
            for (std::size_t q = p + 1; q < n; ++q) {
                const double apq = at(p, q);
                if (apq == 0)
                    continue;
                const double theta = (at(q, q) - at(p, p)) / (2 * apq);
                const double t = (theta >= 0 ? 1.0 : -1.0) / (std::fabs(theta) + std::sqrt(theta * theta + 1));
                const double c = 1 / std::sqrt(t * t + 1);
                const double s = t * c;
                for (std::size_t k = 0; k < n; ++k) {
                    const double kp = at(k, p), kq = at(k, q);
                    at(k, p) = c * kp - s * kq;
                    at(k, q) = s * kp + c * kq;
                }
                for (std::size_t k = 0; k < n; ++k) {
                    const double pk = at(p, k), qk = at(q, k);
                    at(p, k) = c * pk - s * qk;
                    at(q, k) = s * pk + c * qk;
                }
            }
        }
    }
    std::vector<double> values(n);
    for (std::size_t i = 0; i < n; ++i)
        values[i] = at(i, i);
    std::sort(values.begin(), values.end());
    return values;
}

// The normalized Laplacian I - D^-1/2 A D^-1/2 of a connected graph as a dense row-major matrix.
std::vector<double> denseNormalizedLaplacian(std::size_t n, const std::vector<UndirectedEdge>& edges)
{
    std::vector<double> a(n * n, 0.0), degree(n, 0.0);
    for (const UndirectedEdge& e : edges) {
        a[e.a * n + e.b] += e.weight;
        a[e.b * n + e.a] += e.weight;
        degree[e.a] += e.weight;
        degree[e.b] += e.weight;
    }
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[i * n + j] = (i == j ? 1.0 : 0.0) - a[i * n + j] / std::sqrt(degree[i] * degree[j]);
    return a;
}

std::vector<std::uint64_t> dsmSeeds(std::size_t n)
{
    std::vector<std::uint64_t> seeds(n);
    for (std::size_t i = 0; i < n; ++i)
        seeds[i] = fnv1a64(std::to_string(i));
    return seeds;
}

double dsmWorstEigenvalueError = 0;

// Checks Lanczos' smallest `count` eigenvalues of the graph against `expected` (ascending, at least
// count of them): every residual within dsmResidualTolerance, and every value within
// sqrt(count) * dsmResidualTolerance of its expected value (Kahan's bound for count orthonormal Ritz
// pairs: ||R||_2 <= ||R||_F <= sqrt(count) * max residual).
void checkLaplacianSpectrum(std::size_t n, const std::vector<UndirectedEdge>& edges, std::vector<double> expected,
                            std::size_t count, int line)
{
    std::sort(expected.begin(), expected.end());
    auto got = smallestLaplacianEigenpairs(n, edges, dsmSeeds(n), count);
    const std::size_t want = std::min(count, n);
    if (!got || got->pairs.size() != want) {
        check(false, got ? "spectrum size" : got.error().c_str(), __FILE__, line);
        return;
    }
    const double bound = std::sqrt(static_cast<double>(want)) * dsmResidualTolerance;
    double worst = 0;
    for (std::size_t i = 0; i < want; ++i) {
        worst = std::max(worst, std::fabs(got->pairs[i].value - expected[i]));
        check(got->pairs[i].residual <= dsmResidualTolerance, "residual within tolerance", __FILE__, line);
    }
    dsmWorstEigenvalueError = std::max(dsmWorstEigenvalueError, worst);
    check(worst <= bound, "eigenvalues match the expected spectrum", __FILE__, line);
}

// Spectra derived by hand (Chung, "Spectral Graph Theory", examples 1.1 to 1.5), j = 0..n-1:
//   path P_n                1 - cos(pi j / (n - 1))
//   cycle C_n               1 - cos(2 pi j / n), each nonzero value but j = n/2 twice
//   complete K_n            0, and n/(n - 1) n - 1 times
//   star with n - 1 leaves  0, 1 n - 2 times, 2
// The multiple eigenvalues check that locking restarts find every copy.
void dsmKnownSpectra()
{
    const double pi = std::acos(-1.0);
    auto path = [](std::size_t n) {
        std::vector<UndirectedEdge> e;
        for (std::size_t i = 0; i + 1 < n; ++i)
            e.push_back({ i, i + 1, 1.0 });
        return e;
    };
    auto pathSpectrum = [&](std::size_t n) {
        std::vector<double> v;
        for (std::size_t j = 0; j < n; ++j)
            v.push_back(1 - std::cos(pi * static_cast<double>(j) / static_cast<double>(n - 1)));
        return v;
    };
    for (std::size_t n : { 2, 3, 12 })
        checkLaplacianSpectrum(n, path(n), pathSpectrum(n), n, __LINE__);
    checkLaplacianSpectrum(200, path(200), pathSpectrum(200), dsmEigenvalueCount, __LINE__);

    auto cycle = [&](std::size_t n) {
        auto e = path(n);
        e.push_back({ n - 1, 0, 1.0 });
        return e;
    };
    auto cycleSpectrum = [&](std::size_t n) {
        std::vector<double> v;
        for (std::size_t j = 0; j < n; ++j)
            v.push_back(1 - std::cos(2 * pi * static_cast<double>(j) / static_cast<double>(n)));
        return v;
    };
    checkLaplacianSpectrum(12, cycle(12), cycleSpectrum(12), 12, __LINE__);
    checkLaplacianSpectrum(101, cycle(101), cycleSpectrum(101), dsmEigenvalueCount, __LINE__);

    auto complete = [](std::size_t n) {
        std::vector<UndirectedEdge> e;
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t j = i + 1; j < n; ++j)
                e.push_back({ i, j, 1.0 });
        return e;
    };
    auto completeSpectrum = [](std::size_t n) {
        std::vector<double> v(n, static_cast<double>(n) / static_cast<double>(n - 1));
        v[0] = 0;
        return v;
    };
    checkLaplacianSpectrum(10, complete(10), completeSpectrum(10), 10, __LINE__);
    checkLaplacianSpectrum(40, complete(40), completeSpectrum(40), dsmEigenvalueCount, __LINE__);

    auto star = [](std::size_t n) {
        std::vector<UndirectedEdge> e;
        for (std::size_t i = 1; i < n; ++i)
            e.push_back({ 0, i, 1.0 });
        return e;
    };
    auto starSpectrum = [](std::size_t n) {
        std::vector<double> v(n, 1.0);
        v[0] = 0;
        v[n - 1] = 2;
        return v;
    };
    checkLaplacianSpectrum(9, star(9), starSpectrum(9), 9, __LINE__);
    checkLaplacianSpectrum(60, star(60), starSpectrum(60), dsmEigenvalueCount, __LINE__);

    // The reference itself on a hand-derived spectrum, so a broken Jacobi cannot pass the next
    // test.
    const auto pathByJacobi = jacobiEigenvalues(denseNormalizedLaplacian(7, path(7)), 7);
    const auto pathExact = pathSpectrum(7);
    double jacobiError = 0;
    for (std::size_t i = 0; i < 7; ++i)
        jacobiError = std::max(jacobiError, std::fabs(pathByJacobi[i] - pathExact[i]));
    CHECK(jacobiError <= 1e-13);

    // Errors: disconnected, self-loop, bad weight.
    CHECK(!smallestLaplacianEigenpairs(4, path(2), dsmSeeds(4), 4));
    std::vector<UndirectedEdge> loop{ { 0, 1, 1.0 }, { 1, 1, 1.0 } };
    CHECK(!smallestLaplacianEigenpairs(2, loop, dsmSeeds(2), 2));
    std::vector<UndirectedEdge> negative{ { 0, 1, -1.0 } };
    CHECK(!smallestLaplacianEigenpairs(2, negative, dsmSeeds(2), 2));
}

// A connected random graph on n nodes: a random spanning tree plus `extra` random edges, weights
// 1..3, from the raw output of a seeded engine (no library distribution, so every platform builds
// the same).
std::vector<UndirectedEdge> randomConnectedGraph(std::mt19937_64& rng, std::size_t n, std::size_t extra)
{
    std::vector<UndirectedEdge> edges;
    for (std::size_t i = 1; i < n; ++i)
        edges.push_back({ static_cast<std::size_t>(rng() % i), i, static_cast<double>(1 + rng() % 3) });
    for (std::size_t e = 0; e < extra && n > 1; ++e) {
        std::size_t a = static_cast<std::size_t>(rng() % n), b = static_cast<std::size_t>(rng() % n);
        if (a != b)
            edges.push_back({ a, b, static_cast<double>(1 + rng() % 3) });
    }
    return edges;
}

// A random graph of `clusters` dense clusters of 6 to 9 nodes, numbered cluster by cluster (a path
// through each, the other pairs with probability 3/4, weights 1..3) joined by a random tree of
// single bridges and 5 more bridges. Its `clusters` smallest eigenvalues sit far below the rest, so
// Lanczos converges long before spanning the space, and the eigengap finds the clusters (for 2 and
// 3 clusters, in 1,996 and 1,998 of 2,000 graphs of this shape drawn in Python, eigenvalues by
// numpy). n: set to the node count.
std::vector<UndirectedEdge> randomClusteredGraph(std::mt19937_64& rng, std::size_t clusters, std::size_t& n)
{
    std::vector<std::size_t> start{ 0 };
    for (std::size_t c = 0; c < clusters; ++c)
        start.push_back(start.back() + 6 + static_cast<std::size_t>(rng() % 4));
    n = start.back();
    std::vector<UndirectedEdge> edges;
    for (std::size_t c = 0; c < clusters; ++c)
        for (std::size_t i = start[c]; i < start[c + 1]; ++i)
            for (std::size_t j = i + 1; j < start[c + 1]; ++j)
                if (j == i + 1 || rng() % 4 != 0)
                    edges.push_back({ i, j, static_cast<double>(1 + rng() % 3) });
    auto member = [&](std::size_t c) { return start[c] + static_cast<std::size_t>(rng() % (start[c + 1] - start[c])); };
    for (std::size_t c = 1; c < clusters + 5; ++c) {
        const std::size_t to = c < clusters ? c : static_cast<std::size_t>(rng() % clusters);
        const std::size_t from = static_cast<std::size_t>(rng() % (c < clusters ? c : clusters));
        const std::size_t a = member(from);
        const std::size_t b = member(to);
        if (a != b)
            edges.push_back({ a, b, 1.0 });
    }
    return edges;
}

// Lanczos against dense Jacobi on seeded random graphs: whole spectra of small graphs (the solver
// runs until the space is spanned) and the smallest 16 of larger clustered ones (it stops early).
void dsmLanczosAgreesWithJacobi()
{
    std::mt19937_64 rng(20261209);
    for (int trial = 0; trial < 40; ++trial) {
        const std::size_t n = 2 + static_cast<std::size_t>(rng() % 40);
        const auto edges = randomConnectedGraph(rng, n, static_cast<std::size_t>(rng() % (2 * n)));
        checkLaplacianSpectrum(n, edges, jacobiEigenvalues(denseNormalizedLaplacian(n, edges), n), n, __LINE__);
    }
    for (int trial = 0; trial < 6; ++trial) {
        std::size_t n = 0;
        const auto edges = randomClusteredGraph(rng, 20, n);
        auto got = smallestLaplacianEigenpairs(n, edges, dsmSeeds(n), dsmEigenvalueCount);
        CHECK(got && !got->complete);
        checkLaplacianSpectrum(n, edges, jacobiEigenvalues(denseNormalizedLaplacian(n, edges), n), dsmEigenvalueCount, __LINE__);
    }
}

std::vector<std::string> dsmLabels(std::initializer_list<std::string_view> names)
{
    return std::vector<std::string>(names.begin(), names.end());
}

// The units of `order` as labels.
std::vector<std::string> dsmNames(const std::vector<std::string>& labels, const std::vector<std::size_t>& order)
{
    std::vector<std::string> out;
    for (std::size_t u : order)
        out.push_back(labels[u]);
    return out;
}

// Upward dependencies of `arcs` in `order`: from comes before to.
std::uint64_t dsmUpwardCount(const std::vector<DsmArc>& arcs, const std::vector<std::size_t>& order)
{
    std::vector<std::size_t> pos(order.size());
    for (std::size_t i = 0; i < order.size(); ++i)
        pos[order[i]] = i;
    std::uint64_t up = 0;
    for (const DsmArc& a : arcs)
        up += a.from != a.to && pos[a.from] < pos[a.to] ? a.count : 0;
    return up;
}

// Every upward dependency of the result's order is listed in exactly one cycle group, and the
// groups list nothing else: everything else points one way.
void checkUpwardDependenciesAreListed(const std::vector<DsmArc>& arcs, const DsmResult& r, int line)
{
    std::vector<std::size_t> pos(r.order.size());
    for (std::size_t i = 0; i < r.order.size(); ++i)
        pos[r.order[i]] = i;
    std::map<std::pair<std::size_t, std::size_t>, std::uint64_t> upward, listed;
    for (const DsmArc& a : arcs)
        if (a.from != a.to && pos[a.from] < pos[a.to])
            upward[{ a.from, a.to }] += a.count;
    for (const DsmCycle& c : r.cycles)
        for (const DsmArc& a : c.upward)
            listed[{ a.from, a.to }] += a.count;
    check(upward == listed, "upward dependencies are exactly the listed ones", __FILE__, line);
}

// Two 5-cliques joined by one dependency: the Fiedler order separates them, the eigengap picks two
// blocks, and the least normalized cut splits at the bridge; the block depended on comes first.
void dsmTwoCliques()
{
    auto labels = dsmLabels({ "a0", "a1", "a2", "a3", "a4", "b0", "b1", "b2", "b3", "b4" });
    std::vector<DsmArc> arcs;
    for (std::size_t base : { std::size_t{ 0 }, std::size_t{ 5 } })
        for (std::size_t i = 0; i < 5; ++i)
            for (std::size_t j = 0; j < i; ++j)
                arcs.push_back({ base + i, base + j, 1 });
    arcs.push_back({ 5, 4, 1 }); // b0 depends on a4
    arcs.push_back({ 0, 0, 1 }); // a self-dependency: internal to a0's block, nothing else
    auto r = analyzeDsm(labels, arcs);
    CHECK(r && r->components.size() == 1 && r->isolated.empty());
    if (!r || r->components.size() != 1)
        return;
    CHECK(r->components[0].k == 2);
    CHECK(r->blocks.size() == 2 && r->cycles.empty());
    if (r->blocks.size() == 2) {
        CHECK(dsmNames(labels, r->blocks[0].members) == dsmLabels({ "a0", "a1", "a2", "a3", "a4" }));
        CHECK(dsmNames(labels, r->blocks[1].members) == dsmLabels({ "b0", "b1", "b2", "b3", "b4" }));
        CHECK(r->blocks[0].internal == 11 && r->blocks[0].external == 1);
        CHECK(r->blocks[1].internal == 10 && r->blocks[1].external == 1);
    }
    CHECK(dsmNames(labels, r->order) == dsmLabels({ "a0", "a1", "a2", "a3", "a4", "b0", "b1", "b2", "b3", "b4" }));
}

// The star's eigenvalues 0, 1, 1, ..., 1, 2 have equal gaps 1 at both ends; within the residual
// bounds they tie, and the tie goes to the smaller k. K_n's only gap is the first: one block.
void dsmEigengapTies()
{
    std::vector<std::string> labels;
    std::vector<DsmArc> starArcs, completeArcs;
    for (std::size_t i = 0; i < 6; ++i)
        labels.push_back("u" + std::to_string(i));
    for (std::size_t i = 1; i < 6; ++i)
        starArcs.push_back({ i, 0, 1 });
    for (std::size_t i = 0; i < 6; ++i)
        for (std::size_t j = 0; j < i; ++j)
            completeArcs.push_back({ i, j, 1 });
    auto star = analyzeDsm(labels, starArcs);
    CHECK(star && star->components.size() == 1 && star->components[0].k == 1 && star->blocks.size() == 1);
    auto complete = analyzeDsm(labels, completeArcs);
    CHECK(complete && complete->components.size() == 1 && complete->components[0].k == 1);
    // K_6's lambda_1 has multiplicity 5: its Fiedler vector is not unique, and the result says so.
    CHECK(complete && !complete->components[0].fiedlerUnique);

    // The rule itself, rounding taken out of it: a last gap wider by less than the four residual
    // bounds ties with the first, a last gap wider by more wins.
    const std::vector<double> bounds(6, 1e-12);
    CHECK(dsmEigengapBlocks(std::vector<double>{ 0, 1, 1, 1, 1, 2 + 1e-12 }, bounds) == 1);
    CHECK(dsmEigengapBlocks(std::vector<double>{ 0, 1, 1, 1, 1, 2 + 1e-11 }, bounds) == 5);
}

// Normalized cut of a partition: sum over parts of cut(part) / vol(part).
double normalizedCut(const std::vector<std::vector<double>>& w, const std::vector<std::vector<std::size_t>>& parts)
{
    const std::size_t n = w.size();
    std::vector<std::size_t> partOf(n);
    for (std::size_t p = 0; p < parts.size(); ++p)
        for (std::size_t u : parts[p])
            partOf[u] = p;
    double total = 0;
    for (std::size_t p = 0; p < parts.size(); ++p) {
        double cut = 0, vol = 0;
        for (std::size_t u : parts[p])
            for (std::size_t v = 0; v < n; ++v) {
                vol += w[u][v];
                cut += partOf[v] != p ? w[u][v] : 0.0;
            }
        total += cut / vol;
    }
    return total;
}

// The dynamic program's blocks against every split of the Fiedler order into three contiguous
// parts, on graphs of three planted clusters, for which the eigengap picks three blocks. The test
// takes the Fiedler vector from the same edges, seeds and count as analyzeDsm passes (the labels
// sort as the nodes do), so it is the same bit for bit, and points every dependency from the later
// unit in the Fiedler order to the earlier: then no block depends on a later one, none merges, and
// the order is the Fiedler order itself.
void dsmBlocksMinimizeNormalizedCut()
{
    std::mt19937_64 rng(77);
    for (int trial = 0; trial < 12; ++trial) {
        std::size_t n = 0;
        const auto edges = randomClusteredGraph(rng, 3, n);
        std::vector<std::string> labels;
        std::vector<std::uint64_t> seeds;
        std::vector<std::vector<double>> w(n, std::vector<double>(n, 0.0));
        for (std::size_t i = 0; i < n; ++i) {
            labels.push_back((i < 10 ? "v0" : "v") + std::to_string(i));
            seeds.push_back(fnv1a64(labels.back()));
        }
        for (const UndirectedEdge& e : edges) {
            w[e.a][e.b] += e.weight;
            w[e.b][e.a] += e.weight;
        }
        std::vector<UndirectedEdge> undirected;
        for (std::size_t a = 0; a < n; ++a)
            for (std::size_t b = a + 1; b < n; ++b)
                if (w[a][b] > 0)
                    undirected.push_back({ a, b, w[a][b] });
        auto spectrum = smallestLaplacianEigenpairs(n, undirected, seeds, dsmEigenvalueCount);
        CHECK(spectrum.has_value());
        if (!spectrum)
            continue;
        std::vector<double> y(n); // D^-1/2 v_1
        for (std::size_t u = 0; u < n; ++u) {
            double degree = 0;
            for (double x : w[u])
                degree += x;
            y[u] = spectrum->pairs[1].vector[u] / std::sqrt(degree);
        }
        std::vector<std::size_t> fiedler(n), place(n); // nodes by (y, node); place: the inverse
        std::iota(fiedler.begin(), fiedler.end(), std::size_t{ 0 });
        std::sort(fiedler.begin(), fiedler.end(), [&](std::size_t a, std::size_t b) { return y[a] < y[b] || (y[a] == y[b] && a < b); });
        for (std::size_t i = 0; i < n; ++i)
            place[fiedler[i]] = i;
        std::vector<DsmArc> arcs;
        for (const UndirectedEdge& e : edges) {
            const bool aLater = place[e.a] > place[e.b];
            arcs.push_back({ aLater ? e.a : e.b, aLater ? e.b : e.a, static_cast<std::uint64_t>(e.weight) });
        }
        auto r = analyzeDsm(labels, arcs);
        CHECK(r && r->blocks.size() == 3 && r->order == fiedler);
        if (!r || r->blocks.size() != 3)
            continue;
        double best = std::numeric_limits<double>::infinity();
        for (std::size_t a = 1; a < n; ++a)
            for (std::size_t b = a + 1; b < n; ++b) {
                std::vector<std::vector<std::size_t>> parts(3);
                for (std::size_t i = 0; i < n; ++i) {
                    const std::size_t part = i < a ? 0 : (i < b ? 1 : 2);
                    parts[part].push_back(fiedler[i]);
                }
                best = std::min(best, normalizedCut(w, parts));
            }
        std::vector<std::vector<std::size_t>> found;
        for (const DsmBlock& b : r->blocks)
            found.push_back(b.members);
        CHECK(std::fabs(normalizedCut(w, found) - best) <= 1e-12 * best);
    }
}

// A disconnected graph: each component has eigenvalue 0 once, each isolated unit is a component of
// its own, so the multiplicity of 0 is the component count. Components come largest first.
void dsmDisconnected()
{
    auto labels = dsmLabels({ "i0", "i1", "k0", "k1", "k2", "p0", "p1", "p2", "p3", "s0" });
    std::vector<DsmArc> arcs{ { 5, 6, 1 }, { 6, 7, 1 }, { 7, 8, 1 }, { 3, 2, 1 }, { 4, 2, 1 }, { 4, 3, 1 }, { 9, 9, 1 } };
    auto r = analyzeDsm(labels, arcs);
    CHECK(r && r->components.size() == 2 && r->isolated.size() == 3);
    if (!r || r->components.size() != 2)
        return;
    CHECK(r->components[0].units.size() == 4 && r->components[1].units.size() == 3);
    std::size_t zeros = r->isolated.size();
    for (const DsmComponent& c : r->components) {
        CHECK(c.eigenvalues.size() >= 2 && c.eigenvalues[1] > dsmResidualTolerance);
        for (double v : c.eigenvalues)
            zeros += std::fabs(v) <= dsmResidualTolerance ? 1 : 0;
    }
    CHECK(zeros == 5);
    CHECK(dsmNames(labels, r->isolated) == dsmLabels({ "i0", "i1", "s0" }));
    CHECK(r->order.size() == labels.size());
}

// Three layers, each unit depending on every unit of the layer below, plus one back edge from the
// bottom layer to the top: exactly that edge is upward (removing it is the only one-arc feedback
// set).
void dsmBackEdge()
{
    auto labels = dsmLabels({ "x0", "x1", "x2", "y0", "y1", "y2", "z0", "z1", "z2" });
    std::vector<DsmArc> arcs;
    for (std::size_t i = 0; i < 3; ++i)
        for (std::size_t j = 0; j < 3; ++j) {
            arcs.push_back({ 3 + i, j, 1 });
            arcs.push_back({ 6 + i, 3 + j, 1 });
        }
    arcs.push_back({ 0, 6, 1 }); // x0 depends on z0
    auto r = analyzeDsm(labels, arcs);
    CHECK(r && r->cycles.size() == 1);
    if (!r || r->cycles.size() != 1)
        return;
    CHECK(r->cycles[0].exact && r->cycles[0].upward.size() == 1);
    CHECK(r->cycles[0].upward.size() == 1 && r->cycles[0].upward[0].from == 0 && r->cycles[0].upward[0].to == 6);
    CHECK(dsmUpwardCount(arcs, r->order) == 1);
    checkUpwardDependenciesAreListed(arcs, *r, __LINE__);
}

// The Fiedler vector's sign puts dependencies first, and it, not the names, breaks ties. A search
// over small acyclic graphs found this one, where both matter (numpy): its eigenvalues 0, 0.726,
// 1.167, 1.5, 1.608 have their largest gap first, so it is one block, in topological order with
// Fiedler ties; with the sign that gives dependencies the smaller entries, y = D^-1/2 v_1 is 0 for
// e, 0.228 for d, -0.228 for f, 0.415 for b and -0.415 for c. Of b and c, both ready first, c has
// the smaller entry; the other sign, or the name order, would take b.
void dsmSpectralSign()
{
    auto labels = dsmLabels({ "e", "d", "f", "b", "c" });
    std::vector<DsmArc> arcs{ { 0, 2, 1 }, { 0, 3, 1 }, { 0, 1, 1 }, { 0, 4, 1 }, { 1, 3, 1 }, { 2, 4, 1 }, { 1, 2, 1 } };
    auto r = analyzeDsm(labels, arcs);
    CHECK(r && r->components.size() == 1 && r->components[0].k == 1);
    CHECK(r && dsmNames(labels, r->order) == dsmLabels({ "c", "f", "b", "d", "e" }));
}

// Among units ready at once the earlier in the Fiedler order comes first, whatever order the
// strongly connected components are listed in. A search over small graphs found this one, where the
// two differ: numpy's `eigh` gives lambda_1 = 0.453, lambda_2 = 0.632 and, with the
// dependencies-first sign, y = (-0.298, -0.041, -0.075, 0.312, -0.310, -0.017, 0.570) for n0..n6,
// entries at least 0.011 apart, so the Fiedler order is n4 n0 n2 n1 n5 n3 n6. Once n4 and n1 are
// placed, n2 and n5 are ready and n2 is earlier; Tarjan's completion order would place n5 first.
void dsmReadyUnitsInFiedlerOrder()
{
    auto labels = dsmLabels({ "n0", "n1", "n2", "n3", "n4", "n5", "n6" });
    std::vector<DsmArc> arcs{ { 0, 4, 1 }, { 0, 5, 1 }, { 1, 4, 1 }, { 2, 1, 1 }, { 3, 1, 1 }, { 3, 5, 1 }, { 5, 1, 1 }, { 6, 3, 1 } };
    auto r = analyzeDsm(labels, arcs);
    CHECK(r && dsmNames(labels, r->order) == dsmLabels({ "n4", "n1", "n2", "n5", "n0", "n3", "n6" }));
}

// The least number of upward dependencies over all orders, by trying every permutation.
std::uint64_t bruteForceFeedback(std::size_t n, const std::vector<DsmArc>& arcs)
{
    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), std::size_t{ 0 });
    std::uint64_t best = std::numeric_limits<std::uint64_t>::max();
    do
        best = std::min(best, dsmUpwardCount(arcs, order));
    while (std::next_permutation(order.begin(), order.end()));
    return best;
}

// A strongly connected random digraph: the ring 0 -> 1 -> ... -> 0 plus random arcs, counts 1..3.
std::vector<DsmArc> randomStrongDigraph(std::mt19937_64& rng, std::size_t n, std::size_t extra)
{
    std::vector<DsmArc> arcs;
    for (std::size_t i = 0; i < n; ++i)
        arcs.push_back({ i, (i + 1) % n, 1 + rng() % 3 });
    for (std::size_t e = 0; e < extra; ++e) {
        std::size_t a = static_cast<std::size_t>(rng() % n), b = static_cast<std::size_t>(rng() % n);
        if (a != b)
            arcs.push_back({ a, b, 1 + rng() % 3 });
    }
    return arcs;
}

// The exact order of a strongly connected block against brute force; above the dynamic program's
// cost limit the heuristic is labelled, and on random digraphs every upward dependency is listed.
void dsmFeedbackOrder()
{
    std::mt19937_64 rng(4242);
    for (int trial = 0; trial < 20; ++trial) {
        const std::size_t n = 3 + static_cast<std::size_t>(rng() % 5);
        const auto arcs = randomStrongDigraph(rng, n, 2 * n);
        std::vector<std::string> labels;
        for (std::size_t i = 0; i < n; ++i)
            labels.push_back("n" + std::to_string(i));
        auto r = analyzeDsm(labels, arcs);
        CHECK(r && r->cycles.size() == 1);
        if (!r || r->cycles.size() != 1)
            continue;
        CHECK(r->cycles[0].exact);
        CHECK(dsmUpwardCount(arcs, r->order) == bruteForceFeedback(n, arcs));
        checkUpwardDependenciesAreListed(arcs, *r, __LINE__);
    }
    {
        const std::size_t n = 30; // 2^30 subsets: past the exact limit whatever the arc count
        const auto arcs = randomStrongDigraph(rng, n, 60);
        std::vector<std::string> labels;
        for (std::size_t i = 0; i < n; ++i)
            labels.push_back("h" + std::to_string(i));
        auto r = analyzeDsm(labels, arcs);
        CHECK(r && r->cycles.size() == 1 && !r->cycles[0].exact);
        if (r) {
            checkUpwardDependenciesAreListed(arcs, *r, __LINE__);
            // A local minimum: moving any one unit anywhere else does not lower the count.
            const std::uint64_t upward = dsmUpwardCount(arcs, r->order);
            bool minimal = true;
            for (std::size_t i = 0; i < n; ++i)
                for (std::size_t j = 0; j < n; ++j) {
                    auto moved = r->order;
                    const std::size_t unit = moved[i];
                    moved.erase(moved.begin() + static_cast<std::ptrdiff_t>(i));
                    moved.insert(moved.begin() + static_cast<std::ptrdiff_t>(j), unit);
                    minimal = minimal && dsmUpwardCount(arcs, moved) >= upward;
                }
            CHECK(minimal);
        }
    }
    for (int trial = 0; trial < 10; ++trial) {
        const std::size_t n = 40;
        std::vector<DsmArc> arcs;
        for (std::size_t e = 0; e < 90; ++e) {
            std::size_t a = static_cast<std::size_t>(rng() % n), b = static_cast<std::size_t>(rng() % n);
            arcs.push_back({ a, b, 1 + rng() % 2 });
        }
        std::vector<std::string> labels;
        for (std::size_t i = 0; i < n; ++i)
            labels.push_back("r" + std::to_string(i));
        auto r = analyzeDsm(labels, arcs);
        CHECK(r.has_value());
        if (r)
            checkUpwardDependenciesAreListed(arcs, *r, __LINE__);
    }
    std::vector<DsmArc> badArc{ { 0, 5, 1 } };
    CHECK(!analyzeDsm(dsmLabels({ "a", "b" }), badArc));
}

// The block order's contract on random graphs, sparse ones and ones of two or three planted
// clusters (whose blocks the eigengap finds, merged where dependencies run both ways between
// clusters): the blocks tile the order, 1 to k per component; no dependency between two blocks
// points upward; each strongly connected set of two or more units is one cycle, consecutive in the
// order and inside one block, listing the upward dependencies inside it; every other dependency
// points downward, so an acyclic graph has no upward dependency and no cycle.
void dsmBlockOrderContract()
{
    std::mt19937_64 rng(2026);
    std::uint64_t cyclesSeen = 0, upwardSeen = 0, merges = 0;
    for (int trial = 0; trial < 40; ++trial) {
        const bool acyclic = trial % 2 == 0;
        std::size_t n = 0;
        std::vector<UndirectedEdge> edges;
        if (trial % 4 < 2) {
            n = 10 + static_cast<std::size_t>(rng() % 11);
            for (std::size_t e = 0; e < 3 * n / 2; ++e) {
                const std::size_t a = static_cast<std::size_t>(rng() % n), b = static_cast<std::size_t>(rng() % n);
                if (a != b)
                    edges.push_back({ a, b, static_cast<double>(1 + rng() % 3) });
            }
        } else {
            edges = randomClusteredGraph(rng, 2 + static_cast<std::size_t>(rng() % 2), n);
        }
        // Acyclic: a unit depends only on units of a lower layer; otherwise a coin flip gives each
        // dependency its direction. Fisher-Yates by hand, since std::shuffle's draws differ between
        // standard libraries.
        std::vector<std::size_t> layer(n);
        std::iota(layer.begin(), layer.end(), std::size_t{ 0 });
        for (std::size_t i = n; i-- > 1;)
            std::swap(layer[i], layer[static_cast<std::size_t>(rng() % (i + 1))]);
        std::vector<DsmArc> arcs;
        for (const UndirectedEdge& e : edges) {
            const bool flip = acyclic ? layer[e.a] < layer[e.b] : rng() % 2 == 0;
            arcs.push_back({ flip ? e.b : e.a, flip ? e.a : e.b, static_cast<std::uint64_t>(e.weight) });
        }
        std::vector<std::string> labels;
        for (std::size_t i = 0; i < n; ++i)
            labels.push_back("u" + std::to_string(i));
        std::vector<std::vector<std::size_t>> succ(n);
        for (const DsmArc& a : arcs)
            succ[a.from].push_back(a.to);
        std::vector<std::size_t> sccOf(n);
        std::set<std::vector<std::size_t>> cyclic; // members ascending
        const auto sccs = stronglyConnectedComponents(succ);
        for (std::size_t c = 0; c < sccs.size(); ++c) {
            for (std::size_t u : sccs[c])
                sccOf[u] = c;
            if (sccs[c].size() > 1)
                cyclic.insert(sccs[c]);
        }
        auto r = analyzeDsm(labels, arcs);
        CHECK(r && r->order.size() == n);
        if (!r || r->order.size() != n)
            continue;
        std::vector<std::size_t> pos(n), blockOf(n), blocksIn(r->components.size(), 0), tiled;
        for (std::size_t i = 0; i < n; ++i)
            pos[r->order[i]] = i;
        for (std::size_t b = 0; b < r->blocks.size(); ++b) {
            ++blocksIn[r->blocks[b].component];
            for (std::size_t u : r->blocks[b].members) {
                tiled.push_back(u);
                blockOf[u] = b;
            }
        }
        tiled.insert(tiled.end(), r->isolated.begin(), r->isolated.end());
        CHECK(tiled == r->order);
        for (std::size_t c = 0; c < r->components.size(); ++c) {
            CHECK(blocksIn[c] >= 1 && blocksIn[c] <= r->components[c].k);
            merges += r->components[c].k - std::min(blocksIn[c], r->components[c].k);
        }

        bool betweenBlocks = true, betweenSets = true;
        for (const DsmArc& a : arcs) {
            betweenBlocks = betweenBlocks && (blockOf[a.from] == blockOf[a.to] || pos[a.from] > pos[a.to]);
            betweenSets = betweenSets && (sccOf[a.from] == sccOf[a.to] || pos[a.from] > pos[a.to]);
        }
        CHECK(betweenBlocks && betweenSets);
        if (acyclic)
            CHECK(r->cycles.empty() && dsmUpwardCount(arcs, r->order) == 0);
        checkUpwardDependenciesAreListed(arcs, *r, __LINE__);

        std::set<std::vector<std::size_t>> found;
        bool consecutive = true, oneBlock = true, inside = true;
        for (const DsmCycle& c : r->cycles) {
            for (std::size_t i = 0; i < c.members.size(); ++i) {
                consecutive = consecutive && pos[c.members[i]] == pos[c.members[0]] + i;
                oneBlock = oneBlock && blockOf[c.members[i]] == blockOf[c.members[0]];
            }
            auto members = c.members;
            std::sort(members.begin(), members.end());
            for (const DsmArc& a : c.upward)
                inside = inside && std::binary_search(members.begin(), members.end(), a.from) &&
                         std::binary_search(members.begin(), members.end(), a.to);
            found.insert(members);
            upwardSeen += c.upward.size();
        }
        CHECK(found == cyclic && found.size() == r->cycles.size() && consecutive && oneBlock && inside);
        cyclesSeen += r->cycles.size();
    }
    // The checks saw cycles, upward dependencies and merged blocks.
    CHECK(cyclesSeen > 0 && upwardSeen > 0 && merges > 0);
}

// forge deps --dsm and --svg on files: the JSON fields other tools read, the directory unit, the
// picture written without script, and the option errors.
void dsmCommandLine()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();
    depsWriteFile(dir, "core/a.h", "#pragma once\n#include \"../app/c.h\"\n");
    depsWriteFile(dir, "core/b.h", "#pragma once\n#include \"a.h\"\n");
    depsWriteFile(dir, "app/c.h", "#pragma once\n#include \"../core/a.h\"\n");
    depsWriteFile(dir, "app/main.cpp", "#include \"c.h\"\n#include \"../core/b.h\"\n");
    depsWriteFile(dir, "lone.cpp", "int main() { return 0; }\n");

    auto res = runDepsCmd({ "--root", root, "--dsm" });
    auto doc = parseJson(res.out);
    CHECK(res.code == 0 && doc.has_value());
    if (doc) {
        const JsonValue* order = doc->get("order");
        CHECK(order != nullptr && order->arrVal.size() == 5);
        const JsonValue* comps = doc->get("components");
        CHECK(comps != nullptr && comps->arrVal.size() == 1);
        if (comps != nullptr && comps->arrVal.size() == 1) {
            const JsonValue* eig = comps->arrVal[0].get("eigenvalues");
            CHECK(eig != nullptr && eig->arrVal.size() == 4 && eig->arrVal[0].get("value") != nullptr &&
                  eig->arrVal[0].get("residual") != nullptr);
        }
        const JsonValue* blocks = doc->get("blocks");
        CHECK(blocks != nullptr && !blocks->arrVal.empty() && blocks->arrVal[0].get("members") != nullptr &&
              blocks->arrVal[0].get("internal") != nullptr && blocks->arrVal[0].get("external") != nullptr);
        CHECK(depsArrayHas(doc->get("isolated"), "lone.cpp"));
        const JsonValue* cycles = doc->get("cycles");
        CHECK(cycles != nullptr && cycles->arrVal.size() == 1);
        if (cycles != nullptr && cycles->arrVal.size() == 1) {
            const JsonValue* up = cycles->arrVal[0].get("upward");
            CHECK(up != nullptr && up->arrVal.size() == 1 && up->arrVal[0].get("from") != nullptr &&
                  up->arrVal[0].get("to") != nullptr && up->arrVal[0].get("count") != nullptr);
        }
    }

    auto byDir = runDepsCmd({ "--root", root, "--dsm", "--group-by", "dir" });
    auto dirDoc = parseJson(byDir.out);
    CHECK(byDir.code == 0 && dirDoc && depsArrayHas(dirDoc->get("order"), "core") && depsArrayHas(dirDoc->get("order"), "app"));
    // core and app depend on each other, app twice: core comes first and its one dependency on app
    // is the upward one, named by the files behind it.
    const JsonValue* dirCycles = dirDoc ? dirDoc->get("cycles") : nullptr;
    const JsonValue* dirUp = dirCycles != nullptr && dirCycles->arrVal.size() == 1 ? dirCycles->arrVal[0].get("upward") : nullptr;
    const JsonValue* filePairs = dirUp != nullptr && dirUp->arrVal.size() == 1 ? dirUp->arrVal[0].get("files") : nullptr;
    CHECK(filePairs != nullptr && filePairs->arrVal.size() == 1 && filePairs->arrVal[0].arrVal.size() == 2 &&
          filePairs->arrVal[0].arrVal[0].strVal == "core/a.h" && filePairs->arrVal[0].arrVal[1].strVal == "app/c.h");

    const std::string svg = dir + "dsm.svg";
    auto pic = runDepsCmd({ "--root", root, "--svg", svg });
    auto picture = readFile(svg);
    CHECK(pic.code == 0 && parseJson(pic.out).has_value() && picture && picture->find("<svg") != std::string::npos &&
          picture->find("<script") == std::string::npos);

    CHECK(runDepsCmd({ "--root", root, "--dsm", "--mermaid" }).code == 2);
    CHECK(runDepsCmd({ "--root", root, "--svg" }).code == 2);
    removeAll(dir);
}
} // namespace

// What isTestPath calls test code: test directories, and test files by their name's endings in
// snake_case and camelCase, and not a name that merely ends in the letters (`latest.cpp`).
void isTestPathKnowsTestFiles()
{
    const std::span<const GrepIgnoreRule> none;
    for (std::string_view path : { "test/a.cpp", "src/tests/b.cc", "a/unittests/c.cpp", "folly/testing/d.h", "x/foo_test.cc", "x/foo_unittest.cc",
                                   "toolkit/matchTests.cpp", "src/FooTest.cpp", "test_a.c" })
        CHECK(isTestPath(path, none));
    for (std::string_view path : { "src/latest.cpp", "src/contest.c", "toolkit/match.cpp", "src/attestation.c" })
        CHECK(!isTestPath(path, none));
}

int runDepsTests()
{
    int before = checks, failedBefore = failures;
    isTestPathKnowsTestFiles();
    depsCppParserAndCompileCommands();
    depsJsTsParserAndTsconfig();
    depsPythonParserAndResolution();
    depsCyclesIgnoreFocusAndDeterminism();
    impactBlastRadiusGitAndEmitPlan();
    dsmKnownSpectra();
    dsmLanczosAgreesWithJacobi();
    dsmTwoCliques();
    dsmEigengapTies();
    dsmBlocksMinimizeNormalizedCut();
    dsmDisconnected();
    dsmBackEdge();
    dsmSpectralSign();
    dsmReadyUnitsInFiedlerOrder();
    dsmFeedbackOrder();
    dsmBlockOrderContract();
    dsmCommandLine();
    std::fprintf(stderr, "deps: worst eigenvalue error %.3g\n", dsmWorstEigenvalueError);
    std::fprintf(stderr, "deps: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
