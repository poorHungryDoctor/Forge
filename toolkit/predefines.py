# Writes predefines.txt, the macros the pinned clang predefines, which forge tokens starts a unit
# with, and what it answers the questions a condition may ask it (`__has_feature(cxx_rtti)`). Run
# after the pinned LLVM changes (build.sh names the version):
#
#     uv run --project harness python toolkit/predefines.py <the pinned LLVM's bin directory>
#
# It asks clang itself, once for each target, driver, language and standard below, and writes what
# the answers share once: a section's lines are added to those of the sections before it that the
# unit also matches. Every answer is then rebuilt from the sections and compared, so a file that is
# written is one that gives back exactly what clang said.
#
# clang has no list of the names its questions know, so each question is first asked of every
# run of identifier characters in the clang binary itself, where those names are strings, under
# the oldest and the newest standard of each language for each target; the names that some answer
# is not 0 for are then asked under every standard. A name clang knows that is not such a run of
# bytes in the binary is missed: forge answers 0 for it and counts the question as unanswered.
import os
import re
import subprocess
import sys

targets = ["x86_64-pc-windows-msvc", "aarch64-pc-windows-msvc", "x86_64-unknown-linux-gnu", "aarch64-unknown-linux-gnu", "x86_64-apple-darwin",
           "arm64-apple-darwin"]
# Each group is one standard under the names a command may give it. clang-cl takes its own with
# /std: and clang's with /clang:-std=.
standards = {
    ("c++", "clang"): [["c++98", "c++03"], ["gnu++98", "gnu++03"], ["c++11", "c++0x"], ["gnu++11", "gnu++0x"], ["c++14", "c++1y"], ["gnu++14", "gnu++1y"],
                       ["c++17", "c++1z"], ["gnu++17", "gnu++1z"], ["c++20", "c++2a"], ["gnu++20", "gnu++2a"], ["c++23", "c++2b"], ["gnu++23", "gnu++2b"],
                       ["c++26", "c++2c"], ["gnu++26", "gnu++2c"]],
    ("c", "clang"): [["c89", "c90", "ansi"], ["gnu89", "gnu90"], ["c99", "c9x"], ["gnu99", "gnu9x"], ["c11", "c1x"], ["gnu11", "gnu1x"], ["c17", "c18"],
                     ["gnu17", "gnu18"], ["c23", "c2x"], ["gnu23", "gnu2x"], ["c2y"], ["gnu2y"]],
}
ownStandards = {"c++": ["c++14", "c++17", "c++20", "c++23preview", "c++latest"], "c": ["c11", "c17", "clatest"]}
for language, own in ownStandards.items():
    clangs = standards[(language, "clang")]
    standards[(language, "cl")] = clangs + [[name] for name in own if not any(name in names for names in clangs)]
# clang takes the Microsoft compiler's version from the Visual Studio it finds; 19.33 is what it
# takes when it finds none, given here so that every machine writes the same file.
microsoft = "-fms-compatibility-version=19.33"


def command(driver, language, target, standard, own=False):
    """The arguments that make clang print its predefined macros. driver: clang or cl. own: give
    clang-cl the standard as one of its own."""
    if driver == "cl":
        arguments = ["clang-cl", "/clang:-dM", "/E", "/TP" if language == "c++" else "/TC", "--target=" + target, "/clang:" + microsoft]
        return arguments + ([("/std:" if own else "/clang:-std=") + standard] if standard else []) + ["-"]
    arguments = ["clang", "-dM", "-E", "-x", language, "--target=" + target] + ([microsoft] if "windows" in target else [])
    return arguments + (["-std=" + standard] if standard else []) + ["-"]


# The questions with a name between their parentheses. `__is_identifier` is written down as its
# opposite, `keyword(name) 1` for a name it answers 0 for: the keywords of the language.
questions = ["__has_feature", "__has_extension", "__has_builtin", "__has_constexpr_builtin", "__has_attribute", "__has_cpp_attribute", "__has_c_attribute",
             "__has_declspec_attribute", "__is_identifier"]
# Those the target alone answers.
targetQuestions = ["__is_target_arch", "__is_target_vendor", "__is_target_os", "__is_target_environment", "__is_target_variant_os",
                   "__is_target_variant_environment"]
# The macros clang computes that are the same all through a unit: a #define line each.
computedMacros = ["__FLT_EVAL_METHOD__"]
# The scopes an attribute may be asked for in: `__has_cpp_attribute(gnu::unused)`.
scopes = ["gnu", "clang", "msvc", "gsl", "omp", "ompx", "riscv", "hlsl", "vk", "sycl"]


def nameOf(line):
    """What a line of predefines.txt is about: its macro, or for an answer the question."""
    word = line.split(" ", 2)[1]
    return word if line.startswith("#answer ") else word.split("(")[0]


