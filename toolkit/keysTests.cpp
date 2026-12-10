// Tests of keys.cpp, run by tests.cpp.
#include "tests.h"

// --- forge keys: schema references, key paths, libclang and parsing a unit (keys design, "The
// contract", "Command"). Fixtures are in toolkit/fixtures/keys/. ---

std::shared_ptr<const JsonValue> keysDocument(std::string_view text)
{
    auto parsed = parseJson(text);
    CHECK(parsed.has_value());
    return std::make_shared<const JsonValue>(parsed ? std::move(*parsed) : JsonValue());
}

// The key set pointer reaches in the schema text, or an empty one after a failed check.
KeySet keysOf(std::string_view schema, std::string_view pointer)
{
    auto set = keySetFromDocument(keysDocument(schema), KeysReference{ "s.json", std::string(pointer) });
    CHECK(set.has_value());
    return set ? std::move(*set) : KeySet();
}

// The named error pointer gives in the schema text, or "" after a failed check that it is one.
std::string keysError(std::string_view schema, std::string_view pointer)
{
    auto set = keySetFromDocument(keysDocument(schema), KeysReference{ "s.json", std::string(pointer) });
    CHECK(!set.has_value());
    return set ? std::string() : set.error();
}

bool verdictIs(const KeyVerdict& verdict, KeyVerdict::Kind kind, std::string_view detail)
{
    return verdict.kind == kind && verdict.detail == detail;
}

#define CHECK_KEY(set, key, kind, detail) CHECK(verdictIs(checkKey(set, key), KeyVerdict::Kind::kind, detail))

void keysAnnotationIsParsedOrIgnored()
{
    auto reference = parseKeysAnnotation("forge.keys:solver.json#/properties");
    CHECK(reference.has_value() && reference->has_value());
    if (reference && *reference) {
        CHECK((*reference)->kind == KeysAnnotation::Kind::keys);
        CHECK((*reference)->reference.file == "solver.json");
        CHECK((*reference)->reference.pointer == "/properties");
    }
    auto other = parseKeysAnnotation("other.tool:solver.json#/properties");
    CHECK(other.has_value() && !other->has_value());
    auto empty = parseKeysAnnotation("");
    CHECK(empty.has_value() && !empty->has_value());
    auto noHash = parseKeysAnnotation("forge.keys:solver.json");
    CHECK(!noHash && noHash.error() == "annotation \"forge.keys:solver.json\" has no '#' between the file and the pointer");
    auto noPointer = parseKeysAnnotation("forge.keys:solver.json#");
    CHECK(!noPointer && noPointer.error() == "annotation \"forge.keys:solver.json#\" has an empty pointer");
    auto noFile = parseKeysAnnotation("forge.keys:#/properties");
    CHECK(!noFile && noFile.error() == "annotation \"forge.keys:#/properties\" has an empty file");
    // The object rule takes the reference as `forge.keys:` does, with the same errors; parameterOf
    // takes the number of an argument.
    auto object = parseKeysAnnotation("forge.keys.object:objects.json#/properties");
    CHECK(object.has_value() && object->has_value());
    if (object && *object) {
        CHECK((*object)->kind == KeysAnnotation::Kind::object);
        CHECK((*object)->reference.file == "objects.json");
        CHECK((*object)->reference.pointer == "/properties");
    }
    auto objectNoHash = parseKeysAnnotation("forge.keys.object:objects.json");
    CHECK(!objectNoHash && objectNoHash.error() == "annotation \"forge.keys.object:objects.json\" has no '#' between the file and the pointer");
    auto parameterOf = parseKeysAnnotation("forge.keys.parameterOf:12");
    CHECK(parameterOf.has_value() && parameterOf->has_value());
    if (parameterOf && *parameterOf) {
        CHECK((*parameterOf)->kind == KeysAnnotation::Kind::parameterOf);
        CHECK((*parameterOf)->index == 12);
    }
    for (const char* text : { "forge.keys.parameterOf:", "forge.keys.parameterOf:x", "forge.keys.parameterOf:-1", "forge.keys.parameterOf:1 " }) {
        auto notNumber = parseKeysAnnotation(text);
        CHECK(!notNumber && notNumber.error() == "annotation \"" + std::string(text) + "\" has an index that is not a number");
    }
    auto tooLarge = parseKeysAnnotation("forge.keys.parameterOf:1000000000");
    CHECK(!tooLarge && tooLarge.error() == "annotation \"forge.keys.parameterOf:1000000000\" has an index too large to name a parameter");
    auto largest = parseKeysAnnotation("forge.keys.parameterOf:999999999");
    CHECK(largest.has_value() && largest->has_value() && (*largest)->index == 999999999);
    // A class's key set takes a reference as `forge.keys:` does; a class key takes nothing.
    auto classSet = parseKeysAnnotation("forge.keys.class:solver.json#/properties");
    CHECK(classSet.has_value() && classSet->has_value());
    if (classSet && *classSet) {
        CHECK((*classSet)->kind == KeysAnnotation::Kind::classSet);
        CHECK((*classSet)->reference.file == "solver.json");
        CHECK((*classSet)->reference.pointer == "/properties");
    }
    auto classSetNoHash = parseKeysAnnotation("forge.keys.class:solver.json");
    CHECK(!classSetNoHash && classSetNoHash.error() == "annotation \"forge.keys.class:solver.json\" has no '#' between the file and the pointer");
    auto classKey = parseKeysAnnotation("forge.keys.classKey");
    CHECK(classKey.has_value() && classKey->has_value() && (*classKey)->kind == KeysAnnotation::Kind::classKey);
    for (const char* text : { "forge.keys.classKey:solver.json#/properties", "forge.keys.classKeys" }) {
        auto trailing = parseKeysAnnotation(text);
        CHECK(!trailing && trailing.error() == "annotation \"" + std::string(text) + "\" has text after forge.keys.classKey");
    }
}

void jsonPointerDecodesEscapesInTheOrderOfRfc6901()
{
    auto document = keysDocument(R"({"a/b":1,"c~d":2,"~1":3,"e":[10,20],"f":{"":4}})");
    auto valueAt = [&](std::string_view pointer) -> std::int64_t {
        auto reached = resolveJsonPointer(*document, pointer);
        CHECK(reached.has_value());
        return reached ? (*reached)->intOr(-1) : -1;
    };
    CHECK(valueAt("/a~1b") == 1);
    CHECK(valueAt("/c~0d") == 2);
    // "~01" is the two characters "~1": decoding "~0" before "~1" would give "/".
    CHECK(valueAt("/~01") == 3);
    CHECK(valueAt("/e/0") == 10);
    CHECK(valueAt("/e/1") == 20);
    CHECK(valueAt("/f/") == 4);
    auto whole = resolveJsonPointer(*document, "");
    CHECK(whole.has_value() && *whole == document.get());

    auto error = [&](std::string_view pointer) {
        auto reached = resolveJsonPointer(*document, pointer);
        CHECK(!reached.has_value());
        return reached ? std::string() : reached.error();
    };
    CHECK(error("/zz") == "pointer \"/zz\" reaches nothing at \"zz\"");
    CHECK(error("/e/2") == "pointer \"/e/2\" reaches nothing at \"2\"");
    CHECK(error("/e/01") == "pointer \"/e/01\" reaches nothing at \"01\"");
    CHECK(error("/e/x") == "pointer \"/e/x\" reaches nothing at \"x\"");
    CHECK(error("e") == "pointer \"e\" does not start with '/'");
    CHECK(error("/a~2") == "pointer \"/a~2\" has a '~' not followed by 0 or 1");
    CHECK(error("/a~") == "pointer \"/a~\" has a '~' not followed by 0 or 1");
}

void jsonPointerFollowsLocalRefsAndNamesCyclesAndOtherFiles()
{
    auto document = keysDocument(R"({
        "$defs": {"leaf": {"v": 7}, "alias": {"$ref": "#/$defs/leaf"}},
        "atTarget": {"$ref": "#/$defs/alias"},
        "midPointer": {"$ref": "#/$defs/leaf"},
        "inArray": [{"$ref": "#/$defs/leaf"}],
        "cycleA": {"$ref": "#/cycleB"}, "cycleB": {"$ref": "#/cycleA"},
        "self": {"$ref": "#/self"},
        "elsewhere": {"$ref": "other.json#/y"},
        "dangling": {"$ref": "#/nope"}})");
    auto valueAt = [&](std::string_view pointer) -> std::int64_t {
        auto reached = resolveJsonPointer(*document, pointer);
        CHECK(reached.has_value());
        const JsonValue* v = reached ? (*reached)->get("v") : nullptr;
        return v != nullptr ? v->intOr(-1) : -1;
    };
    CHECK(valueAt("/atTarget") == 7);
    CHECK(valueAt("/midPointer") == 7);
    CHECK(valueAt("/inArray/0") == 7);
    // A $ref met before the last token is followed and the pointer goes on through what it reaches.
    auto through = resolveJsonPointer(*document, "/midPointer/v");
    CHECK(through.has_value() && (*through)->intVal == 7);
    auto errorAt = [&](std::string_view pointer) {
        auto reached = resolveJsonPointer(*document, pointer);
        CHECK(!reached.has_value());
        return reached ? std::string() : reached.error();
    };
    CHECK(errorAt("/cycleA") == "$ref cycle through \"#/cycleB\"");
    CHECK(errorAt("/self") == "$ref cycle through \"#/self\"");
    CHECK(errorAt("/elsewhere") == "$ref to another file (\"other.json#/y\")");
    CHECK(errorAt("/dangling") == "pointer \"/nope\" reaches nothing at \"nope\"");
}

