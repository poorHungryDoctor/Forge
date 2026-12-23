# Writes unicode.txt: which characters an identifier may hold and what each character is named, as
# the pinned clang has them, so that the scanner of `forge tokens` reads `café`, a name written
# in another script and `\N{LATIN SMALL LETTER E WITH ACUTE}` as that clang does, with no clang at
# run time. Run when the pinned LLVM changes (build.sh names the version):
#
#     uv run --project harness python toolkit/unicode.py <the pinned LLVM's bin directory> <directory>
#
# The directory holds UnicodeData.txt and NameAliases.txt of the Unicode Character Database, from
# https://www.unicode.org/Public/<version>/ucd/, of the newest version every name of which that
# clang takes: the run prints the names it does not take, and with any the version is too new. It
# holds license.txt too, the licence Unicode, Inc. gives those files under: the database's own
# directory has no copy, its files name https://www.unicode.org/terms_of_use.html, and that page
# names https://www.unicode.org/license.txt. Its copyright and permission notice must go with every
# copy of the data, so unicode.txt starts with it, word for word. The `ranges` and `names` sections
# are that data.
#
# Identifiers. clang has three sets, by language: C++ of any standard and C from C23 (the
# standard's XID_Start and XID_Continue, with what clang adds to them), C11 and C17 (the ranges of
# C11's Annex D), and C99 and before (those of C99's). Each is asked of clang itself, a character
# at a time, by what it makes of
#
#     #if __is_identifier(<character>)        the character can start an identifier
#     #define a<character>                    the character can go on one: `a` is then no macro
#     #ifndef a
#
# for every character from U+0080 on. The run stops when two languages said to share a set do not.
#
# Names. Each name and alias of the two files is kept when clang gives it the file's code in
#
#     #if U'\N{<name>}' == 0x<code>
#
# A range the first file gives by its ends (`<CJK Ideograph, First>`) is written as the prefix its
# names share, each name being the prefix and the code; the Hangul syllables, whose names are
# composed, are left to the scanner.
import os
import re
import subprocess
import sys
import tempfile

target = "--target=x86_64-unknown-linux-gnu"
families = {"xid": [["-x", "c++"], ["-x", "c++", "-std=c++03"], ["-x", "c", "-std=c23"]],
            "c11": [["-x", "c", "-std=c11"], ["-x", "c", "-std=c17"]],
            "c99": [["-x", "c", "-std=c99"], ["-x", "c", "-std=c89"]]}
rangePrefixes = {"CJK Ideograph": "CJK UNIFIED IDEOGRAPH-", "Tangut Ideograph": "TANGUT IDEOGRAPH-", "Khitan Small Script": "KHITAN SMALL SCRIPT CHARACTER-"}
unnamedRanges = ("Hangul Syllable", "Non Private Use High Surrogate", "Private Use High Surrogate", "Low Surrogate", "Private Use", "Plane 15 Private Use",
                 "Plane 16 Private Use")


def preprocessed(binDirectory, options, text):
    """What `clang -E -P` prints for text, and how many errors it names."""
    with tempfile.TemporaryDirectory() as tree:
        path = os.path.join(tree, "probe.txt")
        with open(path, "w", encoding="utf-8", newline="") as out:
            out.write(text)
        ran = subprocess.run([os.path.join(binDirectory, "clang"), "-E", "-P", "-ferror-limit=0", "-fno-caret-diagnostics", target] + options + [path], capture_output=True)
    return ran.stdout.decode("utf-8").split(), ran.stderr.count(b": error: ")


def identifierSets(binDirectory, options):
    """The characters from U+0080 on that can start an identifier and that can go on one."""
    points = [point for point in range(0x80, 0x110000) if not 0xD800 <= point <= 0xDFFF]
    start, errors = preprocessed(binDirectory, options, "".join("#if __is_identifier(%s)\n%X\n#endif\n" % (chr(point), point) for point in points))
    if errors:
        sys.exit("unicode.py: clang names %d errors where an identifier's start is asked for" % errors)
    more, errors = preprocessed(binDirectory, options, "".join("#define a%s\n#ifndef a\n%X\n#endif\n#undef a\n" % (chr(point), point) for point in points))
    if errors:
        sys.exit("unicode.py: clang names %d errors where an identifier's next character is asked for" % errors)
    return [int(point, 16) for point in start], [int(point, 16) for point in more]


