# Writes into cases.txt what the pinned clang makes of each case: the tokens that the tests of
# `forge tokens --expanded` then require of forge, so that the expected side of those tests is
# clang's and not forge's own reading. Run after a case is added or changed, or the pinned LLVM
# changes (build.sh names the version):
#
#     uv run --project harness python toolkit/fixtures/tokens/cases.py <the pinned LLVM's bin directory>
#
# cases.txt is one case after another:
#
#     == <name> [<options of the unit's compile command>]
#     -- file <path>            written by hand: a file of the case, the first one the unit. A unit
#     <its text>                whose path ends in .c is C.
#     -- clang <exit status>    written here: each preprocessed token on a line, its kind, a
#     <kind> <token>            space and its spelling, a line end or tab in it as \n or \t the
#     ! <diagnostic>            way forge tokens prints one, adjacent string literals joined by
#                               one space as translation phase 6 joins them; then clang's errors
#                               and warnings, for the reader. The kind is the one of forge's
#                               (name, keyword, literal, operator, header, other) that what
#                               clang's lexer calls the token falls in: `forgeKind` below.
#     -- forge <exit code>      written by hand: what `forge tokens --expanded` exits with and the
#     <problems>                problems it names, as it prints them.
#
# clang is run as `clang -fsyntax-only -Xclang -dump-tokens <options> <unit>` in a directory that
# holds the case's files: its own lexer's tokens after preprocessing. A case that names no --target
# has the one below, so that every machine writes the same file.
import os
import re
import subprocess
import sys
import tempfile

target = "--target=x86_64-unknown-linux-gnu"
# As predefines.py has it: the Microsoft compiler's version clang takes when it finds no Visual
# Studio, given so that every machine writes the same file.
microsoft = "-fms-compatibility-version=19.33"
tokenLine = re.compile(rb"^(\w+)\s+'(.*)'\s+Loc=<")
diagnosticLine = re.compile(rb"^[^:]+:(\d+:\d+: (?:error|warning): .*)$")
escapes = {b"n": b"\n", b"t": b"\t", b'"': b'"', b"\\": b"\\"}
# What clang's lexer calls each punctuator, a digraph and an alternative token (`and`) included.
punctuators = set(b"""l_square r_square l_paren r_paren l_brace r_brace period ellipsis amp ampamp ampequal star starequal plus
    plusplus plusequal minus arrow minusminus minusequal tilde exclaim exclaimequal slash slashequal percent percentequal less
    lessless lessequal lesslessequal spaceship greater greatergreater greaterequal greatergreaterequal caret caretequal pipe
    pipepipe pipeequal question colon semi equal equalequal comma hash hashhash hashat periodstar arrowstar coloncolon at
    lesslessless greatergreatergreater caretcaret""".split())


def forgeKind(kind):
    """The kind `forge tokens` prints for a token that clang's lexer calls kind: `true`, `false`
    and `nullptr` are keywords to clang and literals to forge; any kind that is no identifier, no
    literal and no punctuator is a keyword's."""
    if kind == b"identifier":
        return b"name"
    if kind in (b"numeric_constant", b"true", b"false", b"nullptr") or kind.endswith((b"char_constant", b"string_literal")):
        return b"literal"
    if kind == b"unknown":
        return b"other"
    if kind == b"header_name":
        return b"header"
    return b"operator" if kind in punctuators else b"keyword"


def unescaped(spelling):
    """A token's spelling from the form -dump-tokens prints it in."""
    return re.sub(rb"\\([0-7]{3}|.)", lambda found: bytes([int(found[1], 8)]) if len(found[1]) == 3 else escapes[found[1]], spelling)


def clangTokens(binDirectory, files, options):
    """What clang makes of a case. files: its (path, text) pairs, the unit first. options: those of
    its compile command. Returns clang's exit status and the lines of the case's clang section."""
    with tempfile.TemporaryDirectory() as directory:
        for path, text in files:
            os.makedirs(os.path.dirname(os.path.join(directory, path)), exist_ok=True)
            with open(os.path.join(directory, path), "wb") as out:
                out.write(text)
        arguments = [os.path.join(binDirectory, "clang"), "-fsyntax-only", "-Xclang", "-dump-tokens", "-fno-caret-diagnostics", "-ferror-limit=0"] + options
        arguments += [] if any(option.startswith("--target=") for option in options) else [target]
        arguments += [microsoft] if any(option.startswith("--target=") and "windows" in option for option in options) else []
        ran = subprocess.run(arguments + [files[0][0]], cwd=directory, stdin=subprocess.DEVNULL, capture_output=True)
    tokens = []
    diagnostics = []
    wasString = False
    for line in ran.stderr.splitlines():
        if found := tokenLine.match(line):
            kind, spelling = found[1], unescaped(found[2]).replace(b"\n", b"\\n").replace(b"\t", b"\\t")
            isString = kind.endswith(b"string_literal")
            if kind == b"eof":
                continue
            if isString and wasString:
                tokens[-1] += b" " + spelling
            else:
                tokens.append(forgeKind(kind) + b" " + spelling)
            wasString = isString
        elif found := diagnosticLine.match(line):
            diagnostics.append(b"! " + found[1])
    return ran.returncode, tokens + diagnostics


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: cases.py <the pinned LLVM's bin directory>")
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cases.txt")
    with open(path, "rb") as source:
        lines = source.read().replace(b"\r\n", b"\n").split(b"\n")
    out = []
    files = []      # of the case at hand
    options = []
    section = b""   # the kind of the section at hand
    for line in lines + [b"== "]:
        if line.startswith(b"-- clang") or (line.startswith(b"-- forge") and section != b"clang"):
            # The clang section goes where the old one was, or before the forge section.
            status, body = clangTokens(sys.argv[1], files, options)
            out.append(b"-- clang %d" % status)
            out += body
        if line.startswith(b"== "):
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


main()
