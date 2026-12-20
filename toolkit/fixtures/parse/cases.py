# Writes into cases.txt what the pinned clang knows about each case, in the facts format: the
# declarations, references, types, operators, null pointer conversions and calls that the tests of
# forge's parser then require of it, so that the expected side of those tests is clang's and not
# forge's own reading. Run after a case is added or changed, or the pinned LLVM changes (build.sh
# names the version):
#
#     uv run --project harness python toolkit/fixtures/parse/cases.py <the pinned LLVM's bin directory>
#
# cases.txt is one case after another:
#
#     == <name> [<options of the unit's compile command>]
#     -- file <path>            written by hand: a file of the case, the first one the unit. A unit
#     <its text>                whose path ends in .c is C.
#     -- clang <exit status>    written here: the facts, one per line, fields a tab apart (README
#     <facts>                   "forge tokens --resolved"), then clang's errors and warnings, for
#     ! <diagnostic>            the reader.
#     -- forge <exit code>      written by hand: what forge exits with and the problems it names, as
#     <problems>                it prints them.
#
# A case that names no --target has the one below, and a C++ case that names no -std has the one
# below, so that every machine writes the same file. clang exiting non-zero is an error unless the
# options hold --expect-errors, which clang is not given.
#
# Every fact is clang's, read from the output of clang that has it:
# - libclang, declared here with ctypes (not the clang.cindex bindings): declarations, references,
#   canonical types and macro invocations.
# - `-ast-dump=json`: operators, null pointer conversions, expression statements, names clang left
#   unresolved, and what libclang only calls an unexposed declaration.
# - `-dump-tokens`: the tokens after preprocessing. The JSON gives no operator's position, so it is
#   inferred from the operands' ranges, and the token there must then be that operator's.
# - `-ast-list`: clang's own qualified names, which every qualified decl name must be one of.
# Whatever clang does not settle, and every check that does not pass, stops the generator, naming the
# case, before it writes anything.
import ctypes
import json
import os
import re
import subprocess
import sys
import tempfile
from types import SimpleNamespace

defaultTarget = "--target=x86_64-unknown-linux-gnu"
defaultStandard = "-std=c++23"
keywords = ["decl", "ref", "type", "value", "op", "null", "span", "call"]  # the order of facts at one position


class Failure(Exception):
    """Something clang does not settle, or a check that did not pass."""


class Cursor(ctypes.Structure):
    _fields_ = [("kind", ctypes.c_int), ("xdata", ctypes.c_int), ("data", ctypes.c_void_p * 3)]


class Type(ctypes.Structure):
    _fields_ = [("kind", ctypes.c_int), ("data", ctypes.c_void_p * 2)]


class String(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p), ("flags", ctypes.c_uint)]


class Location(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p * 2), ("offset", ctypes.c_uint)]


class Range(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p * 2), ("begin", ctypes.c_uint), ("end", ctypes.c_uint)]


Visitor = ctypes.CFUNCTYPE(ctypes.c_int, Cursor, Cursor, ctypes.c_void_p)

# libclang's cursor kinds (CXCursorKind) that the facts use.
unexposedDecl, structDecl, unionDecl, classDecl, enumDecl = 1, 2, 3, 4, 5
functionDecl, varDecl, parmDecl, cxxMethod, namespace, linkageSpec = 8, 9, 10, 21, 22, 23
constructor, destructor, conversionFunction = 24, 25, 26
functionTemplate, classTemplate, partialSpecialization = 30, 31, 32
typeRef, templateRef, namespaceRef, memberRef, labelRef, overloadedDeclRef, variableRef = 43, 45, 46, 47, 48, 49, 50
declRefExpr, memberRefExpr, labelStmt, compoundStmt, cxxForRangeStmt = 101, 102, 201, 202, 225
translationUnit, macroExpansion, typeAliasTemplateDecl = 350, 502, 601
# The format's kind of each declaration cursor; a template's is that of the declaration it templates.
declKinds = {structDecl: "struct", unionDecl: "union", classDecl: "class", enumDecl: "enum", 6: "field", 7: "enumerator",
             functionDecl: "function", varDecl: "variable", parmDecl: "parameter", 20: "typedef", cxxMethod: "method",
             namespace: "namespace", constructor: "constructor", destructor: "destructor", conversionFunction: "conversion",
             27: "templateParameter", 28: "templateParameter", 29: "templateParameter", 33: "namespaceAlias", 35: "using",
             36: "alias", labelStmt: "label", 604: "concept"}
# Declarations the format has no row for: linkage specifications, using-directives, access
# specifiers, alias templates (their alias has the row), static assertions, friend declarations.
notDeclared = {linkageSpec, 34, 39, typeAliasTemplateDecl, 602, 603}
# What libclang calls an unexposed declaration, by its kind in the JSON.
unexposedKinds = {"BindingDecl": "binding", "DecompositionDecl": None}
functionKinds = {functionDecl, cxxMethod, constructor, destructor, conversionFunction, functionTemplate}
referenceKinds = {typeRef, templateRef, namespaceRef, memberRef, labelRef, overloadedDeclRef, variableRef, declRefExpr, memberRefExpr}
# libclang's operator expressions, by the kind of the same node in the JSON AST.
operatorKinds = {112: "UnaryOperator", 114: "BinaryOperator", 115: "CompoundAssignOperator", 116: "ConditionalOperator"}
bareNames = {"local", "parameter", "templateParameter", "binding", "label"}
classKinds = {"class", "struct", "union", "enum"}