void aKeySetIsAPropertiesObjectOrAnArrayOfStrings()
{
    KeySet paths = keysOf(R"({"properties": {"a": {}, "b": true}})", "/properties");
    CHECK(paths.paths && paths.properties != nullptr && paths.values.empty());
    KeySet values = keysOf(R"({"e": ["cg", "gmres"]})", "/e");
    CHECK(!values.paths && values.properties == nullptr);
    CHECK((values.values == Strings{ "cg", "gmres" }));
    CHECK(keysOf(R"({"e": []})", "/e").values.empty());
    // A local $ref at the target reaches what it points at.
    CHECK(keysOf(R"({"$defs": {"names": ["x"]}, "e": {"$ref": "#/$defs/names"}})", "/e").values.size() == 1);

    CHECK(keysError(R"({"properties": {}})", "/nope") == "s.json#/nope: pointer \"/nope\" reaches nothing at \"nope\"");
    CHECK(keysError(R"({"t": "x"})", "/t") == "s.json#/t: reaches a string, neither a properties object nor an array of strings");
    CHECK(keysError(R"({"t": 3})", "/t") == "s.json#/t: reaches a number, neither a properties object nor an array of strings");
    CHECK(keysError(R"({"t": null})", "/t") == "s.json#/t: reaches null, neither a properties object nor an array of strings");
    CHECK(keysError(R"({"s": {"type": "object", "properties": {}}})", "/s") ==
          "s.json#/s: reaches an object that is not a properties object (member \"type\" is a string, not a schema)");
    CHECK(keysError(R"({"e": ["a", 1]})", "/e") == "s.json#/e: element 1 is a number, not a string");
    CHECK(keysError(R"({"x": {"$ref": "other.json#/y"}})", "/x") == "s.json#/x: $ref to another file (\"other.json#/y\")");
    CHECK(keysError(R"({"properties": {"a": {"$ref": "#/properties/a"}}})", "/properties") ==
          "s.json#/properties: $ref cycle through \"#/properties/a\"");
}

void aPropertyNameWithADotIsRejectedWhereverItIsReached()
{
    CHECK(keysError(R"({"properties": {"a.b": {}}})", "/properties") ==
          "s.json#/properties: property name \"a.b\" contains '.', which a key path cannot reach (at /properties)");
    CHECK(keysError(R"({"properties": {"a": {"properties": {"b.c": {}}}}})", "/properties") ==
          "s.json#/properties: property name \"b.c\" contains '.', which a key path cannot reach (at /properties/a/properties)");
    CHECK(keysError(R"({"$defs": {"d": {"properties": {"x.y": {}}}}, "properties": {"a": {"$ref": "#/$defs/d"}}})", "/properties") ==
          "s.json#/properties: property name \"x.y\" contains '.', which a key path cannot reach (at /$defs/d/properties)");
    // Dots in schema keywords and in enum values are not property names.
    KeySet fine = keysOf(R"({"properties": {"a": {"enum": ["x.y"], "description": "v1.2", "properties": {"b": {}}}}})", "/properties");
    CHECK_KEY(fine, "a.b", valid, "");
    // A recursive schema reaches itself again and is not a cycle.
    KeySet recursive = keysOf(R"({"$defs": {"n": {"properties": {"child": {"$ref": "#/$defs/n"}, "v": {}}}},
                                 "properties": {"root": {"$ref": "#/$defs/n"}}})",
                              "/properties");
    CHECK_KEY(recursive, "root.child.child.v", valid, "");
    // A property behind a reference to another file cannot be walked, and is not an error to load.
    KeySet foreign = keysOf(R"({"properties": {"a": {"$ref": "other.json#/x"}}})", "/properties");
    CHECK_KEY(foreign, "a", valid, "");
}

void aKeyIsAPathThroughNestedProperties()
{
    KeySet set = keysOf(R"({
        "$defs": {"tolerance": {"properties": {"absolute": {}, "relative": {}}}},
        "properties": {
            "solver": {"properties": {
                "method": {"enum": ["cg", "gmres"]},
                "linear": {"properties": {"tol": {"type": "number"}, "maxIterations": {}}},
                "tol": {"$ref": "#/$defs/tolerance"}}},
            "mesh": {"type": "object", "additionalProperties": true, "properties": {"cells": {}}},
            "leaf": {"type": "number"}}})",
                        "/properties");
    CHECK_KEY(set, "solver.linear.tol", valid, "");
    CHECK_KEY(set, "solver.linear.maxIterations", valid, "");
    CHECK_KEY(set, "solver", valid, "");
    CHECK_KEY(set, "solver.linear", valid, "");
    CHECK_KEY(set, "leaf", valid, "");
    CHECK_KEY(set, "slover", notValid, "slover");
    CHECK_KEY(set, "solver.lnear.tol", notValid, "lnear");
    CHECK_KEY(set, "solver.linear.tool", notValid, "tool");
    CHECK_KEY(set, "solver.linear.tol.extra", notValid, "extra");
    CHECK_KEY(set, "leaf.extra", notValid, "extra");
    CHECK_KEY(set, "solver.method.cg", notValid, "cg");
    CHECK_KEY(set, "solver.", notValid, "");
    // Through a local $ref at a level of the walk.
    CHECK_KEY(set, "solver.tol.absolute", valid, "");
    CHECK_KEY(set, "solver.tol.abs", notValid, "abs");
    // additionalProperties: true does not admit a name the schema does not declare.
    CHECK_KEY(set, "mesh.cells", valid, "");
    CHECK_KEY(set, "mesh.extra", notValid, "extra");
}

void aWalkReachingAConstructItCannotEvaluateIsUncheckedAndNamesIt()
{
    for (const char* construct : { "allOf", "anyOf", "oneOf", "not", "patternProperties", "if", "then", "else", "dependentSchemas", "items" }) {
        KeySet set = keysOf(std::string(R"({"properties": {"a": {")") + construct + R"(": [], "properties": {"b": {}}}}})", "/properties");
        CHECK_KEY(set, "a.b", unchecked, construct);
        CHECK_KEY(set, "a", valid, "");
    }
    KeySet foreign = keysOf(R"({"properties": {"a": {"$ref": "other.json#/x"}}})", "/properties");
    CHECK_KEY(foreign, "a.b", unchecked, "$ref to another file");
    // A construct in a branch no key walks through leaves the other keys checked.
    KeySet others = keysOf(R"({"properties": {"ok": {"properties": {"x": {}}},
                                              "other": {"allOf": [{}], "properties": {"y": {}}}}})",
                           "/properties");
    CHECK_KEY(others, "ok.x", valid, "");
    CHECK_KEY(others, "ok.z", notValid, "z");
    CHECK_KEY(others, "other", valid, "");
    CHECK_KEY(others, "other.y", unchecked, "allOf");
}

void anEnumValueIsMatchedWholeAndNeverSplit()
{
    KeySet set = keysOf(R"({"e": ["cg", "bicgstab.fast"]})", "/e");
    CHECK_KEY(set, "cg", valid, "");
    CHECK_KEY(set, "bicgstab.fast", valid, "");
    CHECK_KEY(set, "bicgstab", notValid, "bicgstab");
    CHECK_KEY(set, "bicgstab.fast.x", notValid, "bicgstab.fast.x");
    CHECK_KEY(set, "fast", notValid, "fast");
}

void keySetsLoadFromFilesBesideTheDeclaration()
{
    std::string directory = fixturesDirectory() + "keys";
    auto solver = loadKeySet(KeysReference{ "solver.json", "/properties" }, directory);
    CHECK(solver.has_value());
    if (solver) {
        CHECK_KEY(*solver, "solver.tol.absolute", valid, "");
        CHECK_KEY(*solver, "solver.tol.absolut", notValid, "absolut");
        CHECK_KEY(*solver, "mesh.cells", valid, "");
    }
    auto method = loadKeySet(KeysReference{ "solver.json", "/properties/solver/properties/method/enum" }, directory);
    CHECK(method.has_value());
    if (method) {
        CHECK_KEY(*method, "bicgstab.fast", valid, "");
        CHECK_KEY(*method, "bicgstab", notValid, "bicgstab");
    }

    // lerna.json is SchemaStore's published schema for lerna, unchanged (schemastoreLicense.txt).
    auto lerna = loadKeySet(KeysReference{ "lerna.json", "/properties" }, directory);
    CHECK(lerna.has_value());
    if (lerna) {
        CHECK_KEY(*lerna, "npmClient", valid, "");
        CHECK_KEY(*lerna, "command.publish.message", valid, "");
        CHECK_KEY(*lerna, "command.publish", valid, "");
        CHECK_KEY(*lerna, "command.publish.mesage", notValid, "mesage");
        CHECK_KEY(*lerna, "command.nope", notValid, "nope");
        CHECK_KEY(*lerna, "npmClientArg", notValid, "npmClientArg");
        CHECK_KEY(*lerna, "workspaces.first", unchecked, "items");
        CHECK_KEY(*lerna, "command.publish.ignoreChanges.x", unchecked, "anyOf");
    }

    auto missing = loadKeySet(KeysReference{ "absent.json", "/properties" }, directory);
    CHECK(!missing && missing.error().starts_with("cannot read ") && missing.error().find("absent.json") != std::string::npos);
    std::string temp = makeTempDir();
    writeFixture(temp + "bad.json", "{ not json");
    auto bad = loadKeySet(KeysReference{ "bad.json", "/properties" }, temp);
    CHECK(!bad && bad.error() == temp + "bad.json is not valid JSON");
    removeAll(temp);
}

void libclangIsFoundInThePinnedLlvmAndItsVersionChecked()
{
#ifdef _WIN32
    CHECK(libClangPath("C:\\Users\\x\\AppData\\Local") ==
          "C:\\Users\\x\\AppData\\Local\\toolchains\\llvm-" + std::string(clangFormatVersion) + "\\bin\\libclang.dll");
#else
    CHECK(libClangPath("/home/x/.cache") ==
          "/home/x/.cache/toolchains/llvm-" + std::string(clangFormatVersion) + "/lib/libclang.so." + std::string(clangFormatVersion));
#endif
    CHECK(libClangPath("").empty());

    CHECK(checkLibClangVersion("clang version 23.1.1 (https://github.com/llvm/llvm-project abc)", "23.1.1").has_value());
    auto older = checkLibClangVersion("clang version 22.1.0 (x)", "23.1.1");
    CHECK(!older && older.error() == "libclang reports \"clang version 22.1.0 (x)\", not LLVM 23.1.1");
    auto garbage = checkLibClangVersion("not a version", "23.1.1");
    CHECK(!garbage && garbage.error() == "libclang reports \"not a version\", not LLVM 23.1.1");
}

// The pinned LLVM's libclang, loaded once for the tests that parse; null after a failed check.
const LibClang* pinnedLibClang()
{
    static LibClangHandle library = [] {
        auto loaded = loadLibClang(libClangPath(toolchainCacheRoot()), clangFormatVersion);
        CHECK(loaded.has_value());
        if (!loaded)
            std::fprintf(stderr, "%s\n", loaded.error().c_str());
        return loaded ? std::move(*loaded) : LibClangHandle();
    }();
    return library.get();
}

void libclangLoadsFromTheCacheAndNamesWhatIsWrong()
{
    std::string path = libClangPath(toolchainCacheRoot());
    auto loaded = loadLibClang(path, clangFormatVersion);
    CHECK(loaded.has_value());
    if (loaded) {
        CHECK(libClangVersion(**loaded).find(clangFormatVersion) != std::string::npos);
        CHECK(checkLibClangVersion(libClangVersion(**loaded), clangFormatVersion).has_value());
    }
    // loadLibClang checks the version it was asked for.
    auto wrong = loadLibClang(path, "1.2.3");
    CHECK(!wrong && wrong.error().starts_with(path + ": libclang reports \"") && wrong.error().ends_with("\", not LLVM 1.2.3"));

    std::string temp = makeTempDir();
    auto missing = loadLibClang(temp + "libclang.dll", clangFormatVersion);
    CHECK(!missing && missing.error().starts_with("cannot load libclang from " + temp + "libclang.dll (") &&
          missing.error().ends_with("); bash toolkit/fetchLlvm.sh puts LLVM " + std::string(clangFormatVersion) + " in the toolchain cache"));
    removeAll(temp);

    // A real library that is not libclang: the first function forge needs is the one named.
#ifdef _WIN32
    const char* system = "kernel32.dll";
#else
    const char* system = "libm.so.6";
#endif
    auto notClang = loadLibClang(system, clangFormatVersion);
    CHECK(!notClang && notClang.error() == std::string(system) + " lacks the function clang_getClangVersion, so it is not libclang");
}

void libclangArgumentsDropTheCompilerAndTheSourceAndAddForgesOwn()
{
    CompileCommand gcc{ "/d", "a.c", { "clang", "-Iinc", "-c", "a.c", "-DX" } };
    CHECK((libClangArguments(gcc) == Strings{ "-Iinc", "-DX", "-DFORGE_KEYS", "-working-directory", "/d" }));
    CompileCommand cl{ "/d", "a.cpp", { "C:\\llvm\\bin\\Clang-CL.EXE", "/c", "/Iinc", "a.cpp" } };
    CHECK((libClangArguments(cl) == Strings{ "--driver-mode=cl", "/Iinc", "-DFORGE_KEYS", "/clang:-working-directory=/d" }));
    // The source path is recognised however the database spells it, and another file is kept.
    CompileCommand absolute{ "/d", "a.c", { "clang", "/d/a.c", "b.c" } };
    CHECK((libClangArguments(absolute) == Strings{ "b.c", "-DFORGE_KEYS", "-working-directory", "/d" }));
    CompileCommand fileAbsolute{ "/d", "/d/a.c", { "clang", "a.c" } };
    CHECK((libClangArguments(fileAbsolute) == Strings{ "-DFORGE_KEYS", "-working-directory", "/d" }));
    // A build that makes warnings errors must not do so here: the flags libclang adds itself draw
    // warnings in cl mode (forge's own database has /WX).
    CompileCommand strict{ "/d", "a.c", { "clang", "-Werror", "-Werror=unused", "-Wall", "-c", "a.c" } };
    CHECK((libClangArguments(strict) == Strings{ "-Wall", "-DFORGE_KEYS", "-working-directory", "/d" }));
    CompileCommand strictCl{ "/d", "a.cpp", { "clang-cl.exe", "/WX", "/W4", "/clang:-Werror", "/c", "a.cpp" } };
    CHECK((libClangArguments(strictCl) == Strings{ "--driver-mode=cl", "/W4", "-DFORGE_KEYS", "/clang:-working-directory=/d" }));
    CompileCommand depOut{ "/d", "a.c", { "clang", "-Iinc", "-MD", "-MF", "obj/a.o.d", "-c", "a.c", "-o", "obj/a.o" } };
    CHECK((libClangArguments(depOut) == Strings{ "-Iinc", "-DFORGE_KEYS", "-working-directory", "/d" }));
    // clang-cl reads a bare -MT or -MD as the runtime library, with no value after it, so both
    // reach libclang and so does the define after -MT; a dependency-file option is spelled with
    // /clang:.
    CompileCommand runtime{ "/d", "a.c", { "clang-cl", "-MT", "-DFOO", "-MD", "/clang:-MD", "/clang:-MF", "/clang:a.d", "a.c" } };
    CHECK((libClangArguments(runtime) == Strings{ "--driver-mode=cl", "-MT", "-DFOO", "-MD", "-DFORGE_KEYS", "/clang:-working-directory=/d" }));
    // After -- libclang reads every argument as an input file, so the -- goes with the source and
    // forge's own arguments stay options.
    CompileCommand dashes{ "/d", "a.c", { "clang-cl", "/DX", "--", "a.c" } };
    CHECK((libClangArguments(dashes) == Strings{ "--driver-mode=cl", "/DX", "-DFORGE_KEYS", "/clang:-working-directory=/d" }));
    // clang-cl's -openmp is OpenMP, not -o with the file `penmp`; to clang it is that file.
    CompileCommand openMpCl{ "/d", "a.c", { "clang-cl", "-openmp", "-openmp:experimental", "-openmp-", "/c", "a.c" } };
    CHECK((libClangArguments(openMpCl) ==
           Strings{ "--driver-mode=cl", "/openmp", "/openmp:experimental", "/openmp-", "-DFORGE_KEYS", "/clang:-working-directory=/d" }));
    CompileCommand openMpGcc{ "/d", "a.c", { "clang", "-openmp", "-c", "a.c" } };
    CHECK((libClangArguments(openMpGcc) == Strings{ "-DFORGE_KEYS", "-working-directory", "/d" }));
#ifdef _WIN32
    // Windows paths ignore case, so a database spelling the file in another case still names the
    // unit.
    CompileCommand otherCase{ "C:/D", "a.c", { "clang", "c:/d/A.C" } };
    CHECK((libClangArguments(otherCase) == Strings{ "-DFORGE_KEYS", "-working-directory", "C:/D" }));
#endif
}

// A unit of toolkit/fixtures/keys/, compiled as a database in that directory would.
CompileCommand keysUnit(std::string file, std::vector<std::string> arguments, std::string compiler = "clang")
{
    arguments.insert(arguments.begin(), std::move(compiler));
    arguments.push_back(file);
    return CompileCommand{ fixturesDirectory() + "keys", std::move(file), std::move(arguments) };
}

void aCleanUnitParsesAndFailuresAreNamedWithTheirLocation()
{
    const LibClang* library = pinnedLibClang();
    if (library == nullptr)
        return;
    // Standard headers resolve (libclang finds clang's resource directory beside the library), and
    // FORGE_KEYS is defined: both units #error without it.
    CHECK(parseUnit(*library, keysUnit("clean.c", { "-c" })).has_value());
    CHECK(parseUnit(*library, keysUnit("clean.cpp", { "-std=c++20", "-c" })).has_value());

    std::string syntax = fixturesDirectory() + "keys/syntax.c";
    auto broken = parseUnit(*library, keysUnit("syntax.c", { "-c" }));
    CHECK(!broken && broken.error().starts_with(syntax + ":3:") && broken.error().find(": error: ") != std::string::npos);

    auto missing = parseUnit(*library, keysUnit("absent.c", { "-c" }));
    CHECK(!missing && missing.error() == fixturesDirectory() + "keys/absent.c: libclang could not parse the unit (error code 1)");

    // A command libclang cannot be given is named, as for the commands that compile it.
    auto unreadable = parseUnit(*library, keysUnit("clean.c", { "@clean.rsp" }));
    CHECK(!unreadable &&
          unreadable.error() == fixturesDirectory() + "keys/clean.c: response files are not supported; expand them in compile_commands.json");
}

void relativePathsResolveAgainstTheDatabaseDirectoryAndClStyleIsRecognised()
{
    const LibClang* library = pinnedLibClang();
    if (library == nullptr)
        return;
    // -Iinclude is relative to the database's directory, not to the tests' working directory.
    CHECK(parseUnit(*library, keysUnit("relative.c", { "-Iinclude", "-c" })).has_value());
    auto without = parseUnit(*library, keysUnit("relative.c", { "-c" }));
    CHECK(!without && without.error().find("relativeHeader.h") != std::string::npos);

    // /D and /I are cl flags only in cl mode, which the compiler's name decides.
    CHECK(parseUnit(*library, keysUnit("clStyle.cpp", { "/c", "/Iinclude", "/DCL_DEFINE", "/std:c++20" }, "C:\\llvm\\bin\\clang-cl.exe")).has_value());
    // /WX does not turn the warnings libclang draws itself into errors (2026-10-27, Windows: it
    // did, for every unit of forge's own database).
    CHECK(parseUnit(*library, keysUnit("clStyle.cpp", { "/c", "/WX", "/Iinclude", "/DCL_DEFINE", "/std:c++20" }, "C:\\llvm\\bin\\clang-cl.exe")).has_value());
}

// Checks a unit of toolkit/fixtures/keys/ and renders what checkUnit found as forge keys prints it
// (formatKeysFinding, paths relative to the fixtures) and a line of counts. cpp: the unit is C++20,
// not C. A unit that does not parse renders its error.
std::string keysReport(const std::string& file, bool cpp)
{
    static KeysSchemaCache cache;
    auto parsed = parseUnit(*pinnedLibClang(), keysUnit(file, cpp ? std::vector<std::string>{ "-std=c++20", "-c" } : std::vector<std::string>{ "-c" }));
    if (!parsed)
        return "parse failed: " + parsed.error() + "\n";
    KeysUnitResult result = checkUnit(**parsed, cache);
    std::string report;
    for (const KeysFinding& finding : result.findings)
        report += formatKeysFinding(finding, fixturesDirectory() + "keys");
    return report + "annotated " + std::to_string(result.annotatedParameters.size()) + ", calls checked " + std::to_string(result.callsChecked.size()) + "\n";
}

// Checks that a report is the expected one, printing both when it is not.
void checkReport(const std::string& actual, const std::string& expected, int line)
{
    if (actual != expected)
        std::fprintf(stderr, "--- actual\n%s--- expected\n%s---\n", actual.c_str(), expected.c_str());
    check(actual == expected, "keys report", __FILE__, line);
}

#define CHECK_REPORT(actual, expected) checkReport(actual, expected, __LINE__)

void aCallTableRowIsCheckedAgainstItsSetInCAndInCpp()
{
    if (pinnedLibClang() == nullptr)
        return;
    // The rows are one header compiled both ways, so the two reports are the same.
    const char* rows = R"keys(callTableRows.h:17:23: error: "solvr.tol" is not in solver.json#/properties (segment "solvr")
callTableRows.h:20:23: error: "solvr.tol" is not in solver.json#/properties (segment "solvr")
callTableRows.h:5:17: note: the key is written here
callTableRows.h:21:5: error: "solvr.method" is not in solver.json#/properties (segment "solvr")
callTableRows.h:6:43: note: the key is written here
callTableRows.h:23:23: error: "solver.metod" is not in solver.json#/properties (segment "metod")
callTableRows.h:25:23: unchecked: not a constant
callTableRows.h:26:23: unchecked: not a constant
annotated 1, calls checked 9
)keys";
    CHECK_REPORT(keysReport("callTable.c", false), rows);
    CHECK_REPORT(keysReport("callTable.cpp", true), rows);
    // Two classes with a method of one name, one reached through a reference, and an unannotated
    // overload.
    CHECK_REPORT(keysReport("methods.cpp", true), R"keys(methods.cpp:15:16: error: "cells" is not in solver.json#/properties/solver/properties
methods.cpp:17:15: error: "tol" is not in solver.json#/properties/mesh/properties
methods.cpp:20:15: error: "cells" is not in solver.json#/properties/solver/properties
annotated 2, calls checked 6
)keys");
}

void aKeyIsFoldedThroughConstantsConditionalsAndStringObjects()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("fold.c", false), R"keys(fold.c:25:16: unchecked: not a constant
fold.c:26:16: unchecked: not a constant
fold.c:28:16: error: "typo" is not in sets.json#/mode
fold.c:29:16: error: "typo" is not in sets.json#/mode
fold.c:30:16: error: "typo1" is not in sets.json#/mode
fold.c:30:16: error: "typo2" is not in sets.json#/mode
fold.c:31:16: unchecked: not a constant
fold.c:33:16: error: "typo" is not in sets.json#/mode
fold.c:35:16: unchecked: not a constant
fold.c:36:16: unchecked: not a constant
fold.c:37:16: error: "typo" is not in sets.json#/mode
fold.c:38:16: unchecked: not a constant (not a narrow string literal)
fold.c:39:16: error: "typo" is not in sets.json#/mode
fold.c:40:16: error: "fa" is not in sets.json#/mode
fold.c:41:16: unchecked: not a constant
fold.c:42:16: unchecked: not a constant
fold.c:43:16: unchecked: not a constant
fold.c:49:20: error: "typo" is not in sets.json#/mode
fold.c:50:20: unchecked: not a constant
annotated 1, calls checked 15
)keys");
    CHECK_REPORT(keysReport("fold.cpp", true), R"keys(fold.cpp:21:16: error: "typo" is not in sets.json#/mode
fold.cpp:22:16: error: "typo" is not in sets.json#/mode
fold.cpp:25:16: error: "typo" is not in sets.json#/mode
fold.cpp:27:16: error: "typo" is not in sets.json#/mode
fold.cpp:28:16: error: "typo" is not in sets.json#/mode
fold.cpp:29:16: unchecked: not a constant
fold.cpp:30:16: unchecked: not a constant
fold.cpp:31:16: unchecked: not a constant
fold.cpp:32:16: unchecked: not a constant
fold.cpp:33:16: error: "typo" is not in sets.json#/mode
fold.cpp:35:16: unchecked: not a constant
fold.cpp:36:16: unchecked: not a constant
fold.cpp:37:14: error: "typo" is not in sets.json#/mode
fold.cpp:39:14: error: "typo" is not in sets.json#/mode
fold.cpp:40:14: unchecked: not a constant
fold.cpp:45:24: unchecked: not a constant
fold.cpp:47:20: error: "typo" is not in sets.json#/mode
annotated 3, calls checked 15
)keys");
}