def answers(binDirectory, arguments, asked):
    """What clang answers under arguments (as `command` gives them) to each question of asked,
    such as `__has_feature(cxx_rtti)`: the question to its `#answer` line, which ends with the
    answer as clang spells it (`201907L`), without those it answers 0. One of `computedMacros`
    gives its #define line."""
    operands = sorted({word for question in asked if "(" in question and not question.startswith("__has_warning")
                       for word in re.findall(r"[A-Za-z_]\w*", question.split("(", 1)[1])})
    # A name that is a macro would be replaced where a question expands its operand.
    text = "".join("#undef " + operand + "\n" for operand in operands if operand not in questions + targetQuestions + computedMacros)
    text += "".join('"' + question.replace('"', "'") + '" ' + question + "\n" for question in asked)
    extra = ["/clang:-ferror-limit=0", "/clang:-w"] if arguments[0] == "clang-cl" else ["-P", "-ferror-limit=0", "-w"]
    ran = subprocess.run([os.path.join(binDirectory, arguments[0])] + [argument for argument in arguments[1:] if not argument.endswith("-dM")] + extra,
                         input=text.encode(), capture_output=True)
    found = {}
    for line in ran.stdout.decode("utf-8", "replace").splitlines():
        if matched := re.fullmatch(r'"(.*)" (\d+L?)', line.strip()):
            question, value = matched[1].replace("'", '"'), matched[2]
            if question.startswith("__is_identifier("):
                question, value = "keyword(" + question.split("(", 1)[1], "0" if value != "0" else "1"
            if question in computedMacros:
                found[question] = "#define " + question + " " + value
            elif value != "0":
                found[question] = "#answer " + question + " " + value
    return found


def knownQuestions(binDirectory):
    """Every question some answer of clang is not 0 for, sorted."""
    with open(os.path.join(binDirectory, "clang.exe" if os.name == "nt" else "clang"), "rb") as binary:
        data = binary.read()
    names = sorted({name.decode() for name in re.findall(rb"[A-Za-z_][A-Za-z0-9_]{1,79}", data)} - set(questions + targetQuestions))
    known = set()
    broad = []
    for language in ["c", "c++"]:
        groups = standards[(language, "clang")]
        for target in targets:
            broad += [command("clang", language, target, group[0]) for group in (groups[0], groups[1], groups[-2], groups[-1])]
            if "windows" in target:
                broad += [command("cl", language, target, None), command("cl", language, target, ownStandards[language][-1], True)]
    for number, arguments in enumerate(broad):
        print("predefines.py: the names clang knows,", number + 1, "of", len(broad), file=sys.stderr)
        for question in questions:
            known |= answers(binDirectory, arguments, [question + "(" + name + ")" for name in names]).keys()
    for target in targets:
        for question in targetQuestions:
            known |= answers(binDirectory, command("clang", "c++", target, None), [question + "(" + name + ")" for name in names]).keys()
    # An attribute in a scope, asked of every name under one command of each driver and then, with
    # the rest of the questions, of every name that is an attribute anywhere.
    for arguments in [command("clang", "c++", targets[2], standards[("c++", "clang")][-1][0]), command("cl", "c++", targets[0], ownStandards["c++"][-1], True)]:
        for scope in scopes:
            for question in ["__has_cpp_attribute", "__has_c_attribute"]:
                known |= answers(binDirectory, arguments, [question + "(" + scope + "::" + name + ")" for name in names]).keys()
    attributes = {question.split("(", 1)[1].rstrip(")").split("::")[-1] for question in known if "attribute(" in question}
    known |= {question + "(" + scope + "::" + name + ")" for question in ["__has_cpp_attribute", "__has_c_attribute"] for scope in scopes for name in attributes}
    # A warning is asked for by its option: any run of the characters an option's name has.
    options = sorted({option.decode() for option in re.findall(rb"[A-Za-z][A-Za-z0-9+#=._-]{1,79}", data)})
    known |= answers(binDirectory, command("clang", "c++", targets[2], None), ['__has_warning("-W' + option + '")' for option in options]).keys()
    return sorted(question.replace("keyword(", "__is_identifier(") for question in known) + computedMacros


def predefined(binDirectory, arguments, asked=()):
    """What clang predefines under arguments and answers to the questions asked: each macro's name
    to its #define line and each question to its #answer line."""
    ran = subprocess.run([os.path.join(binDirectory, arguments[0])] + arguments[1:], stdin=subprocess.DEVNULL, capture_output=True, text=True, check=True)
    macros = {}
    for line in ran.stdout.splitlines():
        macros[nameOf(line)] = line
    return macros | answers(binDirectory, arguments, asked)


def change(before, after):
    """The lines that turn the macros before into those after: a #define replaces an earlier one."""
    lines = []
    for name in sorted(before.keys() | after.keys()):
        if before.get(name) != after.get(name):
            lines.append(after[name] if name in after else "#answer " + name + " 0" if "(" in name else "#undef " + name)
    return lines