class Libclang:
    """The functions of libclang's C API that the facts use."""

    def __init__(self, binDirectory):
        path = os.path.join(binDirectory, "libclang.dll") if os.name == "nt" else os.path.join(binDirectory, "..", "lib", "libclang.so")
        library = ctypes.CDLL(path)

        def declare(name, result, *arguments):
            function = getattr(library, "clang_" + name)
            function.restype = result
            function.argtypes = list(arguments)
            return function

        unsigned = ctypes.POINTER(ctypes.c_uint)
        self.createIndex = declare("createIndex", ctypes.c_void_p, ctypes.c_int, ctypes.c_int)
        self.disposeIndex = declare("disposeIndex", None, ctypes.c_void_p)
        self.parseTranslationUnit2 = declare("parseTranslationUnit2", ctypes.c_int, ctypes.c_void_p, ctypes.c_char_p,
                                             ctypes.POINTER(ctypes.c_char_p), ctypes.c_int, ctypes.c_void_p, ctypes.c_uint,
                                             ctypes.c_uint, ctypes.POINTER(ctypes.c_void_p))
        self.disposeTranslationUnit = declare("disposeTranslationUnit", None, ctypes.c_void_p)
        self.getNumDiagnostics = declare("getNumDiagnostics", ctypes.c_uint, ctypes.c_void_p)
        self.getDiagnostic = declare("getDiagnostic", ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint)
        self.getDiagnosticSeverity = declare("getDiagnosticSeverity", ctypes.c_int, ctypes.c_void_p)
        self.disposeDiagnostic = declare("disposeDiagnostic", None, ctypes.c_void_p)
        self.getTranslationUnitCursor = declare("getTranslationUnitCursor", Cursor, ctypes.c_void_p)
        self.visitChildren = declare("visitChildren", ctypes.c_uint, Cursor, Visitor, ctypes.c_void_p)
        self.getCString = declare("getCString", ctypes.c_char_p, String)
        self.disposeString = declare("disposeString", None, String)
        self.getCursorSpelling = declare("getCursorSpelling", String, Cursor)
        self.getCursorLocation = declare("getCursorLocation", Location, Cursor)
        self.getCursorExtent = declare("getCursorExtent", Range, Cursor)
        self.getRangeStart = declare("getRangeStart", Location, Range)
        self.getRangeEnd = declare("getRangeEnd", Location, Range)
        self.getSpellingLocation = declare("getSpellingLocation", None, Location, ctypes.POINTER(ctypes.c_void_p), unsigned, unsigned, unsigned)
        self.getExpansionLocation = declare("getExpansionLocation", None, Location, ctypes.POINTER(ctypes.c_void_p), unsigned, unsigned, unsigned)
        self.getFileName = declare("getFileName", String, ctypes.c_void_p)
        self.getCursorReferenced = declare("getCursorReferenced", Cursor, Cursor)
        self.getCanonicalCursor = declare("getCanonicalCursor", Cursor, Cursor)
        self.getSpecializedCursorTemplate = declare("getSpecializedCursorTemplate", Cursor, Cursor)
        self.getCursorSemanticParent = declare("getCursorSemanticParent", Cursor, Cursor)
        self.getTemplateCursorKind = declare("getTemplateCursorKind", ctypes.c_int, Cursor)
        self.isNull = declare("Cursor_isNull", ctypes.c_int, Cursor)
        self.isAnonymous = declare("Cursor_isAnonymous", ctypes.c_uint, Cursor)
        self.isInlineNamespace = declare("Cursor_isInlineNamespace", ctypes.c_uint, Cursor)
        self.isScoped = declare("EnumDecl_isScoped", ctypes.c_uint, Cursor)
        self.isDefaulted = declare("CXXMethod_isDefaulted", ctypes.c_uint, Cursor)
        self.isDeclaration = declare("isDeclaration", ctypes.c_uint, ctypes.c_int)
        self.isExpression = declare("isExpression", ctypes.c_uint, ctypes.c_int)
        self.isStatement = declare("isStatement", ctypes.c_uint, ctypes.c_int)
        self.getCursorType = declare("getCursorType", Type, Cursor)
        self.getCanonicalType = declare("getCanonicalType", Type, Type)
        self.getTypeSpelling = declare("getTypeSpelling", String, Type)
        self.getResultType = declare("getResultType", Type, Type)

    def text(self, string):
        value = self.getCString(string)
        self.disposeString(string)
        return (value or b"").decode()

    def location(self, location):
        """A libclang location as a (spelling, expansion) pair of (file, offset) keys; None when it is
        in no file."""
        keys = []
        for function in (self.getSpellingLocation, self.getExpansionLocation):
            file, line, column, offset = ctypes.c_void_p(), ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint()
            function(location, ctypes.byref(file), ctypes.byref(line), ctypes.byref(column), ctypes.byref(offset))
            if not file.value:
                return None
            keys.append((fileName(self.text(self.getFileName(file))), offset.value))
        return tuple(keys)

    def identity(self, cursor):
        """What tells one declaration or statement from another: libclang keeps a statement's node in
        the second pointer of its cursor and a declaration's in the first."""
        return (cursor.data[1] if self.isStatement(cursor.kind) else cursor.data[0]) or None

    def canonical(self, cursor):
        """The spelling of a cursor's canonical type; None when it has no type."""
        type = self.getCursorType(cursor)
        return self.text(self.getTypeSpelling(self.getCanonicalType(type))) if type.kind else None

    def scope(self, cursor):
        """The names of the scopes a declaration is in, outermost first, as clang qualifies a name
        (a linkage specification and an unscoped enumeration add none); None for a declaration in a
        function or lambda; a sentence for a scope the format does not say how to name."""
        names = []
        parent = self.getCursorSemanticParent(cursor)
        while parent.kind != translationUnit:
            if parent.kind == namespace:
                if self.isInlineNamespace(parent):
                    return ("in inline namespace %s, which clang leaves out of the qualified names it prints when "
                            "that is unambiguous; the format does not say" % self.text(self.getCursorSpelling(parent)))
                names.append("(anonymous namespace)" if self.isAnonymous(parent) else self.text(self.getCursorSpelling(parent)))
            elif parent.kind in (structDecl, unionDecl, classDecl, classTemplate, partialSpecialization):
                if self.isAnonymous(parent):
                    return "in an unnamed class, which the format does not say how to name"
                names.append(self.text(self.getCursorSpelling(parent)))
            elif parent.kind == enumDecl:
                if self.isScoped(parent):
                    names.append(self.text(self.getCursorSpelling(parent)))
            elif parent.kind in functionKinds:
                return None
            elif parent.kind != linkageSpec:
                return "in a scope libclang calls kind %d" % parent.kind
            parent = self.getCursorSemanticParent(parent)
        return names[::-1]

    def parse(self, directory, main, arguments):
        """The cursors of main, parsed in directory with arguments as clang would: one record per
        cursor libclang visits, in the order it visits them, with what the facts read of it. Also
        the number of errors libclang saw."""
        index = self.createIndex(0, 0)
        unit = ctypes.c_void_p()
        argv = (ctypes.c_char_p * len(arguments))(*[argument.encode() for argument in arguments])
        here = os.getcwd()
        os.chdir(directory)  # so that libclang names the files as the case does
        try:
            status = self.parseTranslationUnit2(index, main.encode(), argv, len(arguments), None, 0, 0x1, ctypes.byref(unit))
            if status:
                raise Failure("libclang fails to parse the unit (CXErrorCode %d)" % status)
            errors = 0
            for i in range(self.getNumDiagnostics(unit)):
                diagnostic = self.getDiagnostic(unit, i)
                errors += self.getDiagnosticSeverity(diagnostic) >= 3
                self.disposeDiagnostic(diagnostic)
            records = []
            self.walk(self.getTranslationUnitCursor(unit), records)
            self.disposeTranslationUnit(unit)
        finally:
            os.chdir(here)
            self.disposeIndex(index)
        return records, errors

    def walk(self, parent, records, unwrittenBelow=lambda kind: False):
        """Appends a record for each cursor below parent but those of the kinds unwrittenBelow
        says are clang's, not the source's: a defaulted member's body, a range-based for loop
        variable's initialiser (`*__begin`)."""
        children = []
        callback = Visitor(lambda child, _parent, _data: children.append(Cursor.from_buffer_copy(child)) or 1)
        self.visitChildren(parent, callback, None)
        for cursor in children:
            kind = cursor.kind
            if unwrittenBelow(kind):
                continue
            record = self.describe(cursor)
            record.parentKind, record.parentIdentity = parent.kind, self.identity(parent)
            if kind == macroExpansion:
                extent = self.getCursorExtent(cursor)
                record.extent = (self.location(self.getRangeStart(extent)), self.location(self.getRangeEnd(extent)))
            if self.isExpression(kind) and self.isStatement(parent.kind):
                record.begin = self.location(self.getRangeStart(self.getCursorExtent(cursor)))
                record.type = self.canonical(cursor)
            if kind in operatorKinds:
                record.operatorBegin = self.location(self.getRangeStart(self.getCursorExtent(cursor)))
            if kind in referenceKinds:
                # A reference names its entity's first declaration: which redeclaration clang's
                # syntax tree links is a matter of its lookup tables, not of the language.
                referenced = self.getCursorReferenced(cursor)
                record.referenced = None if self.isNull(referenced) else self.describe(self.getCanonicalCursor(referenced))
            records.append(record)
            if kind in functionKinds and self.isDefaulted(cursor):
                self.walk(cursor, records, lambda below: below == compoundStmt)
            elif kind == varDecl and parent.kind == cxxForRangeStmt:
                self.walk(cursor, records, lambda below: bool(self.isExpression(below)))
            else:
                self.walk(cursor, records)

    def describe(self, cursor):
        """What the facts read of a cursor: for a declaration, its scope, type, the kind of its
        semantic parent, and the templates it is an instantiation of."""
        kind = cursor.kind
        record = SimpleNamespace(kind=kind, identity=self.identity(cursor), spelling=self.text(self.getCursorSpelling(cursor)),
                                 location=self.location(self.getCursorLocation(cursor)), parentKind=None, parentIdentity=None,
                                 extent=None, begin=None, operatorBegin=None, type=None, scope=None, semanticKind=None,
                                 templateKind=None, specialized=[], referenced=None)
        if self.isDeclaration(kind) or kind == labelStmt:
            record.scope = self.scope(cursor)
            record.type = self.canonical(cursor)
            record.semanticKind = self.getCursorSemanticParent(cursor).kind
            if kind == conversionFunction:
                record.resultType = self.text(self.getTypeSpelling(self.getCanonicalType(self.getResultType(self.getCursorType(cursor)))))
            if kind in (functionTemplate, classTemplate, partialSpecialization):
                record.templateKind = self.getTemplateCursorKind(cursor)
            template = self.getSpecializedCursorTemplate(cursor)
            while not self.isNull(template) and len(record.specialized) < 8:
                record.specialized.append(self.identity(template))
                template = self.getSpecializedCursorTemplate(template)
        return record


def fileName(path):
    """A file's path as the case names it, from the way clang prints it."""
    path = path.replace("\\", "/")
    return path[2:] if path.startswith("./") else path