void aCallBeforeItsDeclarationAndEveryAnnotationOnAParameterAreSeen()
{
    if (pinnedLibClang() == nullptr)
        return;
    // early and late are annotated after the first calls; another tool's annotation sits before or
    // after forge's; a later redeclaration without the annotation keeps it.
    CHECK_REPORT(keysReport("declOrder.c", false), R"keys(declOrder.c:14:14: error: "typo" is not in sets.json#/mode
declOrder.c:15:13: error: "typo" is not in sets.json#/mode
declOrder.c:16:11: error: "typo" is not in sets.json#/mode
declOrder.c:17:16: error: "typo" is not in sets.json#/mode
declOrder.c:18:19: error: "typo" is not in sets.json#/mode
declOrder.c:31:14: error: "typo" is not in sets.json#/mode
declOrder.c:32:13: error: "typo" is not in sets.json#/mode
annotated 5, calls checked 8
)keys");
}

void conflictingReferencesAndParametersThatAreNotStringsAreErrors()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("conflict.c", false),
                 R"keys(conflict.c:6:24: error: parameter 2 of twice has two different forge.keys references, sets.json#/a and sets.json#/b
conflict.c:7:46: error: parameter 1 of sameParameter has two different forge.keys references, sets.json#/a and sets.json#/b
conflict.c:10:17: error: forge.keys on a parameter of type "int", which is not a narrow string (const char*, char*, std::string or std::string_view)
conflict.c:11:11: error: forge.keys on a parameter of type "const wchar_t *", which is not a narrow string (const char*, char*, std::string or std::string_view)
conflict.c:12:15: error: forge.keys on a parameter of type "const char **", which is not a narrow string (const char*, char*, std::string or std::string_view)
conflict.c:13:16: error: annotation "forge.keys:sets.json" has no '#' between the file and the pointer
conflict.c:14:17: error: sets.json#/a/0: reaches a string, neither a properties object nor an array of strings
conflict.c:21:14: error: "typo" is not in sets.json#/a
annotated 4, calls checked 1
)keys");
    // Along an override chain, and the types the contract accepts beside the ones it does not.
    CHECK_REPORT(keysReport("invalid.cpp", true),
                 R"keys(invalid.cpp:11:16: error: parameter 1 of clash has two different forge.keys references, sets.json#/a and sets.json#/b
invalid.cpp:17:17: error: forge.keys on a parameter of type "const std::wstring &", which is not a narrow string (const char*, char*, std::string or std::string_view)
invalid.cpp:18:11: error: forge.keys on a parameter of type "const std::vector<std::string> &", which is not a narrow string (const char*, char*, std::string or std::string_view)
annotated 5, calls checked 0
)keys");
    // The read error is the platform's, so only its place and the file are checked.
    std::string missing = keysReport("missing.c", false);
    CHECK(missing.starts_with("missing.c:3:18: error: cannot read ") && missing.find("absent.json") != std::string::npos &&
          missing.ends_with("annotated 1, calls checked 0\n"));
}