def ranges(points):
    """Sorted points as lines, each a point or a first and a last one."""
    lines = []
    first = last = None
    for point in points + [None]:
        if last is not None and point == last + 1:
            last = point
            continue
        if first is not None:
            lines.append("%X" % first if first == last else "%X-%X" % (first, last))
        first = last = point
    return lines


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: unicode.py <the pinned LLVM's bin directory> <directory of UnicodeData.txt, NameAliases.txt and license.txt>")
    binDirectory, database = sys.argv[1], sys.argv[2]
    licence = open(os.path.join(database, "license.txt"), encoding="utf-8").read().strip("\n").split("\n")
    if "COPYRIGHT AND PERMISSION NOTICE" not in licence or any(line.startswith("[") for line in licence):
        sys.exit("unicode.py: license.txt is not Unicode's licence, or has a line unicode.txt would read as a heading")
    # The database's version is in the first line of each of its files but UnicodeData.txt.
    first = open(os.path.join(database, "NameAliases.txt"), encoding="utf-8").readline()
    if not (databaseVersion := re.fullmatch(r"# NameAliases-(\d+\.\d+\.\d+)\.txt\n", first)):
        sys.exit("unicode.py: NameAliases.txt does not start with its version")
    version = subprocess.run([os.path.join(binDirectory, "clang"), "--version"], capture_output=True, text=True).stdout.split("\n")[0]
    sections = []
    for family, languages in families.items():
        sets = None
        for options in languages:
            print("unicode.py: identifiers,", " ".join(options), file=sys.stderr)
            found = identifierSets(binDirectory, options)
            if sets is not None and found != sets:
                sys.exit("unicode.py: %s does not have the identifier characters of %s" % (" ".join(options), " ".join(languages[0])))
            sets = found
        if not set(sets[0]) <= set(sets[1]):
            sys.exit("unicode.py: a character starts an identifier of %s and cannot go on one" % family)
        sections.append(("start " + family, ranges(sets[0])))
        sections.append(("continue " + family, ranges(sets[1])))

    named = {}
    spans = []
    open_ = None
    for line in open(os.path.join(database, "UnicodeData.txt"), encoding="utf-8"):
        fields = line.split(";")
        code, name = int(fields[0], 16), fields[1]
        if found := re.fullmatch(r"<(.*), (First|Last)>", name):
            if found[2] == "First":
                open_ = (found[1], code)
                continue
            kind = re.sub(r" (Extension [A-Z]|Supplement)$", "", open_[0])
            if kind in rangePrefixes:
                spans.append((rangePrefixes[kind], open_[1], code))
            elif kind not in unnamedRanges:
                sys.exit("unicode.py: UnicodeData.txt has a range this script does not know: " + open_[0])
        elif not name.startswith("<"):
            named[name] = code
    for line in open(os.path.join(database, "NameAliases.txt"), encoding="utf-8"):
        fields = line.strip().split(";")
        if len(fields) == 3 and not line.startswith("#"):
            named[fields[1]] = int(fields[0], 16)
    names = sorted(named)
    # A range is taken when clang takes the names of its ends.
    asked = [(name, named[name]) for name in names] + [(prefix + "%X" % end, end) for prefix, first, last in spans for end in (first, last)]
    taken, errors = preprocessed(binDirectory, ["-x", "c++"], "".join("#if U'\\N{%s}' == 0x%X\n%d\n#endif\n" % (name, code, index) for index, (name, code) in enumerate(asked)))
    taken = {int(index) for index in taken}
    refused = [name for index, (name, code) in enumerate(asked) if index not in taken]
    for name in refused:
        print("unicode.py: clang does not take", name, file=sys.stderr)
    if any(index not in taken for index in range(len(names), len(asked))):
        sys.exit("unicode.py: clang does not take the names of a range")
    sections.append(("ranges", ["%s;%X;%X" % span for span in spans]))
    sections.append(("names", ["%s;%X" % (name, named[name]) for index, name in enumerate(names) if index in taken]))

    lines = ["// Which characters an identifier may hold and what each character is named, as " + version.strip() + " has them:",
             "// asked of clang itself by unicode.py, which says how, with the names of the Unicode Character",
             "// Database's UnicodeData.txt and NameAliases.txt; not edited by hand. `start` and `continue`: the",
             "// characters from U+0080 on that can start an identifier and that can go on one, for C++ and C",
             "// from C23 (xid), for C11 and C17 (c11) and for C99 and before (c99); a line is a character or a",
             "// first and a last one. `ranges`: a prefix, then the first and the last character whose name is",
             "// the prefix and its own code. `names`: a name or alias and its character, sorted by name.",
             "//",
             "// `ranges` and `names` are data of the Unicode Character Database, version " + databaseVersion[1] + ": the names and",
             "// codes of UnicodeData.txt and NameAliases.txt, https://www.unicode.org/Public/" + databaseVersion[1] + "/ucd/.",
             "// Unicode, Inc. gives them under the licence that follows, https://www.unicode.org/license.txt,",
             "// word for word.",
             ""] + licence + [""]
    for heading, body in sections:
        lines.append("[" + heading + "]")
        lines += body
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "unicode.txt")
    with open(path, "w", encoding="utf-8", newline="\n") as out:
        out.write("\n".join(lines) + "\n")
    print("unicode.txt: %d lines; %d names and aliases, %d more that clang does not take; %s" %
          (len(lines), len(taken & set(range(len(names)))), len(refused), ", ".join("%s %d" % (heading, len(body)) for heading, body in sections[:-1])))


main()