def withoutTemplateArguments(name):
    """A name as the format writes it: no template arguments (`W::W<T>` is `W::W`)."""
    out = ""
    depth = 0
    for character in name:
        if character == "<" and (depth or (out and (out[-1].isalnum() or out[-1] in "_>") and not out.endswith("operator"))):
            depth += 1
        elif character == ">" and depth:
            depth -= 1
        elif not depth:
            out += character
    return out


class Unit:
    """One case's files as clang saw them, and what turns clang's locations into the format's
    positions. A location is a (spelling, expansion) pair of (file, offset) keys."""

    def __init__(self, files):
        self.main = files[0][0]
        self.texts = dict(files)
        self.lineStarts = {path: [0] + [i + 1 for i, byte in enumerate(text) if byte == 10] for path, text in files}
        self.invocations = {}  # a macro invocation's first key -> the offset after its closing parenthesis
        self.macros = {}       # a macro invocation's first key -> the macro's name
        self.tokens = []       # after preprocessing: (kind, spelling, location)
        self.tokenIndex = {}   # location -> indices into tokens

    def key(self, path, line, column):
        if path not in self.texts:
            raise Failure("clang names a location in %s, which is not a file of the case" % path)
        return (path, self.lineStarts[path][line - 1] + column - 1)

    def lineColumn(self, key):
        path, offset = key
        text = self.texts[path]
        start = text.rfind(b"\n", 0, offset) + 1
        return text.count(b"\n", 0, offset) + 1, len(text[start:offset].decode("utf-8")) + 1

    def describe(self, location):
        spelling, expansion = location
        named = "%s:%d:%d" % ((expansion[0],) + self.lineColumn(expansion))
        return named if spelling == expansion else "%s (spelled at %d:%d)" % ((named,) + self.lineColumn(spelling))

    def position(self, location):
        """The key of the format's position for a token at location: a token of a macro's argument
        is where it is written, one of a macro's body where the invocation starts."""
        spelling, expansion = location
        if spelling == expansion:
            return spelling
        end = self.invocations.get(expansion)
        if end is None:
            raise Failure("no macro invocation that libclang records starts at %s" % self.describe(location))
        return spelling if spelling[0] == expansion[0] and expansion[1] <= spelling[1] < end else expansion

    def row(self, key):
        if key[0] != self.main:
            raise Failure("a fact in %s, and the format does not say where such a row sorts" % key[0])
        return "%d:%d" % self.lineColumn(key)

    def tokenAt(self, location, what):
        indices = self.tokenIndex.get(location, [])
        if len(indices) != 1:
            raise Failure("%s token at %s, where clang puts %s" % ("no" if not indices else "more than one", self.describe(location), what))
        return indices[0]

    def inside(self, location):
        """The kind of the token that location falls inside of, past its first byte; "" if none."""
        spelling, expansion = location
        for kind, text, (tokenSpelling, tokenExpansion) in self.tokens:
            if (spelling == expansion and tokenSpelling == tokenExpansion and tokenSpelling[0] == spelling[0]
                    and tokenSpelling[1] < spelling[1] < tokenSpelling[1] + len(text.encode())):
                return kind
        return ""

    def readTokens(self, dump):
        """The tokens of `clang -Xclang -dump-tokens`, on its stderr."""
        for line in dump.splitlines():
            found = tokenLine.match(line)
            if not found:
                if b"Loc=<" in line:
                    raise Failure("a token clang dumps as %r, which the generator cannot read" % line.decode())
                continue
            kind, spelling = found[1].decode(), found[2].decode()
            if kind == "eof":
                continue
            expansion = self.key(*parseLocation(found[3]))
            spelled = self.key(*parseLocation(found[4])) if found[4] else expansion
            location = (spelled, expansion)
            self.tokenIndex.setdefault(location, []).append(len(self.tokens))
            self.tokens.append((kind, spelling, location))


tokenLine = re.compile(rb"^(\S+)\s+'(.*)'\s+Loc=<([^<>]+?)(?: <Spelling=([^<>]+)>)?>(?:\s+\[[^\]]*\])*\s*$")
diagnosticLine = re.compile(rb"^[^:]+:(\d+:\d+: (?:error|warning): .*)$")


def parseLocation(text):
    path, line, column = text.decode().rsplit(":", 2)
    return fileName(path), int(line), int(column)


def resolveJson(node, state):
    """Gives each location of clang's JSON AST its (file, offset) key. The dump leaves out a
    location's file when it is that of the location before it in the dump, so this walks all of it
    in order."""
    if isinstance(node, dict):
        if "offset" in node:
            if "file" in node:
                state[0] = fileName(node["file"])
            node["key"] = (state[0], node["offset"])
            return
        for value in node.values():
            resolveJson(value, state)
    elif isinstance(node, list):
        for value in node:
            resolveJson(value, state)


def jsonLocation(location):
    """A JSON AST location as a (spelling, expansion) pair of keys; None when it is in no file."""
    if not location:
        return None
    if "key" in location:
        return (location["key"], location["key"])
    spelling, expansion = location.get("spellingLoc", {}), location.get("expansionLoc", {})
    return (spelling["key"], expansion["key"]) if "key" in spelling and "key" in expansion else None


def isExpression(node):
    return bool(node) and "valueCategory" in node


templateWrappers = {"ClassTemplateDecl", "FunctionTemplateDecl", "VarTemplateDecl", "TypeAliasTemplateDecl"}
templateParameters = {"TemplateTypeParmDecl", "NonTypeTemplateParmDecl", "TemplateTemplateParmDecl"}
# Expressions clang puts where the source wrote none: a default argument or member initialiser at
# its use, and a value (a lambda's capture, a binding's source) already written elsewhere.
unwritten = {"CXXDefaultArgExpr", "CXXDefaultInitExpr", "OpaqueValueExpr"}


def written(node):
    """node and every node below it that the source writes: not what clang makes implicitly,
    instantiates from a template, or dumps twice (a lambda's body is also its call operator's)."""
    yield node
    for child in writtenChildren(node):
        yield from written(child)


def writtenChildren(node):
    """The nodes directly below node that the source writes (see written)."""
    kind = node.get("kind")
    children = [child for child in node.get("inner", []) if child and not child.get("isImplicit") and child.get("kind") not in unwritten]
    if kind in templateWrappers:
        # Its parameters and requires-clause, the declaration it templates, then instantiations.
        declarations = [i for i, child in enumerate(children) if child.get("kind", "").endswith("Decl") and child.get("kind") not in templateParameters]
        children = [child for i, child in enumerate(children) if not declarations or i <= declarations[0] or i not in declarations]
    elif kind == "LambdaExpr":
        # The closure class is implicit; of its call operator only the parameters are the source's.
        closure = node["inner"][0]
        for member in closure.get("inner", []):
            if member.get("name") == "operator()":
                operator = member
                if member["kind"] == "FunctionTemplateDecl":
                    explicit = [child for child in member["inner"] if child.get("kind") in templateParameters and not child.get("isImplicit")]
                    operator = next(child for child in member["inner"] if child.get("kind") == "CXXMethodDecl")
                    children = explicit + children
                children = [child for child in operator.get("inner", []) if child.get("kind") == "ParmVarDecl"] + children
    elif kind == "CXXForRangeStmt":
        # Of its eight parts the source writes the init-statement, the range (the initialiser of
        # clang's __range variable), the loop variable but not its initialiser (`*__begin`), and the body.
        parts = node.get("inner", [])
        if len(parts) != 8:
            raise Failure("a range-based for statement in %d parts, not 8" % len(parts))
        loopVariable = dict(parts[6], inner=[dict(variable, inner=[]) for variable in parts[6]["inner"]], rangeForVariable=True)
        children = [child for child in (parts[0], parts[1]["inner"][0]["inner"][0], loopVariable, parts[7]) if child]
    elif node.get("explicitlyDefaulted"):
        children = [child for child in children if child.get("kind") == "ParmVarDecl"]
    return children