void aReferenceThatIsNotCalledLosesItsRule()
{
    if (pinnedLibClang() == nullptr)
        return;
    // A stored pointer and an address taken lose the rule; libclang does not resolve a callee in
    // parentheses, so `(setMode)(...)` is reported as lost too, never passed silently.
    CHECK_REPORT(keysReport("ruleLost.c", false),
                 R"keys(ruleLost.c:3:36: unchecked: rule lost: setMode has forge.keys but is used here other than as the callee of a call
ruleLost.c:7:40: unchecked: rule lost: setMode has forge.keys but is used here other than as the callee of a call
ruleLost.c:9:16: error: "typo" is not in sets.json#/mode
ruleLost.c:10:6: unchecked: rule lost: setMode has forge.keys but is used here other than as the callee of a call
annotated 1, calls checked 1
)keys");
    // std::bind and a member pointer lose the rule; make_unique and emplace_back are the stated
    // limit.
    CHECK_REPORT(keysReport("bind.cpp", true),
                 R"keys(bind.cpp:14:34: unchecked: rule lost: set has forge.keys but is used here other than as the callee of a call
bind.cpp:15:46: unchecked: rule lost: set has forge.keys but is used here other than as the callee of a call
bind.cpp:20:11: error: "typo" is not in sets.json#/a
annotated 2, calls checked 1
)keys");
}

void aSchemaPathIsRelativeToTheDeclarationAndNotToTheMacro()
{
    if (pinnedLibClang() == nullptr)
        return;
    // MODE_KEY is defined in macros/, beside a sets.json that holds only "decoy".
    CHECK_REPORT(keysReport("macroDir.c", false), R"keys(macroDir.c:8:18: error: "decoy" is not in sets.json#/mode
annotated 1, calls checked 2
)keys");
}

void anOperatorCallsObjectIsNotAnArgument()
{
    if (pinnedLibClang() == nullptr)
        return;
    // Two parameters with different sets, so an argument checked against the next parameter's set
    // fails both ways; a variadic method with one argument too many is not an operator.
    CHECK_REPORT(keysReport("operators.cpp", true), R"keys(operators.cpp:15:7: error: "typoA" is not in sets.json#/a
operators.cpp:16:14: error: "typoB" is not in sets.json#/b
operators.cpp:18:7: error: "inB" is not in sets.json#/a
operators.cpp:19:19: error: "typoB" is not in sets.json#/b
operators.cpp:21:9: error: "inA" is not in sets.json#/plus
operators.cpp:23:17: error: "typo" is not in sets.json#/b
annotated 7, calls checked 10
)keys");
}

void anOverrideAndItsBaseShareTheirRule()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("overrides.cpp", true), R"keys(overrides.cpp:21:16: error: "typo" is not in sets.json#/base
overrides.cpp:23:23: error: "typo" is not in sets.json#/derived
overrides.cpp:25:23: error: "typo" is not in sets.json#/derived
annotated 2, calls checked 5
)keys");
}

void aDefaultArgumentIsCheckedOnceAtItsDeclaration()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("defaults.cpp", true), R"keys(defaults.cpp:4:76: error: "typoDefault" is not in sets.json#/mode
defaults.cpp:8:59: error: "typo" is not in sets.json#/mode
defaults.cpp:9:37: error: "typoSplit" is not in sets.json#/mode
defaults.cpp:15:22: error: "explicit" is not in sets.json#/mode
annotated 4, calls checked 1
)keys");
}

void callsInTemplatesAreCheckedOrReportedUnresolved()
{
    if (pinnedLibClang() == nullptr)
        return;
    // Constructors, static methods and templates with plain arguments resolve; a call with a
    // dependent argument is known by its name only.
    CHECK_REPORT(keysReport("templates.cpp", true), R"keys(templates.cpp:19:18: error: "typo" is not in sets.json#/ctor
templates.cpp:21:28: error: "typo2" is not in sets.json#/ctor
templates.cpp:23:14: error: "typo" is not in sets.json#/a
templates.cpp:25:11: error: "typo" is not in sets.json#/a
templates.cpp:28:13: error: "typo" is not in sets.json#/b
templates.cpp:29:16: error: "typo" is not in sets.json#/b
templates.cpp:36:5: unchecked: call to member cannot be resolved here and a function of that name has forge.keys; its keys are not checked
templates.cpp:37:5: unchecked: call to place cannot be resolved here and a function of that name has forge.keys; its keys are not checked
templates.cpp:39:5: unchecked: call to put cannot be resolved here and a function of that name has forge.keys; its keys are not checked
templates.cpp:40:14: error: "typoPlain" is not in sets.json#/a
templates.cpp:46:14: error: "typoNever" is not in sets.json#/a
annotated 5, calls checked 12
)keys");
}

void aUnitWithoutAnnotatedParametersHasNoFindings()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("clean.c", false), "annotated 0, calls checked 0\n");
    CHECK_REPORT(keysReport("clean.cpp", true), "annotated 0, calls checked 0\n");
}

void anObjectKeyNamesAnObjectAndAHandleTakesTheParametersOfItsObject()
{
    if (pinnedLibClang() == nullptr)
        return;
    // The rows are one header compiled both ways; C++ adds the references, a static local and a
    // handle built from a call.
    const char* rows = R"keys(handlesRows.h:17:18: unchecked: "solver.far" in objects.json#/properties: its schema cannot be read: $ref to another file ("other.json#/far")
handlesRows.h:18:18: error: "solver.tolerance" is not an object in objects.json#/properties
handlesRows.h:19:18: error: "solver.nothing" is not in objects.json#/properties (segment "nothing")
handlesRows.h:20:18: error: "logLevel" is not an object in objects.json#/properties
handlesRows.h:21:18: error: "solver.flag" is not an object in objects.json#/properties
handlesRows.h:22:18: unchecked: "solver.mixed" in objects.json#/properties: its type is an array holding "object" and another type
handlesRows.h:29:22: error: "tolerance" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:30:22: error: "logLevel" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:31:22: error: "solver" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:32:22: error: "basis" is not a parameter of solver.gmres in objects.json#/properties (it is an object)
handlesRows.h:33:22: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:34:22: error: "basis.size" is not a parameter of solver.gmres in objects.json#/properties (a parameter is one name, not a path)
handlesRows.h:36:39: error: "restart" is not a parameter of solver in objects.json#/properties
handlesRows.h:38:44: error: "anything" is not a parameter of solver.free in objects.json#/properties
handlesRows.h:39:44: unchecked: "size" in solver.wide of objects.json#/properties: the walk reaches allOf
handlesRows.h:41:36: error: "restart" is not a parameter of mesh in objects.json#/properties
handlesRows.h:42:36: error: "cells" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:43:22: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:48:15: unchecked: handle is a function parameter
handlesRows.h:49:15: unchecked: handle is a global or static variable
handlesRows.h:50:15: unchecked: handle is a member
handlesRows.h:51:15: unchecked: handle comes from a call to plainCreate, which has no object rule
handlesRows.h:52:15: unchecked: handle is not a call or a local variable
handlesRows.h:55:15: unchecked: handle is written in the function
handlesRows.h:60:15: unchecked: handle's address is taken
handlesRows.h:62:34: unchecked: not a constant
handlesRows.h:63:15: unchecked: handle created from a key that is not a constant
handlesRows.h:65:34: error: "solver.nothing" is not in objects.json#/properties (segment "nothing")
handlesRows.h:66:15: unchecked: handle created from an invalid key
handlesRows.h:68:36: unchecked: "solver.mixed" in objects.json#/properties: its type is an array holding "object" and another type
handlesRows.h:69:15: unchecked: handle created from a key that cannot be checked
handlesRows.h:72:15: unchecked: handle variable has no initializer
handlesRows.h:75:22: unchecked: not a constant
handlesRows.h:76:15: unchecked: handle is a function parameter
handlesRows.h:80:22: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:86:11: unchecked: handle is written in the function
handlesRows.h:91:11: unchecked: handle is written in the function
handlesRows.h:95:11: unchecked: handle is written in the function
handlesRows.h:99:11: unchecked: handle is written in the function
handlesRows.h:103:18: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:104:19: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:111:18: error: "solver.method" is not an object in solver.json#/properties
handlesRows.h:114:34: error: "maxIterations" is not a parameter of solver.tol in solver.json#/properties
handlesRows.h:116:34: error: "absolute" is not a parameter of solver.linear in solver.json#/properties
handlesRows.h:119:17: error: "version" is not an object in lerna.json#/properties
handlesRows.h:122:23: error: "mesage" is not a parameter of command.publish in lerna.json#/properties
)keys";
    CHECK_REPORT(keysReport("handles.c", false), std::string(rows) + "annotated 8, calls checked 59\n");
    CHECK_REPORT(keysReport("handles.cpp", true), std::string(R"keys(handles.cpp:9:78: unchecked: default key of a forge.keys.parameterOf parameter: no handle to check it against
handles.cpp:15:15: unchecked: handle is bound to a non-const reference
handles.cpp:19:31: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handles.cpp:23:15: unchecked: handle is bound to a non-const reference
handles.cpp:27:15: unchecked: handle is bound to a non-const reference
handles.cpp:30:15: unchecked: handle is a global or static variable
handles.cpp:33:24: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handles.cpp:36:37: unchecked: not a constant
handles.cpp:37:15: unchecked: handle created from a key that is not a constant
)keys") + rows + "annotated 9, calls checked 67\n");
}