def apply(macros, lines):
    """macros after lines, as forge reads them."""
    for line in lines:
        if line.startswith("#undef ") or (line.startswith("#answer ") and line.endswith(" 0")):
            del macros[nameOf(line)]
        else:
            macros[nameOf(line)] = line


def main():
    binDirectory = sys.argv[1]
    asked = knownQuestions(binDirectory)
    sections = []  # (what a unit must be, the lines)
    answered = {}  # (language, target, driver, standard name) to clang's answer
    for language in ["c", "c++"]:
        plain = {target: predefined(binDirectory, command("clang", language, target, None), asked) for target in targets}
        shared = {name: line for name, line in plain[targets[0]].items() if all(plain[target].get(name) == line for target in targets)}
        sections.append((language, [shared[name] for name in sorted(shared)]))
        for target in targets:
            answered[(language, target, "clang", None)] = plain[target]
            sections.append((language + " " + target, change(shared, plain[target])))
        for driver in ["clang", "cl"]:
            those = [target for target in targets if driver == "clang" or "windows" in target]
            base = plain
            if driver == "cl":
                base = {target: predefined(binDirectory, command("cl", language, target, None), asked) for target in those}
                for target in those:
                    answered[(language, target, "cl", None)] = base[target]
                    sections.append((language + " " + target + " cl", change(plain[target], base[target])))
            for names in standards[(language, driver)]:
                changes = {}
                for target in those:
                    own = driver == "cl" and names[0] in ownStandards[language]
                    answer = predefined(binDirectory, command(driver, language, target, names[0], own), asked)
                    # One name, one answer, however clang-cl is given it.
                    for name in names if driver == "cl" else []:
                        if name in ownStandards[language] and predefined(binDirectory, command(driver, language, target, name, True), asked) != answer:
                            sys.exit("predefines.py: clang-cl's /std:" + name + " and /clang:-std=" + name + " differ")
                    changes[target] = change(base[target], answer)
                    for name in names:
                        answered[(language, target, driver, name)] = answer
                common = [line for line in changes[those[0]] if all(line in changes[target] for target in those)]
                sections.append((language + " " + driver + " std " + " ".join(names), common))
                for target in those:
                    rest = [line for line in changes[target] if line not in common]
                    if rest:
                        sections.append((language + " " + target + " " + driver + " std " + " ".join(names), rest))

    # What forge does with the file, done here: every section a unit matches, in order.
    for (language, target, driver, standard), answer in answered.items():
        macros = {}
        for what, lines in sections:
            words = what.split()
            split = words.index("std") if "std" in words else len(words)
            qualifiers, names = words[1:split], words[split + 1:]
            wantsTarget = [word for word in qualifiers if "-" in word]
            wantsDriver = [word for word in qualifiers if word in ("clang", "cl")]
            if words[0] == language and wantsTarget in ([], [target]) and wantsDriver in ([], [driver]) and ("std" not in words or standard in names):
                apply(macros, lines)
        if macros != answer:
            sys.exit("predefines.py: the sections do not give back " + " ".join(command(driver, language, target, standard)))

    text = ["// What clang " + answered[("c", targets[0], "clang", None)]["__clang_version__"].split('"')[1].split(" ")[0] + " predefines, from clang itself:",
            "//     " + " ".join(command("clang", "<c or c++>", "<target>", None)[:-1]) + " [-std=<standard>] - < /dev/null",
            "//     " + " ".join(command("cl", "c++", "<target>", None)[:-1]) + " [/std:<standard> or /clang:-std=<standard>] - < /dev/null",
            "// (/TC for C; a standard both spellings take gives the same macros with either)",
            "// with " + microsoft + " for a Windows target. Written by predefines.py, which says how; not",
            "// edited by hand. A section is for the units its heading names: a language, then a target, a",
            "// driver (clang or cl) and after `std` the standards, each only when the section is for some.",
            "// A unit starts with the lines of every section for it, in this order. An `#answer` line is",
            "// what clang says to a question a condition may ask, 0 taking an earlier answer back: what",
            "// the same command without -dM (with -P for clang) makes of the question, as in",
            "//     echo '__has_feature(cxx_rtti)' | clang -E -P -x c++ --target=<target> -",
            "// A question without a line is one clang answers 0 or forge did not ask (predefines.py).",
            "// `keyword(name)` is `__is_identifier(name)` answering 0: the name is a keyword.",
            "// The names, values and answers are clang's output; clang is part of LLVM, which is under the",
            "// Apache License v2.0 with LLVM Exceptions (Apache-2.0 WITH LLVM-exception), https://llvm.org/LICENSE.txt."]
    for what, lines in sections:
        text.append("[" + what + "]")
        text.extend(lines)
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "predefines.txt"), "w", encoding="utf-8", newline="\n") as file:
        file.write("\n".join(text) + "\n")
    print("predefines.txt:", len(sections), "sections,", len(text), "lines, from", len(answered), "answers of clang to", len(asked), "questions each")


main()