def statementExpressions(node):
    """The expression statements directly under a statement: in a compound statement, or as the
    body of a control statement."""
    kind = node.get("kind")
    children = node.get("inner", [])
    if kind == "CompoundStmt":
        return [child for child in children if isExpression(child)]
    if kind in ("CaseStmt", "DefaultStmt", "LabelStmt", "AttributedStmt"):
        if children and isExpression(children[-1]):
            raise Failure("an expression statement under a %s label or attribute at %s, which is neither directly in a compound statement "
                          "nor a control statement's body: the format does not say whether it has a value row" % (kind, "%s"))
        return []
    initialised = {"IfStmt": node.get("hasInit"), "SwitchStmt": node.get("hasInit"), "ForStmt": True, "CXXForRangeStmt": True}
    if initialised.get(kind) and children and isExpression(children[0]):
        raise Failure("an expression as the init-statement of a %s at %s: the format does not say whether it has a value row" % (kind, "%s"))
    if kind == "IfStmt":
        bodies = children[bool(node.get("hasInit")) + bool(node.get("hasVar")) + (not node.get("isConsteval")):]
    elif kind in ("WhileStmt", "SwitchStmt"):
        bodies = children[-1:]
    elif kind == "DoStmt":
        bodies = children[:1]
    elif kind == "ForStmt":
        bodies = children[4:]
    elif kind == "CXXForRangeStmt":
        bodies = children[7:]
    else:
        return []
    return [child for child in bodies if isExpression(child)]


binaryRoles = {"*": "mul", "/": "div", "%": "rem", "+": "add", "-": "sub", "<<": "shl", ">>": "shr", "<": "lt", ">": "gt",
               "<=": "le", ">=": "ge", "<=>": "cmp", "==": "eq", "!=": "ne", "&": "bitand", "^": "bitxor", "|": "bitor",
               "&&": "and", "||": "or", ",": "comma", "=": "assign", "*=": "mulAssign", "/=": "divAssign", "%=": "remAssign",
               "+=": "addAssign", "-=": "subAssign", "<<=": "shlAssign", ">>=": "shrAssign", "&=": "andAssign",
               "^=": "xorAssign", "|=": "orAssign", ".*": "memberPointer", "->*": "arrowPointer"}
prefixRoles = {"*": "deref", "&": "addrof", "+": "plus", "-": "minus", "!": "not", "~": "compl", "++": "preinc", "--": "predec"}
postfixRoles = {"++": "postinc", "--": "postdec"}
# The token clang's lexer makes of each role's operator (`-dump-tokens` names it the same whether
# it is spelled `&&` or `and`).
roleTokens = {"mul": "star", "div": "slash", "rem": "percent", "add": "plus", "sub": "minus", "shl": "lessless",
              "shr": "greatergreater", "lt": "less", "gt": "greater", "le": "lessequal", "ge": "greaterequal",
              "cmp": "spaceship", "eq": "equalequal", "ne": "exclaimequal", "bitand": "amp", "bitxor": "caret",
              "bitor": "pipe", "and": "ampamp", "or": "pipepipe", "comma": "comma", "assign": "equal",
              "mulAssign": "starequal", "divAssign": "slashequal", "remAssign": "percentequal", "addAssign": "plusequal",
              "subAssign": "minusequal", "shlAssign": "lesslessequal", "shrAssign": "greatergreaterequal",
              "andAssign": "ampequal", "xorAssign": "caretequal", "orAssign": "pipeequal", "memberPointer": "periodstar",
              "arrowPointer": "arrowstar", "deref": "star", "addrof": "amp", "plus": "plus", "minus": "minus",
              "not": "exclaim", "compl": "tilde", "preinc": "plusplus", "predec": "minusminus", "postinc": "plusplus",
              "postdec": "minusminus", "?": "question", ":": "colon"}
# Overloaded operators the format has no role for: call, subscript, member access.
roleless = {"operator()", "operator[]", "operator->"}

# The span rows: each statement and each expression of these kinds, by the format's name for it,
# from its first token to its last, as clang's range has them.
statementSpans = {"IfStmt": "if", "ForStmt": "for", "CXXForRangeStmt": "range-for", "WhileStmt": "while", "DoStmt": "do",
                  "SwitchStmt": "switch", "CaseStmt": "case", "DefaultStmt": "default", "ReturnStmt": "return", "CompoundStmt": "compound",
                  "DeclStmt": "declaration", "BreakStmt": "break", "ContinueStmt": "continue", "GotoStmt": "goto", "LabelStmt": "label",
                  "CXXTryStmt": "try", "CXXCatchStmt": "catch", "NullStmt": "null"}
expressionSpans = {"CallExpr": "call", "ArraySubscriptExpr": "subscript", "CStyleCastExpr": "cast", "CXXFunctionalCastExpr": "functionalCast",
                   "CXXStaticCastExpr": "namedCast", "CXXDynamicCastExpr": "namedCast", "CXXConstCastExpr": "namedCast",
                   "CXXReinterpretCastExpr": "namedCast", "CXXNewExpr": "new", "CXXDeleteExpr": "delete", "LambdaExpr": "lambda",
                   "ParenExpr": "parenthesised", "CXXThrowExpr": "throw", "CXXTypeidExpr": "typeid", "CXXNoexceptExpr": "noexcept",
                   "ConditionalOperator": "conditional", "SizeOfPackExpr": "sizeof", "CXXTemporaryObjectExpr": "functionalCast",
                   "CXXUnresolvedConstructExpr": "functionalCast"}


def spanKind(node, unit):
    """The format's name of the span a JSON AST node has, or None for none."""
    kind = node.get("kind")
    if node.get("rangeForVariable"):
        return None  # clang's range of a range-for's variable runs to the end of the range
    if kind in statementSpans:
        return statementSpans[kind]
    if kind in expressionSpans:
        return expressionSpans[kind]
    if kind in ("BinaryOperator", "CompoundAssignOperator"):
        return binaryRoles[node["opcode"]]
    if kind == "UnaryOperator":
        return (postfixRoles if node.get("isPostfix") else prefixRoles).get(node["opcode"])
    if kind in ("MemberExpr", "CXXDependentScopeMemberExpr"):
        base = (node.get("inner") or [{}])[0]
        while base.get("kind") == "ImplicitCastExpr":
            base = base["inner"][0]
        if base.get("kind") == "CXXThisExpr" and base.get("implicit"):
            return None  # `this->` that the source does not write
        if node.get("name", "").startswith("operator "):
            # A conversion function clang names where the source writes no `operator`.
            first = unit.tokenAt(jsonLocation(node["range"]["begin"]), "a member's start")
            last = unit.tokenAt(jsonLocation(node["range"]["end"]), "a member's end")
            if not any(token[0] == "kw_operator" for token in unit.tokens[first:last + 1]):
                return None
        return "arrow" if node.get("isArrow") else "member"
    if kind == "UnaryExprOrTypeTraitExpr":
        return node.get("name")
    if kind == "CXXMemberCallExpr":
        # A conversion function clang calls where the source writes no call is no span.
        callee = node["inner"][0]
        if callee.get("kind") == "MemberExpr" and callee.get("name", "").startswith("operator ") and \
                unit.tokens[unit.tokenAt(jsonLocation(node["range"]["end"]), "a call's end")][0] != "r_paren":
            return None
        return "call"
    if kind == "CXXOperatorCallExpr":
        callee = node["inner"][0]
        while callee.get("kind") == "ImplicitCastExpr":
            callee = callee["inner"][0]
        name = callee.get("referencedDecl", {}).get("name", "")
        if name == "operator()":
            return "call"
        if name == "operator[]":
            return "subscript"
        if name == "operator->":
            return None
        opcode, operands = name[len("operator"):], len(node.get("inner", [])) - 1
        if operands == 2 and opcode in postfixRoles:
            return postfixRoles[opcode]
        if operands == 2:
            return binaryRoles.get(opcode)
        return prefixRoles.get(opcode)
    return None

# clang's canonical spelling of a built-in type, as words, and the format's, longest first.
builtins = [(("unsigned", "long", "long"), "u64"), (("std", "::", "nullptr_t"), "nullptr_t"), (("unsigned", "__int128"), "u128"),
            (("unsigned", "long"), "ulong"), (("unsigned", "int"), "u32"), (("unsigned", "short"), "u16"),
            (("unsigned", "char"), "u8"), (("signed", "char"), "i8"), (("long", "long"), "i64"), (("long", "double"), "longdouble"),
            (("__int128",), "i128"), (("short",), "i16"), (("int",), "i32"), (("long",), "long"), (("float",), "f32"),
            (("double",), "f64"), (("_Float16",), "f16"), (("wchar_t",), "wchar")]