void anAnnotationOnObjectsAndHandlesThatCannotWorkIsAnErrorAtTheAnnotation()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("objectErrors.c", false), R"keys(objectErrors.c:3:30: error: forge.keys.parameterOf:2 is past the 2 parameters of indexPast
objectErrors.c:4:32: error: forge.keys.parameterOf:1 names the parameter it annotates
objectErrors.c:5:30: error: annotation "forge.keys.parameterOf:x" has an index that is not a number
objectErrors.c:6:34: error: annotation "forge.keys.parameterOf:-1" has an index that is not a number
objectErrors.c:7:31: error: annotation "forge.keys.parameterOf:" has an index that is not a number
objectErrors.c:8:36: error: forge.keys on a parameter of type "int", which is not a narrow string (const char*, char*, std::string or std::string_view)
objectErrors.c:9:17: error: forge.keys.object on objectVoid, which returns void, so there is no handle
objectErrors.c:10:79: error: objectTwice has two forge.keys.object parameters, 1 and 2
objectErrors.c:11:18: error: sets.json#/mode: reaches an array of strings, not a properties object, which forge.keys.object needs
objectErrors.c:12:20: error: annotation "forge.keys.object:objects.json" has no '#' between the file and the pointer
objectErrors.c:13:24: error: forge.keys on a parameter of type "int", which is not a narrow string (const char*, char*, std::string or std::string_view)
objectErrors.c:14:62: error: parameter 1 of objectAndKeys has two different forge.keys references, object objects.json#/properties and objects.json#/properties
objectErrors.c:20:22: error: parameter 1 of objectConflict has two different forge.keys references, object objects.json#/properties and object solver.json#/properties
objectErrors.c:24:45: error: parameter 3 of setConflict has two different forge.keys references, parameterOf 0 and parameterOf 1
objectErrors.c:29:22: error: "logLevel" is not an object in objects.json#/properties
objectErrors.c:30:31: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
annotated 8, calls checked 3
)keys");
}

void anObjectRuleAndAHandleRuleFollowOverridesOperatorsAndMethods()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("objectMethods.cpp", true), R"keys(objectMethods.cpp:14:35: error: both has two forge.keys.object parameters, 1 and 2
objectMethods.cpp:27:24: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
objectMethods.cpp:28:22: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
objectMethods.cpp:29:39: error: "logLevel" is not an object in objects.json#/properties
objectMethods.cpp:32:28: error: "restart" is not a parameter of solver in objects.json#/properties
objectMethods.cpp:36:16: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
objectMethods.cpp:37:8: error: "logLevel" is not an object in objects.json#/properties
objectMethods.cpp:39:15: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
annotated 8, calls checked 14
)keys");
}

void aClassKeyIsCheckedAgainstTheKeySetOfTheObjectsStaticClass()
{
    if (pinnedLibClang() == nullptr)
        return;
    // The class is the object's as written (through `.`, `->`, parentheses and an operator call's
    // argument 0), or the enclosing method's for an implicit this (in a lambda too) and a member's
    // initialiser's class; its own set wins, else each path through its bases stops at the first
    // annotated class, and one set reached twice is one set. An instantiation's bases are its own
    // (Mixin<MeshTag>); a template's dependent base is not known.
    CHECK_REPORT(keysReport("classKeys.cpp", true), R"keys(classKeys.cpp:8:50: unchecked: default key of a forge.keys.classKey parameter: no object to check it against
classKeys.cpp:9:27: unchecked: Configurable has no forge.keys.class key set, nor has any of its bases
classKeys.cpp:16:28: error: "method" is not in solver.json#/properties/mesh/properties
classKeys.cpp:31:25: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:35:25: unchecked: base B of Mixin cannot be resolved, so its key set is unknown
classKeys.cpp:41:9: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:42:15: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:43:31: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:51:16: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:53:15: error: "method" is not in solver.json#/properties/mesh/properties
classKeys.cpp:54:15: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:56:14: error: "method" is not in sets.json#/mode
classKeys.cpp:57:14: unchecked: Both has 2 key sets: solver.json#/properties/solver/properties from SolverTag, solver.json#/properties/mesh/properties from MeshTag
classKeys.cpp:58:14: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:59:14: unchecked: Configurable has no forge.keys.class key set, nor has any of its bases
classKeys.cpp:60:20: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:61:16: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:62:12: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:64:16: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:65:15: error: "method" is not in solver.json#/properties/mesh/properties
annotated 4, calls checked 19
)keys");
}

void aClassKeyOrKeySetThatCannotWorkIsAnErrorAtTheAnnotation()
{
    if (pinnedLibClang() == nullptr)
        return;
    // A class key needs an object: a free function, a constructor and a static method have none. A
    // class whose set is in error, or which has two, leaves its calls unchecked. An annotation on a
    // forward declaration reaches the definition and is reported once.
    CHECK_REPORT(keysReport("classKeyErrors.cpp", true), R"keys(classKeyErrors.cpp:3:19: error: forge.keys.classKey on a parameter of freeFunction, which is not a non-static method, so there is no object to take a key set from
classKeyErrors.cpp:5:12: error: forge.keys.classKey on a parameter of Errors, which is not a non-static method, so there is no object to take a key set from
classKeyErrors.cpp:6:23: error: forge.keys.classKey on a parameter of fixed, which is not a non-static method, so there is no object to take a key set from
classKeyErrors.cpp:7:20: error: forge.keys.class on a parameter of misplaced: it belongs on a class
classKeyErrors.cpp:8:31: error: parameter 1 of both has two different forge.keys references, classKey and sets.json#/mode
classKeyErrors.cpp:11:8: error: forge.keys on the class OnClass: it belongs on a parameter
classKeyErrors.cpp:12:41: error: class Twice has two different forge.keys.class references, sets.json#/mode and sets.json#/a
classKeyErrors.cpp:13:8: error: sets.json#/nothing: pointer "/nothing" reaches nothing at "nothing"
classKeyErrors.cpp:15:8: error: sets.json#/nothing: pointer "/nothing" reaches nothing at "nothing"
classKeyErrors.cpp:20:15: unchecked: Twice has 2 key sets: sets.json#/mode from Twice, sets.json#/a from Twice
classKeyErrors.cpp:21:16: unchecked: the forge.keys.class annotation of Broken is in error
classKeyErrors.cpp:23:18: unchecked: the forge.keys.class annotation of Declared is in error
annotated 2, calls checked 1
)keys");
}

// A temporary git repository for `forge keys`: the fixtures named in copied, the files in written
// (name, text), and a compile_commands.json with absolute paths listing units in order.
struct KeysRepo {
    std::string dir;
    std::string root;
};

// repo's compile_commands.json, one entry per unit in order: absolute paths, the flags given for
// the unit after the compiler, then -c and the unit.
void writeKeysDatabase(const KeysRepo& repo, const std::vector<std::pair<std::string, std::vector<std::string>>>& units)
{
    JsonWriter json;
    json.beginArray();
    for (const auto& [unit, flags] : units) {
        std::string path = repo.root + "/" + unit;
        json.beginObject().key("directory").string(repo.root).key("file").string(path).key("arguments").beginArray().string("clang");
        if (unit.ends_with(".cpp"))
            json.string("-std=c++20");
        for (const std::string& flag : flags)
            json.string(flag);
        json.string("-c").string(path).endArray().endObject();
    }
    json.endArray();
    writeFixture(repo.root + "/compile_commands.json", json.text() + "\n");
}

KeysRepo makeKeysRepo(const std::vector<std::string>& copied, const std::vector<std::pair<std::string, std::string>>& written, const std::vector<std::string>& units)
{
    KeysRepo repo;
    repo.dir = makeTempDir();
    for (const std::string& name : copied) {
        auto bytes = readFile(fixturesDirectory() + "keys/" + name);
        CHECK(bytes.has_value());
        if (bytes)
            writeFixture(repo.dir + name, *bytes);
    }
    for (const auto& [name, text] : written) {
        std::filesystem::create_directories(std::filesystem::path(repo.dir + name).parent_path());
        writeFixture(repo.dir + name, text);
    }
    runGit(repo.dir, { "-c", "core.autocrlf=false", "init", "-q" }, __LINE__);
    repo.root = std::string(trim(runGit(repo.dir, { "rev-parse", "--show-toplevel" }, __LINE__)));
    std::vector<std::pair<std::string, std::vector<std::string>>> flagged;
    for (const std::string& unit : units)
        flagged.push_back({ unit, {} });
    writeKeysDatabase(repo, flagged);
    return repo;
}

// `forge keys args...` run in repo's folder.
Result runKeys(const KeysRepo& repo, std::vector<std::string_view> args)
{
    args.insert(args.begin(), "keys");
    Result result;
    withCurrentDirectory(repo.dir, [&] { result = runForge(args); });
    return result;
}

// The stderr summary line (keys design, "Command") for the counts. cached: the units taken from the
// cache.
std::string keysSummary(int units, int annotated, int calls, int notInSet, int unchecked, int errors, int cached = 0)
{
    return "forge keys: " + std::to_string(units) + " units (" + std::to_string(cached) + " from the cache), " + std::to_string(annotated) + " annotated parameters, " + std::to_string(calls) +
           " calls checked, " + std::to_string(notInSet) + " keys not in their set, " + std::to_string(unchecked) + " unchecked, " +
           std::to_string(errors) + " errors\n";
}

// The first lines of every unit: forgeKey.h's macro and a setMode whose key is one of sets.json's
// "mode" strings.
const std::string keysPrelude = "#include \"forgeKey.h\"\n\nvoid setMode(int unused, FORGE_KEY(\"sets.json#/mode\") const char* mode);\n\n";

const std::vector<std::string> keysSupport = { "forgeKey.h", "sets.json" };

void aTypoIsPrintedWithItsLocationAndFailsTheRun()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fast\");\n    setMode(0, \"fsat\");\n}\n" } }, { "typo.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out == "typo.c:8:16: error: \"fsat\" is not in sets.json#/mode\n");
    CHECK(r.err == "forge keys: 1 of 1: typo.c\n" + keysSummary(1, 1, 2, 1, 0, 0));
    removeAll(repo.dir);
}

void aCleanUnitPrintsNothingAndPasses()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "ok.c", keysPrelude + "void ok(void)\n{\n    setMode(0, \"fast\");\n}\n" } }, { "ok.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 0);
    CHECK(r.out.empty());
    CHECK(r.err.ends_with(keysSummary(1, 1, 1, 0, 0, 0)));
    removeAll(repo.dir);
}

void anUncheckedPlaceIsPrintedAndDoesNotFailTheRun()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "unchecked.c", keysPrelude + "void unchecked(const char* runtime)\n{\n    setMode(0, runtime);\n}\n" } }, { "unchecked.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 0);
    CHECK(r.out == "unchecked.c:7:16: unchecked: not a constant\n");
    CHECK(r.err.ends_with(keysSummary(1, 1, 0, 0, 1, 0)));
    removeAll(repo.dir);
}

void aKeyWrittenInAMacroBodyGetsANoteAtItsSpelling()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "macro.c", keysPrelude + "#define SLOW_MODE() setMode(0, \"slwo\")\n\nvoid macro(void)\n{\n    SLOW_MODE();\n}\n" } }, { "macro.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out == "macro.c:9:5: error: \"slwo\" is not in sets.json#/mode\nmacro.c:5:32: note: the key is written here\n");
    removeAll(repo.dir);
}

