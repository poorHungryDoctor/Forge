// Tests of traits.cpp, run by tests.cpp.
#include "tests.h"

// forge traits end to end (traits design, "Verification"): one fixture per finding kind with a case
// that is reported and one that is not, every skip reason, the constructor field lists, an
// inconsistent record across two units, a C unit, and argument errors. Fixtures mix plain structs,
// classes with private members and constructors, namespaces, nested types and STL members.
int runTraitsCommandTests()
{
    const int before = failures;
    for (std::string_view bad : { "--jobs 0", "--bogus", "--class", "--all --changed" }) {
        std::vector<std::string_view> args{ "traits" };
        for (std::size_t start = 0; start < bad.size();) {
            std::size_t end = std::min(bad.find(' ', start), bad.size());
            args.push_back(bad.substr(start, end - start));
            start = end + 1;
        }
        Result r = runForge(args);
        CHECK(r.code == 2);
        CHECK(r.err.starts_with("forge traits: "));
    }
    CHECK(runForge({ "traits", "--help" }).out.starts_with("usage: forge traits"));

    const std::string dir = makeTempDir();
    writeFixture(dir + "shared.h",
                 "#pragma once\n"
                 "#include <memory>\n"
                 "#include <string>\n"
                 "#include <utility>\n"
                 "#include <vector>\n"
                 "\n"
                 "namespace shapes {\n"
                 "struct Logged {\n"
                 "    int id;\n"
                 "    std::string name;\n"
                 "    ~Logged() {}\n"
                 "};\n"
                 "struct Plain {\n"
                 "    int id;\n"
                 "    std::string name;\n"
                 "};\n"
                 "struct Holder {\n"
                 "    Logged inner;\n"
                 "    int y = 0;\n"
                 "};\n"
                 "struct Outer {\n"
                 "    Holder held;\n"
                 "};\n"
                 "struct Trivial {\n"
                 "    int a;\n"
                 "    Trivial() = default;\n"
                 "    Trivial(const Trivial&) = default;\n"
                 "    ~Trivial() = default;\n"
                 "};\n"
                 "} // namespace shapes\n"
                 "\n"
                 "struct AssignCopies {\n"
                 "    std::string s;\n"
                 "    AssignCopies() = default;\n"
                 "    AssignCopies(AssignCopies&&) = default;\n"
                 "    AssignCopies(const AssignCopies&) = default;\n"
                 "    AssignCopies& operator=(const AssignCopies&) = default;\n"
                 "};\n"
                 "\n"
                 "class Widget {\n"
                 "public:\n"
                 "    Widget() = default;\n"
                 "    Widget(const Widget&) = default;\n"
                 "    Widget(Widget&& other) : data(std::move(other.data)) {}\n"
                 "private:\n"
                 "    std::vector<int> data;\n"
                 "};\n"
                 "class WidgetNoexcept {\n"
                 "public:\n"
                 "    WidgetNoexcept() = default;\n"
                 "    WidgetNoexcept(const WidgetNoexcept&) = default;\n"
                 "    WidgetNoexcept(WidgetNoexcept&& other) noexcept : data(std::move(other.data)) {}\n"
                 "private:\n"
                 "    std::vector<int> data;\n"
                 "};\n"
                 "struct WidgetHolder {\n"
                 "    Widget w;\n"
                 "};\n"
                 "struct MoveOnly {\n"
                 "    std::unique_ptr<int> p;\n"
                 "    MoveOnly() = default;\n"
                 "    MoveOnly(MoveOnly&& other) : p(std::move(other.p)) {}\n"
                 "};\n"
                 "\n"
                 "struct Inner {\n"
                 "    double v;\n"
                 "    std::string label;\n"
                 "};\n"
                 "#define ZERO_FIELD(name) int name = 0;\n"
                 "struct Point {\n"
                 "    int x;\n"
                 "    int y = 0;\n"
                 "    ZERO_FIELD(z)\n"
                 "    unsigned flags : 4 = 1;\n"
                 "    unsigned mode : 4;\n"
                 "    Inner in;\n"
                 "};\n"
                 "struct Counted {\n"
                 "    int n;\n"
                 "};\n"
                 "class Config {\n"
                 "public:\n"
                 "    Config() : level(1) { ratio = 0.5; }\n"
                 "    int level;\n"
                 "    bool verbose;\n"
                 "    double ratio;\n"
                 "    std::string name;\n"
                 "};\n"
                 "\n"
                 "struct Registry {\n"
                 "    struct Entry {\n"
                 "        std::string key;\n"
                 "        ~Entry();\n"
                 "    };\n"
                 "    std::vector<Entry> entries;\n"
                 "};\n"
                 "\n"
                 "template <class T> struct Box {\n"
                 "    T value;\n"
                 "};\n"
                 "class Owner {\n"
                 "    struct Secret {\n"
                 "        int k;\n"
                 "        std::string s;\n"
                 "    };\n"
                 "    Secret secret;\n"
                 "public:\n"
                 "    Owner() = default;\n"
                 "};\n"
                 "\n"
                 "struct Switch {\n"
                 "    int id;\n"
                 "#ifdef WIDE\n"
                 "    std::string label;\n"
                 "#else\n"
                 "    int label;\n"
                 "#endif\n"
                 "};\n");
    writeFixture(dir + "a.cpp",
                 "#include \"shared.h\"\n"
                 "Registry::Entry::~Entry() = default;\n"
                 "struct { int a; } unnamedGlobal;\n"
                 "typedef struct { int a; } TypedefNamed;\n"
                 "int useAll() {\n"
                 "    struct Local { int w; };\n"
                 "    Local local{};\n"
                 "    shapes::Logged logged{};\n"
                 "    shapes::Logged stolen = std::move(logged);\n"
                 "    stolen = std::move(logged);\n"
                 "    shapes::Logged duplicate = logged;\n"
                 "    duplicate = stolen;\n"
                 "    shapes::Plain plain{};\n"
                 "    shapes::Plain moved = std::move(plain);\n"
                 "    shapes::Trivial trivial{};\n"
                 "    shapes::Trivial copied = std::move(trivial);\n"
                 "    const std::string label = \"x\";\n"
                 "    std::string taken = std::move(label);\n"
                 "    Point point;\n"
                 "    static Point zeroed;\n"
                 "    TypedefNamed named;\n"
                 "    Counted counted{};\n"
                 "    Config config;\n"
                 "    Point* heap = new Point;\n"
                 "    delete heap;\n"
                 "    return local.w + stolen.id + moved.id + copied.a + static_cast<int>(taken.size()) + point.y +\n"
                 "           counted.n + config.level + named.a;\n"
                 "}\n"
                 "// Renamed spells another type at the end of the unit (X11's `#define Status int`):\n"
                 "// the probe's alias compiles but names int, so only the USR check catches it.\n"
                 "struct Renamed { std::string s; ~Renamed() {} };\n"
                 "#define Renamed int\n");
    writeFixture(dir + "b.cpp", "#include \"shared.h\"\nint other() { Switch s{}; return s.id; }\n");
    writeFixture(dir + "c.c", "struct CPoint { int x; };\nint cfunc(void) { struct CPoint p = { 1 }; return p.x; }\n");
    auto writeDatabase = [&](std::vector<std::vector<std::string>> units) {
        JsonWriter db;
        db.beginArray();
        for (const std::vector<std::string>& arguments : units) {
            db.beginObject().key("directory").string(slashes(dir)).key("file").string(arguments.back()).key("arguments").beginArray();
            for (const std::string& argument : arguments)
                db.string(argument);
            db.endArray().endObject();
        }
        db.endArray();
        writeFixture(dir + "compile_commands.json", db.text());
    };
#ifdef _WIN32
    writeDatabase({ { "clang-cl", "/clang:-std=c++20", "/c", "a.cpp" },
                    { "clang-cl", "/clang:-std=c++20", "/DWIDE", "/c", "b.cpp" },
                    { "clang-cl", "/c", "c.c" } });
#else
    writeDatabase({ { "clang++", "-std=c++20", "-c", "a.cpp" },
                    { "clang++", "-std=c++20", "-DWIDE", "-c", "b.cpp" },
                    { "clang", "-c", "c.c" } });
#endif

    auto findings = [](const JsonValue& doc, std::string_view kind, std::string_view record, bool exact = true) {
        std::vector<const JsonValue*> found;
        if (const JsonValue* all = doc.get("findings"); all && all->isArray()) {
            for (const JsonValue& f : all->arrVal) {
                std::string_view name = f.get("record")->strOr();
                if (f.get("kind")->strOr() == kind && (exact ? name == record : name.find(record) != std::string_view::npos))
                    found.push_back(&f);
            }
        }
        return found;
    };
    auto hasCause = [](const JsonValue* finding, std::string_view kind, std::string_view name) {
        if (finding == nullptr)
            return false;
        for (const JsonValue& cause : finding->get("causes")->arrVal) {
            if (cause.get("kind")->strOr() == kind && cause.get("name")->strOr() == name)
                return true;
        }
        return false;
    };
    auto countCauses = [](const JsonValue* finding, std::string_view kind) {
        std::size_t count = 0;
        if (finding != nullptr) {
            for (const JsonValue& cause : finding->get("causes")->arrVal)
                count += cause.get("kind")->strOr() == kind;
        }
        return count;
    };
    auto findClass = [](const JsonValue& doc, std::string_view name) -> const JsonValue* {
        for (const JsonValue& c : doc.get("classes")->arrVal) {
            if (c.get("name")->strOr() == name)
                return &c;
        }
        return nullptr;
    };
    auto strings = [](const JsonValue* array) {
        std::vector<std::string> out;
        if (array != nullptr) {
            for (const JsonValue& s : array->arrVal)
                out.emplace_back(s.strOr());
        }
        return out;
    };

    withCurrentDirectory(dir, [&] {
        Result r = runForge({ "traits", "--all", "--jobs", "2", "--class", "Config", "--class", "Point", "--class", "shapes::Logged" });
        CHECK(r.code == 0);
        auto doc = parseJson(r.out);
        CHECK(doc.has_value());
        if (!doc)
            return;
        CHECK(doc->get("units")->intOr(-1) == 2);
        CHECK(doc->get("records")->intOr(-1) == 19);
        const JsonValue* skipped = doc->get("skipped");
        CHECK(skipped->get("cUnits")->intOr(-1) == 1);
        CHECK(skipped->get("template")->intOr(-1) == 1);
        CHECK(skipped->get("local")->intOr(-1) == 1);
        CHECK(skipped->get("unnamed")->intOr(-1) == 1);
        CHECK(skipped->get("unnameable")->intOr(-1) == 2);
        CHECK(findings(*doc, "move-copies", "Renamed").empty());
        CHECK(skipped->get("unnameableMemberTypes")->intOr(-1) == 1);
        CHECK(skipped->get("unnameableSites")->intOr(-1) == 0);

        // move-copies: a user-declared destructor suppresses the implicit move; an implicit move
        // whose member copies; one whose member's own implicit move copies; a nested type. Not:
        // rule of zero, trivially copyable, vector member.
        auto logged = findings(*doc, "move-copies", "shapes::Logged");
        CHECK(logged.size() == 1 && hasCause(logged[0], "destructor", "~Logged"));
        auto holder = findings(*doc, "move-copies", "shapes::Holder");
        CHECK(holder.size() == 1 && hasCause(holder[0], "field", "inner"));
        auto outer = findings(*doc, "move-copies", "shapes::Outer");
        CHECK(outer.size() == 1 && hasCause(outer[0], "field", "held"));
        CHECK(findings(*doc, "move-copies", "Registry::Entry").size() == 1);
        CHECK(findings(*doc, "move-copies", "shapes::Plain").empty());
        CHECK(findings(*doc, "move-copies", "shapes::Trivial").empty());
        CHECK(findings(*doc, "move-copies", "AssignCopies").empty());
        CHECK(doc->get("summary")->get("move-copies")->intOr(-1) == 4);

        // move-assign-copies: copy assignment and move constructor declared, move assignment not.
        auto assign = findings(*doc, "move-assign-copies", "AssignCopies");
        CHECK(assign.size() == 1 && hasCause(assign[0], "copy-assignment", "operator=") &&
              hasCause(assign[0], "move-constructor", "AssignCopies"));
        CHECK(findings(*doc, "move-assign-copies", "shapes::Plain").empty());
        CHECK(doc->get("summary")->get("move-assign-copies")->intOr(-1) == 5);

        // move-not-noexcept: a user-provided move without noexcept, and a member's. Not: noexcept,
        // or move-only (std::move_if_noexcept moves what cannot be copied).
        auto widget = findings(*doc, "move-not-noexcept", "Widget");
        CHECK(widget.size() == 1 && hasCause(widget[0], "move-constructor", "Widget"));
        CHECK(hasCause(findings(*doc, "move-not-noexcept", "WidgetHolder").at(0), "field", "w"));
        CHECK(findings(*doc, "move-not-noexcept", "WidgetNoexcept").empty());
        CHECK(findings(*doc, "move-not-noexcept", "MoveOnly").empty());
        CHECK(doc->get("summary")->get("move-not-noexcept")->intOr(-1) == 4);

        // indeterminate: Point's x, bit-field mode and in.v at two sites; not y, the macro-made z,
        // or the bit-field flags, which have initializers. Not: value-initialized Counted, Config's
        // user-provided constructor.
        auto point = findings(*doc, "indeterminate", "Point");
        CHECK(point.size() == 1 && hasCause(point[0], "field", "x") && hasCause(point[0], "field", "in.v") &&
              hasCause(point[0], "field", "mode") && !hasCause(point[0], "field", "y") && !hasCause(point[0], "field", "z") &&
              !hasCause(point[0], "field", "flags") && countCauses(point[0], "site") == 2);
        CHECK(findings(*doc, "indeterminate", "Counted").empty());
        CHECK(findings(*doc, "indeterminate", "Config").empty());
        CHECK(findings(*doc, "indeterminate", "TypedefNamed").size() == 1);
        CHECK(doc->get("summary")->get("indeterminate")->intOr(-1) == 2);

        // move-call-copies: std::move of a const std::string and of Logged (construction and
        // assignment). Not: Plain moves, Trivial is trivially copyable.
        auto calls = findings(*doc, "move-call-copies", "", false);
        CHECK(calls.size() == 3);
        auto loggedCalls = findings(*doc, "move-call-copies", "shapes::Logged");
        CHECK(loggedCalls.size() == 2 && hasCause(loggedCalls[0], "destructor", "~Logged"));
        CHECK(findings(*doc, "move-call-copies", "basic_string", false).size() == 1);
        CHECK(findings(*doc, "move-call-copies", "Plain").empty());
        CHECK(findings(*doc, "move-call-copies", "Trivial").empty());

        // inconsistent: WIDE changes Switch::label's type in b.cpp only.
        auto inconsistent = findings(*doc, "inconsistent", "Switch");
        CHECK(inconsistent.size() == 1 && inconsistent[0]->get("detail")->strOr().find("triviallyCopyable") != std::string_view::npos);
        CHECK(doc->get("summary")->get("inconsistent")->intOr(-1) == 1);

        CHECK(doc->get("classes")->arrVal.size() == 3);
        const JsonValue* config = findClass(*doc, "Config");
        CHECK(config && config->get("defaultConstructor")->strOr() == "user-provided");
        CHECK(config && strings(config->get("initializedOnlyByConstructor")) == std::vector<std::string>{ "level" });
        CHECK(config && strings(config->get("notInitializedByConstructor")) == std::vector<std::string>{ "verbose" });
        const JsonValue* pointClass = findClass(*doc, "Point");
        CHECK(pointClass && strings(pointClass->get("indeterminateFields")) == std::vector<std::string>({ "x", "mode", "in.v" }));
        CHECK(pointClass && pointClass->get("initializedOnlyByConstructor") == nullptr);
        const JsonValue* loggedClass = findClass(*doc, "shapes::Logged");
        CHECK(loggedClass && loggedClass->get("moveConstructs")->strOr() == "copy" &&
              !loggedClass->get("traits")->get("triviallyCopyable")->boolOr(true) &&
              loggedClass->get("traits")->get("copyConstructible")->boolOr(false));

        Result all = runForge({ "traits", "--all", "--all-records", "--jobs", "1" });
        auto allDoc = parseJson(all.out);
        CHECK(all.code == 0 && allDoc && allDoc->get("classes")->arrVal.size() == 19);
        CHECK(allDoc && allDoc->get("findings")->arrVal.size() == doc->get("findings")->arrVal.size());

        Result text = runForge({ "traits", "--all", "--text" });
        CHECK(text.code == 0);
        CHECK(text.out.find("move-copies: shapes::Logged: T(T&&) selects the copy constructor") != std::string::npos);
        CHECK(text.out.find("destructor ~Logged: user-declared") != std::string::npos);

        Result missing = runForge({ "traits", "--all", "--class", "Nope" });
        CHECK(missing.code == 2 && missing.err.find("Nope") != std::string::npos);

        checkResultCache(traitsCommand, { "--all", "--all-records" }, { "--include-all" }, pathFromUtf8(dir + "build/traits"), pathFromUtf8(dir + "shared.h"),
                         { "a.cpp", "b.cpp" }, 2, [](bool ok, const char* what) { check(ok, what, __FILE__, __LINE__); });

        writeFixture(dir + "a.cpp", "#include \"no_such_header.h\"\n");
        Result broken = runForge({ "traits", "a.cpp" });
        CHECK(broken.code == 2 && broken.err.find("no_such_header.h") != std::string::npos);

        // The first parse compiles; the probe's __is_nothrow_constructible instantiates a deferred
        // noexcept specification that fails in the header, outside the probe lines.
        writeFixture(dir + "b.cpp",
                     "template <class T> struct Fails {\n"
                     "    static_assert(sizeof(T) == 0, \"instantiated by the probe\");\n"
                     "    static constexpr bool value = true;\n"
                     "};\n"
                     "template <class T> struct Deferred {\n"
                     "    Deferred() = default;\n"
                     "    Deferred(Deferred&&) noexcept(Fails<T>::value) {}\n"
                     "};\n"
                     "struct UsesDeferred {\n"
                     "    Deferred<int> d;\n"
                     "};\n");
        Result probeFailure = runForge({ "traits", "b.cpp" });
        CHECK(probeFailure.code == 2 && probeFailure.err.find("outside its probe lines") != std::string::npos &&
              probeFailure.err.find("instantiated by the probe") != std::string::npos);

        // MSVC's STL from VS 17.10 on wraps namespace std in extern "C++" under C++20
        // (_USE_EXTERN_CXX_EVERYWHERE_FOR_STL), so std's semantic parent is a linkage spec, not the
        // unit. Declared here rather than included so the case does not depend on the local STL.
        writeFixture(dir + "b.cpp",
                     "extern \"C++\" {\n"
                     "namespace std {\n"
                     "template <class T> struct remove_reference { using type = T; };\n"
                     "template <class T> struct remove_reference<T&> { using type = T; };\n"
                     "template <class T> constexpr typename remove_reference<T>::type&& move(T&& t) noexcept\n"
                     "{\n"
                     "    return static_cast<typename remove_reference<T>::type&&>(t);\n"
                     "}\n"
                     "} // namespace std\n"
                     "}\n"
                     "struct Resource {\n"
                     "    Resource();\n"
                     "    Resource(const Resource&);\n"
                     "    ~Resource();\n"
                     "};\n"
                     "void use()\n"
                     "{\n"
                     "    Resource a;\n"
                     "    Resource b = std::move(a);\n"
                     "}\n");
        Result linkage = runForge({ "traits", "b.cpp" });
        auto linkageDoc = parseJson(linkage.out);
        CHECK(linkage.code == 0 && linkageDoc && findings(*linkageDoc, "move-call-copies", "Resource").size() == 1);
    });
    removeAll(dir);
    return failures == before ? 0 : 1;
}