keptWords = {"bool", "char", "char8_t", "char16_t", "char32_t", "void", "nullptr_t", "true", "false"}
qualifiers = {"const", "volatile"}
typeToken = re.compile(r"\s*(\(lambda at [^()]*\)|\((?:unnamed|anonymous) (?:struct|class|union|enum) at [^()]*\)|\(anonymous namespace\)"
                       r"|type-parameter-\d+-\d+|::\*|::|&&|[A-Za-z_]\w*|-?\d+|'(?:[^'\\]|\\.)*'|[*&()\[\],<>])")
madeAt = re.compile(r"\((lambda|unnamed|anonymous)[^()]* at (.+):(\d+):(\d+)\)")


def formatType(spelling, unit, classNames):
    """clang's spelling of a canonical type in the format's: built-in types renamed, no tag keyword,
    a template parameter as $D.I, a lambda or unnamed class by where it is, and the format's spacing.
    classNames: the qualified names of the case's classes and enumerations."""
    words = []
    position = 0
    while position < len(spelling):
        found = typeToken.match(spelling, position)
        if not found:
            raise Failure("type %r: clang spells something the format has no spelling for at %r" % (spelling, spelling[position:]))
        words.append(found[1])
        position = found.end()
    out = []  # (text, is it a word)
    i = 0
    while i < len(words):
        word = words[i]
        mapped = next((name for sequence, name in builtins if tuple(words[i:i + len(sequence)]) == sequence), None)
        if mapped:
            out.append((mapped, True))
            i += next(len(sequence) for sequence, name in builtins if tuple(words[i:i + len(sequence)]) == sequence)
            continue
        i += 1
        if word in ("struct", "class", "union", "enum"):
            continue
        made = madeAt.fullmatch(word)
        if made:
            line, column = unit.lineColumn(unit.key(fileName(made[2]), int(made[3]), int(made[4])))
            out.append(("%s@%d:%d" % ("lambda" if made[1] == "lambda" else "unnamed", line, column), True))
        elif word.startswith("type-parameter-"):
            out.append(("$%s.%s" % tuple(word.split("-")[2:]), True))
        elif word in keptWords or word in qualifiers or re.fullmatch(r"-?\d+|'.*'", word):
            out.append((word, True))
        elif word == "(anonymous namespace)" or re.fullmatch(r"[A-Za-z_]\w*", word):
            name = word
            while i + 1 < len(words) and words[i] == "::" and re.fullmatch(r"[A-Za-z_]\w*", words[i + 1]):
                name += "::" + words[i + 1]
                i += 2
            if name not in classNames:
                raise Failure("type %r: %s is no class or enumeration the case declares" % (spelling, name))
            out.append((name, True))
        elif word in ("&", "&&") and out and out[-1][0] == ")":
            raise Failure("type %r: a ref-qualified function type, whose spacing the format does not say" % spelling)
        else:
            out.append((word, False))
    text = ""
    for j, (word, isWord) in enumerate(out):
        # The format's examples put a space between words and before a qualifier (`i32* const`), but
        # not at the start of a parameter (`i32(*)(const char*)`).
        if j and isWord and (out[j - 1][1] or (word in qualifiers and out[j - 1][0] not in ("(", ","))):
            text += " "
        text += word
    return text


def runClang(binDirectory, directory, arguments):
    return subprocess.run([os.path.join(binDirectory, "clang")] + arguments, cwd=directory, stdin=subprocess.DEVNULL, capture_output=True)