void aCallInAHeaderIsReportedOncePerRun()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "common.h", keysPrelude + "static inline void shared(void)\n{\n    setMode(0, \"slwo\");\n}\n" },
                                   { "unitA.c", "#include \"common.h\"\n" },
                                   { "unitB.c", "#include \"common.h\"\n" } },
                                 { "unitA.c", "unitB.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out == "common.h:7:16: error: \"slwo\" is not in sets.json#/mode\n");
    // The header's parameter and call are one each, not one per unit including it (keys design,
    // "Command"); a run from the cache says the same.
    CHECK(r.err.ends_with(keysSummary(2, 1, 1, 1, 0, 0)));
    Result again = runKeys(repo, {});
    CHECK(again.code == 1);
    CHECK(again.out == r.out);
    CHECK(again.err.ends_with(keysSummary(2, 1, 1, 1, 0, 0, 2)));
    removeAll(repo.dir);
}

void anUnparsableUnitIsAnErrorAndTheRestAreStillChecked()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "bad.c", "int broken = ;\n" }, { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fast\");\n    setMode(0, \"fsat\");\n}\n" } },
                                 { "bad.c", "typo.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out == "typo.c:8:16: error: \"fsat\" is not in sets.json#/mode\n");
    CHECK(r.err.find("\nbad.c:1:14: error: expected expression\n") != std::string::npos);
    CHECK(r.err.ends_with(keysSummary(2, 1, 2, 1, 0, 1)));
    removeAll(repo.dir);
}

void aSchemaErrorAtAnAnnotationGoesToStderr()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "schema.c", "#include \"forgeKey.h\"\n\nvoid setThing(FORGE_KEY(\"sets.json#/nope\") const char* key);\n" } }, { "schema.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err.find("\nschema.c:3:15: error: sets.json#/nope: pointer \"/nope\" reaches nothing at \"nope\"\n") != std::string::npos);
    CHECK(r.err.ends_with(keysSummary(1, 1, 0, 0, 0, 1)));
    removeAll(repo.dir);
}

void aRunWithoutAnyAnnotatedParameterIsAnError()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo({ "clean.c" }, {}, { "clean.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err.find("forge keys: no parameter carries forge.keys: is the codebase's macro defined when FORGE_KEYS is?\n") != std::string::npos);
    CHECK(r.err.ends_with(keysSummary(1, 0, 0, 0, 0, 1)));
    removeAll(repo.dir);
}

void pathsNameTheUnitsToCheckAndAnUnknownPathIsAnError()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fsat\");\n}\n" },
                                   { "unchecked.c", keysPrelude + "void unchecked(const char* runtime)\n{\n    setMode(0, runtime);\n}\n" } },
                                 { "typo.c", "unchecked.c" });
    Result one = runKeys(repo, { "unchecked.c" });
    CHECK(one.code == 0);
    CHECK(one.out == "unchecked.c:7:16: unchecked: not a constant\n");
    CHECK(one.err.ends_with(keysSummary(1, 1, 0, 0, 1, 0)));
    Result both = runKeys(repo, { "typo.c", "unchecked.c" });
    CHECK(both.code == 1);
    CHECK(both.out == "typo.c:7:16: error: \"fsat\" is not in sets.json#/mode\nunchecked.c:7:16: unchecked: not a constant\n");
    Result absent = runKeys(repo, { "absent.c" });
    CHECK(absent.code == 1);
    CHECK(absent.out.empty());
    CHECK(absent.err == "forge keys: absent.c: not a unit in compile_commands.json\n");
    removeAll(repo.dir);
}

void aMissingLibclangIsTheRunsError()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "ok.c", keysPrelude + "void ok(void)\n{\n    setMode(0, \"fast\");\n}\n" } }, { "ok.c" });
    // Points the toolchain cache at an empty folder for the one run.
    std::string empty = makeTempDir();
#ifdef _WIN32
    const char* variable = "LOCALAPPDATA";
#else
    const char* variable = "XDG_CACHE_HOME";
#endif
    std::optional<std::string> saved = getEnvVar(variable);
#ifdef _WIN32
    _putenv_s(variable, empty.c_str());
#else
    setenv(variable, empty.c_str(), 1);
#endif
    Result r = runKeys(repo, {});
#ifdef _WIN32
    _putenv_s(variable, saved ? saved->c_str() : "");
#else
    if (saved)
        setenv(variable, saved->c_str(), 1);
    else
        unsetenv(variable);
#endif
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err.starts_with("forge keys: cannot load libclang from " + empty));
    CHECK(r.err.find("fetchLlvm.sh") != std::string::npos);
    CHECK(r.err.find(" units (") == std::string::npos);
    removeAll(empty);
    removeAll(repo.dir);
}

// err with the number of units from the cache removed from its summary, so that a run with a cache
// and a run without compare.
std::string withoutCacheCount(std::string err)
{
    std::size_t open = err.find(" units (");
    std::size_t close = err.find(" from the cache)", open);
    if (open != std::string::npos && close != std::string::npos)
        err.erase(open + 8, close - open - 8);
    return err;
}

// Runs forge keys on repo as a user's next run goes, then once more with build/keys deleted, and
// checks that the first took exactly cached of units from the cache and printed and counted what
// the second did (keys design, "Tests, written first"). Leaves the cache as the second run made it.
void checkAgainstAFreshRun(const KeysRepo& repo, int units, int cached, int line)
{
    Result warm = runKeys(repo, {});
    removeAll(repo.root + "/build/keys/");
    Result fresh = runKeys(repo, {});
    if (warm.out != fresh.out || withoutCacheCount(warm.err) != withoutCacheCount(fresh.err))
        std::fprintf(stderr, "--- from the cache\n%s%s--- fresh\n%s%s---\n", warm.out.c_str(), warm.err.c_str(), fresh.out.c_str(), fresh.err.c_str());
    check(warm.code == fresh.code && warm.out == fresh.out && withoutCacheCount(warm.err) == withoutCacheCount(fresh.err), "a cached run equals a fresh one",
          __FILE__, line);
    std::string expected = " " + std::to_string(units) + " units (" + std::to_string(cached) + " from the cache), ";
    check(warm.err.find(expected) != std::string::npos, "the units taken from the cache", __FILE__, line);
    if (warm.err.find(expected) == std::string::npos)
        std::fprintf(stderr, "wanted%s in:\n%s", expected.c_str(), warm.err.c_str());
    check(fresh.err.find(" units (0 from the cache), ") != std::string::npos, "a fresh run takes nothing from the cache", __FILE__, line);
}

#define CHECK_AGAINST_FRESH(repo, units, cached) checkAgainstAFreshRun(repo, units, cached, __LINE__)

void aSecondRunWithNothingChangedTakesEveryUnitFromTheCache()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fsat\");\n}\n" },
                                   { "unchecked.c", keysPrelude + "void unchecked(const char* runtime)\n{\n    setMode(0, runtime);\n}\n" },
                                   { "ok.c", keysPrelude + "void ok(void)\n{\n    setMode(0, \"fast\");\n}\n" } },
                                 { "typo.c", "unchecked.c", "ok.c" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 1);
    CHECK(first.out == "typo.c:7:16: error: \"fsat\" is not in sets.json#/mode\nunchecked.c:7:16: unchecked: not a constant\n");
    CHECK(first.err.ends_with(keysSummary(3, 1, 2, 1, 1, 0, 0)));
    Result second = runKeys(repo, {});
    CHECK(second.code == 1);
    CHECK(second.out == first.out);
    CHECK(second.err.ends_with(keysSummary(3, 1, 2, 1, 1, 0, 3)));
    removeAll(repo.dir);
}

void aChangedHeaderRechecksOnlyTheUnitsThatIncludeIt()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string own = keysPrelude + "void own(void)\n{\n    setMode(0, \"slow\");\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "common.h", keysPrelude + "static inline void shared(void)\n{\n    setMode(0, \"fast\");\n}\n" },
                                   { "a.c", "#include \"common.h\"\n" },
                                   { "b.c", "#include \"common.h\"\n" },
                                   { "c.c", own } },
                                 { "a.c", "b.c", "c.c" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/common.h", keysPrelude + "static inline void shared(void)\n{\n    setMode(0, \"slwo\");\n}\n");
    CHECK_AGAINST_FRESH(repo, 3, 1);
    Result changed = runKeys(repo, {});
    CHECK(changed.out == "common.h:7:16: error: \"slwo\" is not in sets.json#/mode\n");
    // The unit's own file is one of the files its key covers.
    writeFixture(repo.root + "/c.c", keysPrelude + "void own(void)\n{\n    setMode(0, \"slwo\");\n}\n");
    CHECK_AGAINST_FRESH(repo, 3, 2);
    removeAll(repo.dir);
}

void aChangedSchemaRechecksOnlyTheUnitsThatReachedIt()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string call = "void f(void)\n{\n    setMode(0, \"slow\");\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "other.json", R"({"mode": ["fast", "slow"]})" },
                                   { "a.c", keysPrelude + call },
                                   { "b.c", "#include \"forgeKey.h\"\n\nvoid setMode(int unused, FORGE_KEY(\"other.json#/mode\") const char* mode);\n\n" + call },
                                   { "c.c", keysPrelude + call } },
                                 { "a.c", "b.c", "c.c" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/other.json", R"({"mode": ["fast"]})");
    CHECK_AGAINST_FRESH(repo, 3, 2);
    Result changed = runKeys(repo, {});
    CHECK(changed.out == "b.c:7:16: error: \"slow\" is not in other.json#/mode\n");
    // A schema file two units reach is in the key of both, though a run reads it once.
    writeFixture(repo.root + "/sets.json", R"({"mode": ["fast"]})");
    CHECK_AGAINST_FRESH(repo, 3, 1);
    Result both = runKeys(repo, {});
    CHECK(both.out == "a.c:7:16: error: \"slow\" is not in sets.json#/mode\nb.c:7:16: error: \"slow\" is not in other.json#/mode\nc.c:7:16: error: \"slow\" is not in sets.json#/mode\n");
    removeAll(repo.dir);
}

void aChangedClassKeySetRechecksTheUnitsThatDeclareTheClass()
{
    if (pinnedLibClang() == nullptr)
        return;
    auto unit = [](const std::string& schema) {
        return "#include \"forgeKey.h\"\n\nstruct Configurable {\n    void set(FORGE_CLASS_KEY const char* key);\n};\nstruct FORGE_KEY_SET(\"" + schema +
               "#/mode\") Solver : Configurable {};\n\nvoid f(Solver& solver)\n{\n    solver.set(\"slow\");\n}\n";
    };
    KeysRepo repo = makeKeysRepo(keysSupport, { { "class.json", R"({"mode": ["fast", "slow"]})" }, { "a.cpp", unit("class.json") }, { "b.cpp", unit("sets.json") } },
                                 { "a.cpp", "b.cpp" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/class.json", R"({"mode": ["fast"]})");
    CHECK_AGAINST_FRESH(repo, 2, 1);
    Result changed = runKeys(repo, {});
    CHECK(changed.out == "a.cpp:10:16: error: \"slow\" is not in class.json#/mode\n");
    removeAll(repo.dir);
}

void aSchemaFileThatWasMissingAndNowExistsRechecksItsUnit()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "a.c", keysPrelude + "void f(void)\n{\n    setMode(0, \"slow\");\n}\n" },
                                   { "b.c",
                                     "#include \"forgeKey.h\"\n\nvoid setMode(int unused, FORGE_KEY(\"later.json#/mode\") const char* mode);\n\nvoid f(void)\n{\n    setMode(0, \"slow\");\n}\n" } },
                                 { "a.c", "b.c" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 1);
    CHECK(first.err.find("b.c:3:") != std::string::npos && first.err.find("later.json") != std::string::npos);
    writeFixture(repo.root + "/later.json", R"({"mode": ["fast"]})");
    CHECK_AGAINST_FRESH(repo, 2, 1);
    Result now = runKeys(repo, {});
    CHECK(now.out == "b.c:7:16: error: \"slow\" is not in later.json#/mode\n");
    removeAll(repo.dir);
}