def clangFacts(libclang, binDirectory, files, options):
    """What clang knows about a case. files: its (path, text) pairs, the unit first. options: those
    of its compile command. Returns clang's exit status, the lines of the case's clang section and
    the number of facts."""
    expectErrors = "--expect-errors" in options
    arguments = [option for option in options if option != "--expect-errors"]
    main = files[0][0]
    arguments += [] if any(option.startswith("--target=") for option in arguments) else [defaultTarget]
    arguments += [] if main.endswith(".c") or any(option.startswith("-std=") for option in arguments) else [defaultStandard]
    arguments += ["-ferror-limit=0", "-fno-caret-diagnostics"]
    unit = Unit(files)
    with tempfile.TemporaryDirectory() as directory:
        for path, text in files:
            os.makedirs(os.path.dirname(os.path.join(directory, path)), exist_ok=True)
            with open(os.path.join(directory, path), "wb") as out:
                out.write(text)
        dump = runClang(binDirectory, directory, ["-fsyntax-only", "-Xclang", "-ast-dump=json"] + arguments + [main])
        tokens = runClang(binDirectory, directory, ["-fsyntax-only", "-Xclang", "-dump-tokens"] + arguments + [main])
        listed = runClang(binDirectory, directory, ["-fsyntax-only", "-Xclang", "-ast-list"] + arguments + [main])
        records, libclangErrors = libclang.parse(directory, main, arguments)
    diagnostics = [b"! " + found[1] for line in dump.stderr.splitlines() if (found := diagnosticLine.match(line))]
    if dump.returncode and not expectErrors:
        raise Failure("clang exits with %d: %s" % (dump.returncode, b"; ".join(diagnostics).decode()))
    if bool(dump.returncode) != bool(libclangErrors):
        raise Failure("clang exits with %d but libclang sees %d errors" % (dump.returncode, libclangErrors))
    unit.readTokens(tokens.stderr)
    qualifiedNames = {withoutTemplateArguments(line) for line in listed.stdout.decode().splitlines()}
    tree = json.loads(dump.stdout)
    resolveJson(tree, [None])
    for record in records:
        # An invocation in another's body starts at no place of its own in the file.
        if record.kind == macroExpansion and record.extent[0] and record.extent[0][0] == record.extent[0][1]:
            unit.invocations[record.extent[0][1]] = record.extent[1][1][1]
            unit.macros[record.extent[0][1]] = record.spelling
    facts = []  # (position key, keyword, token index, text)

    # Every JSON declaration by its location, for what libclang leaves unexposed or implicit, and by
    # its id, for what a call's callee names.
    jsonDeclarations = {}
    jsonById = {}
    stack = [tree]
    while stack:
        node = stack.pop()
        location = jsonLocation(node.get("loc"))
        if location and node.get("kind", "").endswith("Decl"):
            jsonDeclarations.setdefault(location, []).append(node)
        if node.get("kind", "").endswith("Decl") and "id" in node:
            jsonById[node["id"]] = node
        stack += [child for child in node.get("inner", []) if child]

    # Declarations: each declaration cursor whose own token spells its name. libclang does not visit
    # every declaration the source writes (not a range-for's init-statement), so those a reference
    # names count too when the JSON AST has them as written and they instantiate nothing.
    writtenDeclarations = {(jsonLocation(node.get("loc")), node.get("name")) for node in written(tree) if node.get("kind", "").endswith("Decl")}
    candidates = [record for record in records if libclang.isDeclaration(record.kind) or record.kind == labelStmt]
    visited = {record.identity for record in records}
    for record in records:
        referenced = record.referenced
        if (referenced and referenced.identity not in visited and not referenced.specialized
                and (referenced.location, referenced.spelling) in writtenDeclarations):
            candidates.append(referenced)
            visited.add(referenced.identity)
    declarations = {}  # identity -> (position key, token index)
    declared = {}      # token index -> fact text
    classNames = set()
    wrappers = {record.parentIdentity: record.identity for record in records if record.parentKind == typeAliasTemplateDecl}
    typed = []         # (record, token index, position) of declarations with a type row
    for record in candidates:
        if record.identity in declarations:
            continue
        if record.location is None:
            raise Failure("libclang visits a declaration %s that is in no file" % record.spelling)
        kind = declKinds.get(record.kind)
        if record.kind in (functionTemplate, classTemplate, partialSpecialization):
            kind = declKinds.get(record.templateKind)
        elif record.kind == unexposedDecl:
            jsonKinds = {node["kind"] for node in jsonDeclarations.get(record.location, [])}
            known = jsonKinds & set(unexposedKinds)
            if len(known) != 1:
                raise Failure("libclang leaves %s at %s unexposed, and the JSON AST has %s there, which the format has no row for"
                              % (record.spelling, unit.describe(record.location), sorted(jsonKinds) or "nothing"))
            kind = unexposedKinds[known.pop()]
        elif record.kind in notDeclared:
            continue
        elif kind is None:
            raise Failure("libclang declaration kind %d (%s at %s) has no row in the format" % (record.kind, record.spelling, unit.describe(record.location)))
        if kind is None:
            continue
        index = unit.tokenAt(record.location, "declaration " + record.spelling)
        tokenKind, tokenSpelling = unit.tokens[index][:2]
        name = withoutTemplateArguments(record.spelling)
        if not name or (tokenKind == "identifier" and tokenSpelling != name):
            continue  # a declaration without a name, or whose name is not its own (`typedef struct {} T;`)
        if not (tokenKind == "identifier" or (tokenKind == "operator" and name.startswith("operator"))
                or (tokenKind == "tilde" and name == "~" + unit.tokens[index + 1][1])):
            continue  # no token of its own spells its name
        if kind == "variable" and record.scope is None:
            kind = "local"
        if kind == "parameter" and record.semanticKind not in functionKinds:
            raise Failure("parameter %s at %s belongs to no function or lambda (libclang: kind %d), and the format names only those"
                          % (name, unit.describe(record.location), record.semanticKind))
        if kind not in bareNames:
            if isinstance(record.scope, str):
                raise Failure("%s %s at %s is %s" % (kind, name, unit.describe(record.location), record.scope))
            if record.scope is None:
                raise Failure("%s %s at %s is declared in a function body: the format names only locals, parameters, template "
                              "parameters, bindings and labels there" % (kind, name, unit.describe(record.location)))
            name = "::".join(record.scope + [name])
            if name not in qualifiedNames:
                raise Failure("decl name %s at %s is none of clang's own qualified names (-ast-list)" % (name, unit.describe(record.location)))
            if kind == "conversion":
                # clang's name spells the type converted to as written; the format's, canonical
                # and in the format's spelling like a type row.
                name = name[: name.rindex("operator ")] + "operator " + formatType(record.resultType, unit, classNames)
        position = unit.position(record.location)
        text = "decl\t%s\t%s" % (kind, name)
        if declared.get(index, text) != text:
            raise Failure("two declarations at one token %s: %s and %s" % (unit.describe(record.location), declared[index], text))
        declared[index] = text
        declarations[record.identity] = (position, index)
        facts.append((position, "decl", index, text))
        if kind in classKinds:
            classNames.add(name)
        if kind in ("variable", "local", "parameter", "field", "binding"):
            typed.append((record, index, position))
    # Each scope in a qualified name is a namespace or class with a decl row of its own; clang names
    # an unnamed class by its typedef (`typedef struct { int x; } T;` makes `T::x`).
    scopes = classNames | {text.split("\t")[2] for text in declared.values() if text.split("\t")[1] == "namespace"} | {"(anonymous namespace)"}
    for text in declared.values():
        kind, name = text.split("\t")[1:]
        parts = name.split("::")
        for end in range(1, len(parts) if kind not in bareNames else 1):
            if "::".join(parts[:end]) not in scopes:
                raise Failure("%s %s is in %s, which has no namespace or class decl row of its own" % (kind, name, "::".join(parts[:end])))
    for record, index, position in typed:
        if record.type is None:
            raise Failure("libclang gives %s at %s no type" % (record.spelling, unit.describe(record.location)))
        facts.append((position, "type", index, "type\t" + formatType(record.type, unit, classNames)))
    for wrapper, alias in wrappers.items():
        if alias in declarations:
            declarations[wrapper] = declarations[alias]

    # References: what each reference cursor names, and the names the JSON AST leaves unresolved.
    references = {}  # token index -> (position, target)

    def addReference(index, location, target):
        if index in declared:
            return  # a token that declares is not also a reference
        position = unit.position(location)
        if references.get(index, (position, target)) != (position, target):
            raise Failure("token %s names both %s and %s" % (unit.describe(location), references[index][1], target))
        references[index] = (position, target)

    for record in records:
        if record.kind not in referenceKinds or record.location is None:
            continue
        referenced = record.referenced
        if record.kind in (declRefExpr, memberRefExpr) and (referenced is None or referenced.kind == overloadedDeclRef):
            continue  # clang resolved no declaration: the JSON AST says which name that is
        if referenced is None:
            raise Failure("reference %s at %s names nothing" % (record.spelling, unit.describe(record.location)))
        if record.location not in unit.tokenIndex and unit.inside(record.location).endswith(("_constant", "string_literal")):
            continue  # a user-defined literal's suffix, inside the literal's token: no identifier
        index = unit.tokenAt(record.location, "reference " + record.spelling)
        tokenKind, tokenSpelling = unit.tokens[index][:2]
        name = withoutTemplateArguments(referenced.spelling)
        if tokenKind == "operator" and name.startswith("operator"):
            pass
        elif tokenKind != "identifier":
            continue  # the format has rows only for identifiers and the `operator` keyword
        elif tokenSpelling != name:
            raise Failure("reference at %s is spelled %s but names %s" % (unit.describe(record.location), tokenSpelling, referenced.spelling))
        if record.kind == overloadedDeclRef:
            target = "?"
        elif any(identity in declarations for identity in [referenced.identity] + referenced.specialized):
            identity = next(identity for identity in [referenced.identity] + referenced.specialized if identity in declarations)
            target = unit.row(declarations[identity][0])
        elif referenced.location is None or any(node.get("isImplicit") and withoutTemplateArguments(node.get("name", "")) == name
                                                for node in jsonDeclarations.get(referenced.location, [])):
            target = "implicit"
        else:
            raise Failure("reference at %s names %s, which is neither a declaration of the case nor implicit"
                          % (unit.describe(record.location), referenced.spelling))
        addReference(index, record.location, target)

    operators = {}  # token index -> role
    spans = []      # the span facts
    nulls = set()
    values = []
    jsonOperators = []
    for node in written(tree):
        kind = node.get("kind")
        if kind in ("CXXDependentScopeMemberExpr", "DependentScopeDeclRefExpr", "UnresolvedLookupExpr", "UnresolvedMemberExpr"):
            location = jsonLocation(node["range"]["end"])
            index = unit.tokenAt(location, kind)
            name = node.get("member", node.get("name"))
            if unit.tokens[index][0] != "identifier" or (name is not None and unit.tokens[index][1] != name):
                raise Failure("%s at %s does not end in its name %s" % (kind, unit.describe(location), name))
            addReference(index, location, "?")
        if kind in ("BinaryConditionalOperator", "CXXRewrittenBinaryOperator", "PseudoObjectExpr", "CXXFoldExpr"):
            # The JSON AST gives a fold expression no opcode, and the others no operator of their own.
            raise Failure("%s at %s: clang's JSON AST does not say which operator it is or where" % (kind, unit.describe(jsonLocation(node["range"]["begin"]))))
        if kind in operatorKinds.values():
            jsonOperators.append((kind, jsonLocation(node["range"]["begin"])))
        for index, role in operatorTokens(node, unit):
            if unit.tokens[index][0] != roleTokens[role]:
                raise Failure("operator %s inferred at %s, where the token is %s %r" % (role, unit.describe(unit.tokens[index][2]), *unit.tokens[index][:2]))
            if index in operators:
                raise Failure("two operators at one token %s" % unit.describe(unit.tokens[index][2]))
            operators[index] = "conditional" if role in ("?", ":") else role
        span = spanKind(node, unit)
        if span:
            first = unit.tokenAt(jsonLocation(node["range"]["begin"]), "the start of a %s" % span)
            last = unit.tokenAt(jsonLocation(node["range"]["end"]), "the end of a %s" % span)
            if last < first:
                raise Failure("%s at %s ends before it starts" % (span, unit.describe(jsonLocation(node["range"]["begin"]))))
            end = unit.row(unit.position(unit.tokens[last][2]))
            place = unit.position(unit.tokens[first][2])
            if place == unit.position(unit.tokens[last][2]) and unit.texts[place[0]][place[1]:place[1] + 4] == b"NULL":
                continue  # inside a macro named NULL, which forge reads as one null token
            spans.append((unit.position(unit.tokens[first][2]), "span", (first, -last, span), "span\t%s\t%s" % (span, end)))
        if node.get("castKind") in ("NullToPointer", "NullToMemberPointer"):
            operand = node["inner"][0]
            while operand.get("kind") == "ParenExpr":
                operand = operand["inner"][0]
            index = unit.tokenAt(jsonLocation(operand["range"]["begin"]), "a null pointer constant")
            # A null pointer constant: `0`, `nullptr`, or C's `(void*)0` (itself a null conversion).
            if not (operand.get("kind") in ("IntegerLiteral", "CXXNullPtrLiteralExpr")
                    or (operand.get("kind") == "CStyleCastExpr" and operand.get("castKind") == "NullToPointer")):
                raise Failure("null pointer conversion of a %s at %s" % (operand.get("kind"), unit.describe(unit.tokens[index][2])))
            if index in nulls:
                raise Failure("two null pointer conversions of the token at %s" % unit.describe(unit.tokens[index][2]))
            nulls.add(index)
        try:
            values += statementExpressions(node)
        except Failure as failure:
            raise Failure(str(failure) % unit.describe(jsonLocation(node["range"]["begin"])))
    # The operators libclang visits are those the JSON AST has as written, and the other way round.
    libclangOperators = [(operatorKinds[record.kind], record.operatorBegin) for record in records if record.operatorBegin]
    for missing, seen, source in ((sorted(set(libclangOperators) - set(jsonOperators)), "libclang", "the JSON AST"),
                                  (sorted(set(jsonOperators) - set(libclangOperators)), "the JSON AST", "libclang")):
        if missing:
            raise Failure("%s has a %s at %s that %s does not" % (seen, missing[0][0], unit.describe(missing[0][1]), source))
    if sorted(libclangOperators) != sorted(jsonOperators):
        raise Failure("libclang and the JSON AST count different numbers of operators at one place")
    for index, role in operators.items():
        facts.append((unit.position(unit.tokens[index][2]), "op", index, "op\t" + role))
    for index in nulls:
        facts.append((unit.position(unit.tokens[index][2]), "null", index, "null"))
    facts += spans

    # Values: the type libclang gives the expression a statement holds.
    statementTypes = {}
    for record in records:
        if record.begin:
            statementTypes.setdefault(record.begin, []).append(record.type)
    for node in values:
        location = jsonLocation(node["range"]["begin"])
        found = statementTypes.get(location, [])
        if len(found) != 1:
            raise Failure("%d libclang expressions begin the expression statement at %s" % (len(found), unit.describe(location)))
        if found[0] is None:
            raise Failure("libclang gives the expression statement at %s no type" % unit.describe(location))
        index = unit.tokenAt(location, "an expression statement")
        facts.append((unit.position(location), "value", index, "value\t" + formatType(found[0], unit, classNames)))
    for index, (position, target) in references.items():
        facts.append((position, "ref", index, "ref\t" + target))

    # `/*?*/` before a token: forge must leave it unresolved, so clang's answer is not the fact.
    text = unit.texts[main]
    for found in re.finditer(rb"/\*\?\*/", text):
        key = (main, found.end())
        index = unit.tokenAt((key, key), "the token after /*?*/")
        marked = [i for i, fact in enumerate(facts) if fact[2] == index and fact[1] in ("ref", "value", "null")]
        if not marked:
            raise Failure("/*?*/ at %s marks a token with no ref, value or null fact" % unit.describe((key, key)))
        for i in marked:
            facts[i] = None if facts[i][1] == "null" else facts[i][:3] + (facts[i][1] + "\t?",)
        facts = [fact for fact in facts if fact]

    # `/*overloads:<qualified name>*/` before a name: lookup finds several functions and forge does
    # not choose among them, so the fact is the set, by the qualified name of the first scope lookup
    # searches that has one of them, and not the one clang chose; its call's value is not known.
    for found in re.finditer(rb"/\*overloads:([A-Za-z_][A-Za-z_0-9:]*)\*/", text):
        key = (main, found.end())
        index = unit.tokenAt((key, key), "the token after /*overloads:*/")
        marked = [i for i, fact in enumerate(facts) if fact[2] == index and fact[1] in ("ref", "value")]
        if not any(facts[i][1] == "ref" for i in marked):
            raise Failure("/*overloads:*/ at %s marks a token with no ref fact" % unit.describe((key, key)))
        for i in marked:
            facts[i] = facts[i][:3] + ("ref\toverloads:" + found.group(1).decode() if facts[i][1] == "ref" else "value\t?",)

    facts += callFacts(tree, unit, declared, classNames, jsonById, {fact[2]: fact[3][len("ref "):] for fact in facts if fact[1] == "ref"})

    # Every identifier is accounted for: it declares, refers, or is one the format has no row for.
    attribute = 0
    for index, (kind, spelling, location) in enumerate(unit.tokens):
        if kind == "l_square" and index + 1 < len(unit.tokens) and unit.tokens[index + 1][0] == "l_square":
            attribute = max(attribute, 1)
        if kind == "r_square" and attribute and index and unit.tokens[index - 1][0] == "r_square":
            attribute = 0
        if kind != "identifier" or index in declared or index in references:
            continue
        if attribute or spelling in ("override", "final"):
            continue  # an attribute's name, or an identifier with a special meaning
        if index and unit.tokens[index - 1][0] == "tilde" and index - 1 in declared:
            continue  # the class name of a destructor's name, whose row is at the `~`
        raise Failure("identifier %s at %s neither declares nor names anything clang shows" % (spelling, unit.describe(location)))

    if not facts:
        raise Failure("clang gives no fact")
    facts.sort(key=lambda fact: (unit.lineColumn(fact[0]) if fact[0][0] == main else (0, 0), keywords.index(fact[1]), fact[2]))
    return dump.returncode, [("%s\t%s" % (unit.row(fact[0]), fact[3])).encode() for fact in facts] + diagnostics, len(facts)


def operatorTokens(node, unit):
    """The (token index, role) of each operator token of a JSON AST node, inferred from its operands'
    ranges, each checked to sit between those operands."""
    kind = node.get("kind")
    inner = node.get("inner", [])

    def begin(child):
        return unit.tokenAt(jsonLocation(child["range"]["begin"]), "the start of an operand")

    def end(child):
        return unit.tokenAt(jsonLocation(child["range"]["end"]), "the end of an operand")

    def between(left, right, role):
        index = end(left) + 1
        if begin(right) != index + 1:
            raise Failure("operator %s: the operands at %s and %s are not one token apart" % (role, unit.describe(jsonLocation(left["range"]["end"])),
                                                                                              unit.describe(jsonLocation(right["range"]["begin"]))))
        return index

    if kind in ("BinaryOperator", "CompoundAssignOperator"):
        role = binaryRoles[node["opcode"]]
        return [(between(inner[0], inner[1], role), role)]
    if kind == "UnaryOperator":
        opcode = node["opcode"]
        if node.get("isPostfix"):
            role = postfixRoles[opcode]
            if end(node) != end(inner[0]) + 1:
                raise Failure("postfix %s at %s does not follow its operand" % (opcode, unit.describe(jsonLocation(node["range"]["end"]))))
            return [(end(node), role)]
        if opcode not in prefixRoles:
            raise Failure("unary operator %s at %s has no role in the format" % (opcode, unit.describe(jsonLocation(node["range"]["begin"]))))
        if begin(node) + 1 != begin(inner[0]):
            raise Failure("prefix %s at %s does not precede its operand" % (opcode, unit.describe(jsonLocation(node["range"]["begin"]))))
        return [(begin(node), prefixRoles[opcode])]
    if kind == "ConditionalOperator":
        return [(between(inner[0], inner[1], "?"), "?"), (between(inner[1], inner[2], ":"), ":")]
    if kind == "CXXOperatorCallExpr":
        callee = inner[0]
        while callee.get("kind") == "ImplicitCastExpr":
            callee = callee["inner"][0]
        name = callee.get("referencedDecl", {}).get("name", callee.get("name"))
        if name in roleless:
            return []
        if not name or not name.startswith("operator"):
            raise Failure("overloaded operator call at %s calls %s" % (unit.describe(jsonLocation(node["range"]["begin"])), name))
        opcode, arguments = name[len("operator"):], inner[1:]
        if len(arguments) == 2 and opcode in postfixRoles:
            index, role = end(node), postfixRoles[opcode]
        elif len(arguments) == 2:
            role = binaryRoles[opcode]
            index = between(arguments[0], arguments[1], role)
        elif len(arguments) == 1 and opcode in prefixRoles:
            index, role = begin(node), prefixRoles[opcode]
        else:
            raise Failure("%s with %d operands at %s has no role in the format" % (name, len(arguments), unit.describe(jsonLocation(node["range"]["begin"]))))
        if unit.tokenAt(jsonLocation(callee["range"]["begin"]), "an overloaded operator") != index:
            raise Failure("%s is at %s, not where its operands put it" % (name, unit.describe(jsonLocation(callee["range"]["begin"]))))
        return [(index, role)]
    return []