void aChangedCompileCommandRechecksOnlyItsUnit()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string unit = keysPrelude + "void f(void)\n{\n    setMode(0, KEY);\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport, { { "a.c", unit }, { "b.c", unit } }, { "a.c", "b.c" });
    writeKeysDatabase(repo, { { "a.c", { "-DKEY=\"fast\"" } }, { "b.c", { "-DKEY=\"fast\"" } } });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeKeysDatabase(repo, { { "a.c", { "-DKEY=\"fsat\"" } }, { "b.c", { "-DKEY=\"fast\"" } } });
    CHECK_AGAINST_FRESH(repo, 2, 1);
    Result changed = runKeys(repo, {});
    CHECK(changed.out.starts_with("a.c:7:16: error: \"fsat\" is not in sets.json#/mode\n"));
    removeAll(repo.dir);
}

// Two database entries of one source are two units with a cache slot each. Keyed by the source
// alone, each entry's result replaced the other's and a second run took neither from the cache.
void entriesOfOneSourceAreCachedApart()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "a.c", keysPrelude + "void f(void)\n{\n    setMode(0, KEY);\n}\n" } }, {});
    writeKeysDatabase(repo, { { "a.c", { "-DKEY=\"fast\"" } }, { "a.c", { "-DKEY=\"slow\"" } } });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    CHECK_AGAINST_FRESH(repo, 2, 2);
    removeAll(repo.dir);
}

void aShadowingHeaderInAnEarlierIncludeDirectoryRechecksTheUnitsThatNameIt()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string unit = "#include \"forgeKey.h\"\n#include <mode.h>\n\nvoid setMode(int unused, FORGE_KEY(\"sets.json#/mode\") const char* mode);\n\nvoid f(void)\n{\n    setMode(0, KEY);\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "inc1/unrelated.h", "\n" }, { "inc2/mode.h", "#define KEY \"fast\"\n" }, { "a.c", unit }, { "a2.c", unit }, { "b.c", unit } },
                                 { "a.c", "a2.c", "b.c" });
    // a.c names the directories joined to their option, a2.c as the next argument and through
    // another option; b.c names only the later one, so a header placed in the earlier one cannot
    // shadow for it.
    writeKeysDatabase(repo, { { "a.c", { "-Iinc1", "-Iinc2" } }, { "a2.c", { "-I", "inc1", "-isystem", "inc2" } }, { "b.c", { "-Iinc2" } } });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/inc1/mode.h", "#define KEY \"fsat\"\n");
    CHECK_AGAINST_FRESH(repo, 3, 1);
    Result shadowed = runKeys(repo, {});
    CHECK(shadowed.out.starts_with("a.c:"));
    CHECK(shadowed.out.find("a2.c:") != std::string::npos);
    CHECK(shadowed.out.find("b.c:") == std::string::npos);
    CHECK(shadowed.out.find("\"fsat\" is not in sets.json#/mode") != std::string::npos);
    removeAll(repo.dir);
}

// A quoted include is looked up beside the including file before any include directory, so a header
// placed there shadows the one found through -I although the command names no new directory.
void aHeaderBesideTheIncludingFileThatShadowsAQuotedIncludeRechecksTheUnit()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string unit = "#include \"forgeKey.h\"\n#include \"sub/use.h\"\n\nvoid setMode(int unused, FORGE_KEY(\"sets.json#/mode\") const char* mode);\n\nvoid f(void)\n{\n    setMode(0, KEY);\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport, { { "inc/mode.h", "#define KEY \"fast\"\n" }, { "sub/use.h", "#include \"mode.h\"\n" }, { "a.c", unit }, { "b.c", unit } },
                                 { "a.c", "b.c" });
    writeKeysDatabase(repo, { { "a.c", { "-Iinc" } }, { "b.c", { "-Iinc" } } });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/sub/mode.h", "#define KEY \"fsat\"\n");
    CHECK_AGAINST_FRESH(repo, 2, 0);
    Result shadowed = runKeys(repo, {});
    CHECK(shadowed.out.starts_with("a.c:8:16: error: \"fsat\" is not in sets.json#/mode\n"));
    CHECK(shadowed.out.find("b.c:8:16: error: \"fsat\" is not in sets.json#/mode\n") != std::string::npos);
    removeAll(repo.dir);
}

std::string includeDirectoriesHash(const CompileCommand& command, std::string_view relativeTo)
{
    Hasher hasher;
    hashIncludeDirectories(hasher, command, relativeTo);
    return hasher.hex();
}

void everyIncludeDirectoryOptionTheDesignListsKeysTheDirectorysFileNames()
{
    std::string dir = makeTempDir();
    std::filesystem::create_directories(dir + "d");
    using Flags = std::vector<std::string>;
    const std::vector<Flags> forms = { { "-Id" }, { "-I", "d" }, { "-isystemd" }, { "-isystem", "d" }, { "-iquoted" }, { "-iquote", "d" }, { "-idirafterd" }, { "-idirafter", "d" }, { "/Id" }, { "/I", "d" }, { "/imsvcd" }, { "/imsvc", "d" }, { "/external:Id" }, { "/external:I", "d" }, { "-external:Id" }, { "-external:I", "d" } };
    int added = 0;
    for (const Flags& flags : forms) {
        CompileCommand command{ dir, "a.c", { "clang" } };
        command.arguments.insert(command.arguments.end(), flags.begin(), flags.end());
        command.arguments.insert(command.arguments.end(), { "-c", "a.c" });
        std::string before = includeDirectoriesHash(command, dir);
        writeFixture(dir + "d/h" + std::to_string(++added) + ".h", "\n");
        if (includeDirectoriesHash(command, dir) == before)
            std::fprintf(stderr, "the include directory option %s is not read\n", flags.front().c_str());
        CHECK(includeDirectoriesHash(command, dir) != before);
    }
    // A flag that is not an include directory option does not name the directory, and a relative
    // one is taken relative to the directory given.
    CompileCommand other{ dir, "a.c", { "clang", "-DX=d", "-c", "a.c" } };
    std::string before = includeDirectoriesHash(other, dir);
    writeFixture(dir + "d/another.h", "\n");
    CHECK(includeDirectoriesHash(other, dir) == before);
    CompileCommand relative{ dir, "a.c", { "clang", "-Id", "-c", "a.c" } };
    before = includeDirectoriesHash(relative, dir + "elsewhere");
    writeFixture(dir + "d/yetAnother.h", "\n");
    CHECK(includeDirectoriesHash(relative, dir + "elsewhere") == before);
    CHECK(includeDirectoriesHash(relative, dir) != before);
    removeAll(dir);
}

void aUnitKeyFollowsEveryInputItIsMadeOf()
{
    std::string dir = makeTempDir();
    std::filesystem::create_directories(dir + "inc");
    writeFixture(dir + "header.h", "one\n");
    writeFixture(dir + "schema.json", "{}");
    // Relative to dir, which is not forge's working directory here.
    CompileCommand command{ dir, "a.c", { "clang", "-Iinc", "-c", "a.c" } };
    std::vector<std::string> inclusions = { dir + "header.h" };
    std::set<std::string> schemas = { dir + "schema.json" };
    auto base = unitKey("clang version 23.1.1", command, inclusions, schemas);
    CHECK(base && base == unitKey("clang version 23.1.1", command, inclusions, schemas));
    // A command libclang cannot be given has no key, so no stored result matches it.
    CHECK(!unitKey("clang version 23.1.1", CompileCommand{ dir, "a.c", { "clang", "@a.rsp", "a.c" } }, inclusions, schemas));
    CHECK(base != unitKey("clang version 23.1.2", command, inclusions, schemas));
    CompileCommand otherArguments = command;
    otherArguments.arguments.push_back("-DX");
    CHECK(base != unitKey("clang version 23.1.1", otherArguments, inclusions, schemas));
    CHECK(base != unitKey("clang version 23.1.1", command, {}, schemas));
    CHECK(base != unitKey("clang version 23.1.1", command, inclusions, {}));
    // The end of one list does not run into the start of the next.
    CHECK(unitKey("v", command, { dir + "header.h" }, {}) != unitKey("v", command, {}, { dir + "header.h" }));
    writeFixture(dir + "header.h", "two\n");
    CHECK(base != unitKey("clang version 23.1.1", command, inclusions, schemas));
    writeFixture(dir + "header.h", "one\n");
    CHECK(base == unitKey("clang version 23.1.1", command, inclusions, schemas));
    writeFixture(dir + "schema.json", "{ }");
    CHECK(base != unitKey("clang version 23.1.1", command, inclusions, schemas));
    writeFixture(dir + "schema.json", "{}");
    std::set<std::string> missing = { dir + "later.json" };
    auto absent = unitKey("clang version 23.1.1", command, inclusions, missing);
    writeFixture(dir + "later.json", "{}");
    CHECK(absent != unitKey("clang version 23.1.1", command, inclusions, missing));
    auto listed = unitKey("clang version 23.1.1", command, inclusions, schemas);
    writeFixture(dir + "inc/shadow.h", "\n");
    CHECK(listed != unitKey("clang version 23.1.1", command, inclusions, schemas));
    // Beside a file read, only a name that could shadow an include counts: one equal, case aside,
    // to a component of a path read; a build output there does not.
    std::filesystem::create_directories(dir + "sub");
    writeFixture(dir + "sub/use.h", "\n");
    std::vector<std::string> nested = { dir + "header.h", dir + "sub/use.h" };
    auto beside = unitKey("v", command, nested, {});
    writeFixture(dir + "sub/use.o", "\n");
    CHECK(beside == unitKey("v", command, nested, {}));
    writeFixture(dir + "sub/HEADER.h", "\n");
    CHECK(beside != unitKey("v", command, nested, {}));
    removeAll(dir);
}

// Sets the environment variable name to value, or unsets it for nothing, until the end of the
// scope.
struct ScopedVariable {
    std::string name;
    std::optional<std::string> saved;
    ScopedVariable(std::string variable, const std::optional<std::string>& value) : name(std::move(variable)), saved(getEnvVar(name.c_str()))
    {
        set(value);
    }
    ~ScopedVariable() { set(saved); }
    void set(const std::optional<std::string>& value)
    {
#ifdef _WIN32
        _putenv_s(name.c_str(), value ? value->c_str() : "");
#else
        if (value)
            setenv(name.c_str(), value->c_str(), 1);
        else
            unsetenv(name.c_str());
#endif
    }
};

// What every unit of a run shares changes with each of its inputs: forge's identity, the command,
// the root, libclang, the keyed options and each variable clang's include search reads.
void aRunContextFollowsEveryInputItIsMadeOf()
{
    const std::vector<std::string> none;
    auto context = [&](std::string_view identity, std::string_view command, std::string_view root, std::string_view libclang,
                       const std::vector<std::string>& options) { return resultCacheContext(identity, command, root, libclang, options); };
    const std::string base = context("forge", "layout", "C:/repo", "libclang 23.1.1", none);
    CHECK(base == context("forge", "layout", "C:/repo", "libclang 23.1.1", none));
    CHECK(base != context("another forge", "layout", "C:/repo", "libclang 23.1.1", none));
    CHECK(base != context("forge", "odr", "C:/repo", "libclang 23.1.1", none));
    CHECK(base != context("forge", "layout", "C:/elsewhere", "libclang 23.1.1", none));
    CHECK(base != context("forge", "layout", "C:/repo", "libclang 23.1.2", none));
    CHECK(base != context("forge", "layout", "C:/repo", "libclang 23.1.1", { "--include-all" }));
    const std::vector<std::string> thrown = { "--check", "noexcept-throw" }, sliced = { "--check", "object-slicing" };
    CHECK(context("forge", "traps", "C:/repo", "libclang 23.1.1", thrown) != context("forge", "traps", "C:/repo", "libclang 23.1.1", sliced));
    for (std::string_view variable : resultCacheEnvironment) {
        ScopedVariable changed(std::string(variable), "C:/forge-test-include");
        if (context("forge", "layout", "C:/repo", "libclang 23.1.1", none) == base)
            std::fprintf(stderr, "the variable %.*s is not keyed\n", static_cast<int>(variable.size()), variable.data());
        CHECK(context("forge", "layout", "C:/repo", "libclang 23.1.1", none) != base);
    }
    CHECK(base == context("forge", "layout", "C:/repo", "libclang 23.1.1", none));
    // forge's identity is a hash of the bytes of the executable that runs.
    auto identity = forgeIdentity();
    auto bytes = readFile(testExecutablePath());
    Hasher expected;
    if (bytes)
        expected.add(*bytes);
    CHECK(identity && bytes && *identity == expected.hex());
}