functionDeclarations = {"FunctionDecl", "CXXMethodDecl", "CXXConstructorDecl", "CXXDestructorDecl", "CXXConversionDecl"}
# Callees clang left unresolved in a template, by the kind of call the format gives them.
unresolvedCallees = {"UnresolvedLookupExpr": "direct", "DependentScopeDeclRefExpr": "direct",
                     "CXXDependentScopeMemberExpr": "member", "UnresolvedMemberExpr": "member"}
namedCallees = {"DeclRefExpr", "MemberExpr"} | set(unresolvedCallees)


def withoutParentheses(node):
    """node through clang's implicit casts and parentheses (IgnoreParenImpCasts)."""
    while node.get("kind") in ("ImplicitCastExpr", "ParenExpr"):
        node = node["inner"][0]
    return node


def calledThrough(node):
    """The expression a callee expression names what it calls by, as clang's
    Expr::getReferencedDeclOfCallee finds it: through parentheses, `*`, `&` and unary `+`, and to the
    right of `.*` and `->*`."""
    node = withoutParentheses(node)
    while True:
        if node.get("kind") == "UnaryOperator" and node["opcode"] in ("*", "&", "+"):
            node = withoutParentheses(node["inner"][0])
        elif node.get("kind") == "BinaryOperator" and node["opcode"] in (".*", "->*"):
            node = withoutParentheses(node["inner"][1])
        else:
            return node


def nameToken(node, unit):
    """The token of the name a name expression (namedCallees) ends in, before its template
    arguments: the `operator` of an operator's name."""
    kind = node["kind"]
    name = {"DeclRefExpr": node.get("referencedDecl", {}).get("name"), "CXXDependentScopeMemberExpr": node.get("member")}.get(kind, node.get("name"))
    index = unit.tokenAt(jsonLocation(node["range"]["end"]), "the end of a callee's name")
    if unit.tokens[index][0] in ("greater", "greatergreater") and name and unit.tokens[index][1] != name:
        depth = 0
        while index > 0:
            depth += {"greater": 1, "greatergreater": 2, "less": -1}.get(unit.tokens[index][0], 0)
            index -= 1
            if depth == 0:
                break
    if name and name.startswith("operator"):
        while index > 0 and unit.tokens[index][0] != "operator":
            index -= 1
        return index
    if unit.tokens[index][0] != "identifier" or (name and unit.tokens[index][1] != name):
        raise Failure("callee %s at %s does not end in its name %s" % (kind, unit.describe(unit.tokens[index][2]), name))
    return index


def callFacts(tree, unit, declared, classNames, jsonById, refTexts):
    """The call facts: each call of a function the source writes (clang's CallExpr and
    CXXMemberCallExpr; an overloaded operator's, a constructor's, a destructor's and a conversion's
    are not), `call <kind> <callee> <caller> <macro>` (a tab apart) at the callee's name, or at the callee
    expression's first token when that is no name (`(*fp)(x)`, `get()(x)`, `table[i](x)`). kind:
    direct for a function named (a static member too), member for a non-static member function
    through an object or `this`, pointer for anything else. callee: as the ref row of the name
    calledThrough finds names it, `?` when there is none. caller: the decl row's name of the function
    whose body holds the call, a lambda's call operator as `lambda@<line>:<column>::operator()` (the
    closure's type row and the operator's name, as decl rows have no row for either), `-` outside
    any body (a namespace-scope initializer, a default argument). macro: the outermost macro the
    place's token came from, `-` when it came from no macro's text. declared: token index -> decl fact
    text. refTexts: token index -> the target its ref fact gives, markers applied."""

    def callerName(node):
        if node["kind"] == "LambdaExpr":
            return formatType(node["type"]["qualType"], unit, classNames) + "::operator()"
        index = unit.tokenAt(jsonLocation(node["loc"]), "a function's name")
        if index not in declared:
            raise Failure("the function at %s whose body holds a call has no decl row" % unit.describe(unit.tokens[index][2]))
        return declared[index].split("\t", 2)[2]

    found = []  # (call node, caller)

    def findCalls(node, caller):
        kind = node.get("kind")
        if kind in ("CallExpr", "CXXMemberCallExpr"):
            found.append((node, caller))
        for child in writtenChildren(node):
            inner = caller
            if kind in functionDeclarations:
                inner = callerName(node) if child.get("kind") in ("CompoundStmt", "CXXTryStmt", "CXXCtorInitializer") else "-"
            elif kind == "LambdaExpr" and child is node["inner"][-1]:
                inner = callerName(node)
            findCalls(child, inner)

    findCalls(tree, "-")
    facts = []
    for node, caller in found:
        callee = node["inner"][0]
        named, target = withoutParentheses(callee), calledThrough(callee)
        targetKind = target.get("kind")
        if targetKind in unresolvedCallees:
            kind = unresolvedCallees[targetKind]
        elif targetKind in ("DeclRefExpr", "MemberExpr"):
            reference = target["referencedDecl"]["id"] if targetKind == "DeclRefExpr" else target["referencedMemberDecl"]
            if reference not in jsonById:
                raise Failure("the callee at %s names a declaration the JSON AST does not have" % unit.describe(jsonLocation(target["range"]["begin"])))
            declaration = jsonById[reference]
            while "previousDecl" in declaration and declaration["previousDecl"] in jsonById:
                declaration = jsonById[declaration["previousDecl"]]  # `static` is the first declaration's
            declarationKind = declaration["kind"]
            if declarationKind in ("CXXConstructorDecl", "CXXDestructorDecl", "CXXConversionDecl"):
                continue
            if declarationKind == "FunctionDecl" or (declarationKind == "CXXMethodDecl" and declaration.get("storageClass") == "static"):
                kind = "direct"
            elif declarationKind == "CXXMethodDecl":
                kind = "member"
            elif declarationKind in ("VarDecl", "ParmVarDecl", "FieldDecl", "NonTypeTemplateParmDecl", "BindingDecl"):
                kind = "pointer"
            else:
                raise Failure("a call at %s through a %s, which has no kind in the format" % (unit.describe(jsonLocation(target["range"]["begin"])), declarationKind))
        else:
            kind = "pointer"
        if named.get("kind") in namedCallees:
            place = nameToken(named, unit)
        else:
            place = unit.tokenAt(jsonLocation(callee["range"]["begin"]), "the start of a callee")
        if targetKind in namedCallees:
            calleeToken = nameToken(target, unit)
            if calleeToken not in refTexts:
                raise Failure("the callee's name at %s has no ref fact" % unit.describe(unit.tokens[calleeToken][2]))
            called = refTexts[calleeToken]
        else:
            called = "?"
        location = unit.tokens[place][2]
        position = unit.position(location)
        macro = "-"
        if location[0] != location[1] and position == location[1]:
            if position not in unit.macros:
                raise Failure("no macro invocation that libclang records starts at %s" % unit.describe(location))
            macro = unit.macros[position]
        text = "call\t%s\t%s\t%s\t%s" % (kind, called, caller, macro)
        facts.append((position, "call", (place, text), text))
    return facts


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: cases.py <the pinned LLVM's bin directory>")
    libclang = Libclang(sys.argv[1])
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cases.txt")
    with open(path, "rb") as source:
        lines = source.read().replace(b"\r\n", b"\n").split(b"\n")
    out = []
    name = ""
    files = []      # of the case at hand
    options = []
    section = b""   # the kind of the section at hand
    total = 0
    for line in lines + [b"== "]:
        if line.startswith(b"-- clang") or (line.startswith(b"-- forge") and section != b"clang"):
            # The clang section goes where the old one was, or before the forge section.
            try:
                status, body, count = clangFacts(libclang, sys.argv[1], files, options)
            except Failure as failure:
                sys.exit("cases.py: case %s: %s" % (name, failure))
            out.append(b"-- clang %d" % status)
            out += body
            total += count
            print("%s: %d facts" % (name, count), file=sys.stderr)
        if line.startswith(b"== "):
            name = line.split()[1].decode() if len(line.split()) > 1 else ""
            options = [word.decode() for word in line.split()[2:]]
            files = []
            section = b""
        elif line.startswith(b"-- "):
            section = line.split()[1]
            if section == b"file":
                files.append((line.split()[2].decode(), b""))
        elif section == b"file":
            files[-1] = (files[-1][0], files[-1][1] + line + b"\n")
        if section != b"clang":
            out.append(line)
    with open(path, "wb") as result:
        result.write(b"\n".join(out[:-1]))
    print("cases.py: %d facts written" % total, file=sys.stderr)


main()