// Of a run's arguments, the options a result depends on are keyed, with their values, and the unit
// paths and the options listed as unkeyed are not; a valued option missing from the list would key
// its value as a path, and is named instead.
void keyedArgumentsLeaveOutPathsAndTheOptionsThatOnlySelectOrShape()
{
    using Views = std::vector<std::string_view>;
    const Views valued = { "--check", "-j", "--base" };
    const Views unkeyed = { "-j", "--text", "--all", "--base" };
    const std::vector<std::string> paths = { "a.cpp", "b.cpp" };
    auto keyed = keyedArguments(Views{ "--check", "x", "a.cpp", "-j", "4", "--include-all", "--check=y", "--text", "--base", "main", "b.cpp" }, valued,
                                unkeyed, paths);
    const std::vector<std::string> expected = { "--check", "x", "--include-all", "--check=y" };
    CHECK(keyed && *keyed == expected);
    auto missing = keyedArguments(Views{ "--top", "5", "a.cpp", "b.cpp" }, valued, unkeyed, paths);
    CHECK(!missing && missing.error().starts_with("cannot key the cache"));
}

// A stored result is reused while the key of what is on disk matches the one it was stored under,
// and not once any input of the key changes; a slot that is not what store writes is a miss.
void aStoredResultIsReusedOnlyWhileItsKeyHolds()
{
    std::string dir = makeTempDir();
    std::filesystem::create_directories(dir + "inc");
    writeFixture(dir + "a.h", "one\n");
    writeFixture(dir + "extra.json", "{}");
    CompileCommand command{ dir, "a.c", { "clang-cl", "-Iinc", "/external:env:FORGE_TEST_EXTERNAL", "-c", "a.c" } };
    const std::vector<KeyedFile> files = { { dir + "a.h", contentHash("one\n") } };
    const std::vector<std::string> extra = { dir + "extra.json" };
    auto write = [](JsonWriter& json) { json.beginObject().key("n").integer(1).endObject(); };
    auto hit = [&](const std::string& context) {
        ResultCache cache(dir, "test", context);
        auto stored = cache.load(command);
        return stored && stored->isObject() && stored->get("n") != nullptr;
    };
    {
        ResultCache cache(dir, "test", "context");
        CHECK(cache.store(command, files, extra, write).has_value());
        CHECK(filesInDir(dir + "build/test/").size() == 1);
    }
    CHECK(hit("context"));
    CHECK(!hit("another context"));
    writeFixture(dir + "a.h", "two\n");
    CHECK(!hit("context"));
    writeFixture(dir + "a.h", "one\n");
    CHECK(hit("context"));
    writeFixture(dir + "extra.json", "{ }");
    CHECK(!hit("context"));
    writeFixture(dir + "extra.json", "{}");
    CHECK(hit("context"));
    {
        ScopedVariable external("FORGE_TEST_EXTERNAL", "C:/forge-test-include");
        CHECK(!hit("context"));
    }
    CHECK(hit("context"));
    writeFixture(dir + "inc/a.h", "shadow\n");
    CHECK(!hit("context"));
    std::filesystem::remove(pathFromUtf8(dir + "inc/a.h"));
    CHECK(hit("context"));
    // Contents a parse read that differ from the file on disk now, as when the file was edited
    // while the unit was parsed, are a miss.
    {
        ResultCache cache(dir, "test", "context");
        CHECK(cache.store(command, std::vector<KeyedFile>{ { dir + "a.h", contentHash("edited during the parse\n") } }, extra, write).has_value());
    }
    CHECK(!hit("context"));
    {
        ResultCache cache(dir, "test", "context");
        CHECK(cache.store(command, files, extra, write).has_value());
    }
    const std::string slot = dir + "build/test/" + filesInDir(dir + "build/test/").front();
    auto text = readFile(slot);
    CHECK(hit("context") && text);
    for (std::string field : { "\"key\"", "\"files\"", "\"extraFiles\"", "\"result\"" }) {
        std::string lacking = *text;
        lacking.replace(lacking.find(field), field.size(), "\"other\"");
        writeFixture(slot, lacking);
        CHECK(!hit("context"));
    }
    writeFixture(slot, text->substr(0, text->size() / 2));
    CHECK(!hit("context"));
    removeAll(dir);
}

void aSlotThatDoesNotParseOrLacksAFieldIsRecomputedAndNotTrusted()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fsat\");\n}\n" },
                                   { "ok.c", keysPrelude + "void ok(void)\n{\n    setMode(0, \"fast\");\n}\n" } },
                                 { "typo.c", "ok.c" });
    Result first = runKeys(repo, {});
    CHECK(first.out == "typo.c:7:16: error: \"fsat\" is not in sets.json#/mode\n");
    std::string slots = repo.root + "/build/keys/";
    CHECK(filesInDir(slots).size() == 2);
    auto corrupt = [&](auto transform) {
        for (const std::string& name : filesInDir(slots)) {
            auto text = readFile(slots + name);
            CHECK(text.has_value());
            if (text)
                writeFixture(slots + name, transform(*text));
        }
    };
    corrupt([](const std::string&) { return std::string("not json"); });
    CHECK_AGAINST_FRESH(repo, 2, 0);
    corrupt([](const std::string& text) { return text.substr(0, text.size() / 2); });
    CHECK_AGAINST_FRESH(repo, 2, 0);
    // Valid JSON with every field but one: the findings are not there to be trusted.
    corrupt([](std::string text) {
        std::size_t at = text.find("\"findings\"");
        if (at != std::string::npos)
            text.replace(at, 10, "\"findingz\"");
        return text;
    });
    CHECK_AGAINST_FRESH(repo, 2, 0);
    removeAll(repo.dir);
}

void keysHelpIsUsageOnStdoutAndAnUnknownOptionIsNamed()
{
    Result help = runForge({ "keys", "--help" });
    CHECK(help.code == 0 && help.out.starts_with("usage: forge keys") && help.err.empty());
    CHECK(runForge({ "keys", "-h" }).out == help.out);
    CHECK(runForge({ "--help" }).out.find("  keys ") != std::string::npos);
    Result unknown = runForge({ "keys", "--bogus" });
    CHECK(unknown.code == 1 && unknown.out.empty() && unknown.err == "forge keys: unknown option --bogus\n");
}

// The forge keys tests, for `--keys` and the full run.
int runKeysTests()
{
    int before = checks;
    int beforeFailed = failures;
    keysAnnotationIsParsedOrIgnored();
    jsonPointerDecodesEscapesInTheOrderOfRfc6901();
    jsonPointerFollowsLocalRefsAndNamesCyclesAndOtherFiles();
    aKeySetIsAPropertiesObjectOrAnArrayOfStrings();
    aPropertyNameWithADotIsRejectedWhereverItIsReached();
    aKeyIsAPathThroughNestedProperties();
    aWalkReachingAConstructItCannotEvaluateIsUncheckedAndNamesIt();
    anEnumValueIsMatchedWholeAndNeverSplit();
    keySetsLoadFromFilesBesideTheDeclaration();
    libclangIsFoundInThePinnedLlvmAndItsVersionChecked();
    libclangLoadsFromTheCacheAndNamesWhatIsWrong();
    libclangArgumentsDropTheCompilerAndTheSourceAndAddForgesOwn();
    aCleanUnitParsesAndFailuresAreNamedWithTheirLocation();
    relativePathsResolveAgainstTheDatabaseDirectoryAndClStyleIsRecognised();
    aCallTableRowIsCheckedAgainstItsSetInCAndInCpp();
    aKeyIsFoldedThroughConstantsConditionalsAndStringObjects();
    aCallBeforeItsDeclarationAndEveryAnnotationOnAParameterAreSeen();
    conflictingReferencesAndParametersThatAreNotStringsAreErrors();
    aReferenceThatIsNotCalledLosesItsRule();
    aSchemaPathIsRelativeToTheDeclarationAndNotToTheMacro();
    anOperatorCallsObjectIsNotAnArgument();
    anOverrideAndItsBaseShareTheirRule();
    aDefaultArgumentIsCheckedOnceAtItsDeclaration();
    callsInTemplatesAreCheckedOrReportedUnresolved();
    aUnitWithoutAnnotatedParametersHasNoFindings();
    anObjectKeyNamesAnObjectAndAHandleTakesTheParametersOfItsObject();
    anAnnotationOnObjectsAndHandlesThatCannotWorkIsAnErrorAtTheAnnotation();
    anObjectRuleAndAHandleRuleFollowOverridesOperatorsAndMethods();
    aClassKeyIsCheckedAgainstTheKeySetOfTheObjectsStaticClass();
    aClassKeyOrKeySetThatCannotWorkIsAnErrorAtTheAnnotation();
    aTypoIsPrintedWithItsLocationAndFailsTheRun();
    aCleanUnitPrintsNothingAndPasses();
    anUncheckedPlaceIsPrintedAndDoesNotFailTheRun();
    aKeyWrittenInAMacroBodyGetsANoteAtItsSpelling();
    aCallInAHeaderIsReportedOncePerRun();
    anUnparsableUnitIsAnErrorAndTheRestAreStillChecked();
    aSchemaErrorAtAnAnnotationGoesToStderr();
    aRunWithoutAnyAnnotatedParameterIsAnError();
    pathsNameTheUnitsToCheckAndAnUnknownPathIsAnError();
    aSecondRunWithNothingChangedTakesEveryUnitFromTheCache();
    aChangedHeaderRechecksOnlyTheUnitsThatIncludeIt();
    aChangedSchemaRechecksOnlyTheUnitsThatReachedIt();
    aChangedClassKeySetRechecksTheUnitsThatDeclareTheClass();
    aSchemaFileThatWasMissingAndNowExistsRechecksItsUnit();
    aChangedCompileCommandRechecksOnlyItsUnit();
    entriesOfOneSourceAreCachedApart();
    aShadowingHeaderInAnEarlierIncludeDirectoryRechecksTheUnitsThatNameIt();
    aHeaderBesideTheIncludingFileThatShadowsAQuotedIncludeRechecksTheUnit();
    everyIncludeDirectoryOptionTheDesignListsKeysTheDirectorysFileNames();
    aUnitKeyFollowsEveryInputItIsMadeOf();
    aRunContextFollowsEveryInputItIsMadeOf();
    keyedArgumentsLeaveOutPathsAndTheOptionsThatOnlySelectOrShape();
    aStoredResultIsReusedOnlyWhileItsKeyHolds();
    aSlotThatDoesNotParseOrLacksAFieldIsRecomputedAndNotTrusted();
    aMissingLibclangIsTheRunsError();
    keysHelpIsUsageOnStdoutAndAnUnknownOptionIsNamed();
    std::fprintf(stderr, "keys: %d checks, %d failures\n", checks - before, failures - beforeFailed);
    return failures == beforeFailed ? 0 : 1;
}
