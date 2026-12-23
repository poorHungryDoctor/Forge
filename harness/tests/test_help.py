"""Exercise native help, version output and build-time version embedding."""

import errno
import json
import os
import re
import shutil
import subprocess
import uuid
from pathlib import Path

import pytest


@pytest.fixture
def forge():
    path = Path(__file__).parents[2] / "toolkit/build" / ("forge.exe" if os.name == "nt" else "forge")
    if not path.is_file():
        pytest.skip("build Forge first")
    if os.name != "nt":
        path.chmod(path.stat().st_mode | 0o111)
    return str(path)


def terminalOutput(forge, args, environment):
    if os.name == "nt":
        import ctypes
        import msvcrt
        from ctypes import wintypes

        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                           wintypes.DWORD, wintypes.DWORD, wintypes.DWORD,
                                           wintypes.DWORD, wintypes.LPVOID]
        kernel.CreateNamedPipeW.restype = wintypes.HANDLE
        kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                      wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        kernel.CreateFileW.restype = wintypes.HANDLE
        name = r"\\.\pipe\msys-forge-" + uuid.uuid4().hex + "-pty0"
        reader = kernel.CreateNamedPipeW(name, 1, 0, 1, 65536, 65536, 0, None)
        assert reader != wintypes.HANDLE(-1).value, ctypes.get_last_error()
        with os.fdopen(msvcrt.open_osfhandle(reader, os.O_RDONLY | os.O_BINARY), "rb") as source:
            writer = kernel.CreateFileW(name, 0x40000000, 0, None, 3, 0, None)
            assert writer != wintypes.HANDLE(-1).value, ctypes.get_last_error()
            with os.fdopen(msvcrt.open_osfhandle(writer, os.O_WRONLY | os.O_BINARY), "wb") as destination:
                result = subprocess.run([forge, *args], stdout=destination, stderr=subprocess.PIPE,
                                        env=environment, timeout=20)
            output = source.read()
    else:
        import pty

        reader, writer = pty.openpty()
        try:
            result = subprocess.run([forge, *args], stdout=writer, stderr=subprocess.PIPE,
                                    env=environment, timeout=20)
            os.close(writer)
            writer = -1
            output = bytearray()
            while True:
                try:
                    block = os.read(reader, 65536)
                except OSError as error:
                    if error.errno == errno.EIO:
                        break
                    raise
                if not block:
                    break
                output.extend(block)
        finally:
            os.close(reader)
            if writer != -1:
                os.close(writer)
    assert result.returncode == 0, result.stderr
    return bytes(output).replace(b"\r\n", b"\n")


@pytest.mark.parametrize(
    "args",
    [["help"], ["seek", "--help"], ["retro", "--help"], ["locks", "--help"], ["eval", "--help"],
     ["shrink", "--help"], ["shake", "--help"], ["layout", "--help"], ["bloat", "--help"],
     ["buildtime", "--help"], ["odr", "--help"], ["traits", "--help"], ["headers", "--help"], ["traps", "--help"], ["table", "--help"], ["run", "--help"], ["file", "--help"], ["lines", "--help"], ["memory", "--help"]]
    if os.name == "nt"
    else [["help"], ["seek", "--help"], ["retro", "--help"], ["locks", "--help"], ["eval", "--help"],
          ["shrink", "--help"], ["shake", "--help"], ["layout", "--help"], ["bloat", "--help"],
          ["buildtime", "--help"], ["odr", "--help"], ["traits", "--help"], ["headers", "--help"], ["traps", "--help"], ["table", "--help"], ["run", "--help"], ["file", "--help"], ["lines", "--help"]],
)
def test_native_help_colors_only_terminal_handles_and_honors_opt_out(forge, args):
    environment = {**os.environ, "TERM": "xterm-256color"}
    environment.pop("NO_COLOR", None)
    plain = subprocess.run([forge, *args], env=environment, capture_output=True, timeout=20)
    assert plain.returncode == 0, plain.stderr
    assert b"\x1b" not in plain.stdout
    styled = terminalOutput(forge, args, environment)
    assert b"\x1b[1;36m" in styled
    for escape in (b"\x1b[1;36m", b"\x1b[1;32m", b"\x1b[2m", b"\x1b[0m"):
        styled = styled.replace(escape, b"")
    assert styled == plain.stdout
    for override in ({"NO_COLOR": "1"}, {"TERM": "dumb"}):
        assert terminalOutput(forge, args, {**environment, **override}) == plain.stdout


def test_plugin_hook_command_advises_without_blocking(forge):
    """The command harness/hooks/hooks.json wires, run as Claude Code runs it."""
    import json

    hooks = json.loads((Path(__file__).parents[1] / "hooks/hooks.json").read_text())
    (entry,) = hooks["hooks"]["PreToolUse"]
    (hook,) = entry["hooks"]
    assert re.fullmatch(entry["matcher"], "Bash") and not re.fullmatch(entry["matcher"], "BashOutput")
    program, *args = hook["command"].split()
    assert program == "forge"

    def run(payload):
        return subprocess.run([forge, *args], input=json.dumps(payload).encode(), capture_output=True, timeout=20)

    advised = run({"tool_name": "Bash", "tool_input": {"command": "grep -rn x . | head -3"}})
    assert advised.returncode == 0 and advised.stderr == b""
    output = json.loads(advised.stdout)["hookSpecificOutput"]
    assert set(output) == {"hookEventName", "additionalContext"} and output["hookEventName"] == "PreToolUse"
    assert "`grep` -> `forge grep`" in output["additionalContext"]
    quiet = run({"tool_name": "Bash", "tool_input": {"command": "git status"}})
    assert (quiet.returncode, quiet.stdout, quiet.stderr) == (0, b"", b"")
    broken = subprocess.run([forge, *args], input=b"not json", capture_output=True, timeout=20)
    assert broken.returncode == 1 and broken.stdout == b""  # not 2: Claude Code blocks the call on 2


def test_native_version_survives_copy_without_source_or_runtime_git(forge, tmp_path):
    header = Path(forge).parent / "version.h"
    copied = tmp_path / Path(forge).name
    shutil.copy2(forge, copied)
    environment = {**os.environ, "PATH": "", "TERM": "xterm-256color"}
    environment.pop("NO_COLOR", None)
    result = subprocess.run([str(copied), "--version"], cwd=tmp_path, env=environment,
                            capture_output=True, timeout=20)
    assert result.returncode == 0, result.stderr
    assert re.fullmatch(rb"forge (?:v[0-9]+\.[0-9]+\.[0-9]+[A-Za-z0-9.+-]*|[0-9a-f]+(?:-dirty)?)\n",
                        result.stdout)
    if header.is_file():
        version = re.search(r'forgeVersion = "([^"]+)";', header.read_text()).group(1)
        assert result.stdout == f"forge {version}\n".encode()
    assert result.stderr == b""
    assert terminalOutput(str(copied), ["--version"], environment) == result.stdout
    invalid = subprocess.run([str(copied), "--version", "extra"], cwd=tmp_path,
                             env=environment, capture_output=True, timeout=20)
    assert invalid.returncode == 1
    assert invalid.stdout == b""
    assert invalid.stderr == b"forge --version: no arguments expected\n"


@pytest.fixture
def versionBuild(tmp_path):
    bash = shutil.which("bash") if os.name != "nt" else r"C:\Program Files\Git\bin\bash.exe"
    if not bash or not Path(bash).is_file():
        pytest.skip("Bash unavailable")
    root = tmp_path / "source with spaces"
    toolkit = root / "toolkit"
    toolkit.mkdir(parents=True)
    shutil.copy2(Path(__file__).parents[2] / "toolkit/build.sh", toolkit / "build.sh")
    (toolkit / "forge.h").write_text('inline constexpr auto clangFormatVersion = "23.1.1";\n')
    for name in ("english.txt", "words.txt", "synonyms.txt", "cacheRuntime.c", "predefines.txt", "unicode.txt", "standard/head.txt"):
        (toolkit / name).parent.mkdir(exist_ok=True)
        (toolkit / name).write_text("fixture\n")
    (toolkit / "unicode.txt").write_text("fixture\n[names]\n")
    (root / ".gitignore").write_text("build/\n")
    compiler = root / "cache/toolchains/llvm-23.1.1/bin/clang++"
    compiler.parent.mkdir(parents=True)
    compiler.write_text("#!/usr/bin/env bash\n"
                        "if [[ $1 == --version ]]; then echo 'clang version 23.1.1'; exit; fi\n"
                        "printf '%s\\n' \"$@\"\n"
                        "echo 'version fixture: stopping before compilation' >&2\nexit 77\n",
                        newline="\n")
    compiler.chmod(0o755)
    header = compiler.parent.parent / "include/clang-c/Index.h"
    header.parent.mkdir(parents=True)
    header.touch()

    def git(*args):
        result = subprocess.run(["git", "-c", "core.autocrlf=false", "-c", "commit.gpgsign=false",
                                 "-c", "user.name=Forge version test", "-c", "user.email=version@example.invalid",
                                 *args], cwd=root, capture_output=True, text=True, timeout=20)
        assert result.returncode == 0, result.stderr
        return result.stdout.strip()

    git("init", "-b", "main")
    git("add", ".")
    git("commit", "-m", "Initial fixture")

    def build(*args):
        # build.sh takes its platform from bash's OSTYPE, which bash keeps when it inherits one: the
        # Linux plan, whose compiler XDG_CACHE_HOME locates, on every platform.
        environment = {**os.environ, "XDG_CACHE_HOME": (root / "cache").as_posix(), "OSTYPE": "linux-gnu"}
        result = subprocess.run([bash, (toolkit / "build.sh").as_posix(), *(args or ("--seek",))],
                                cwd=root, env=environment, capture_output=True, text=True, timeout=20)
        return result, toolkit / ("build/san/version.h" if "--san" in args else "build/version.h")

    return root, git, build


@pytest.mark.parametrize("state", ["untagged", "tagged", "development", "dirty"])
def test_build_embeds_git_identity(versionBuild, state):
    root, git, build = versionBuild
    if state != "untagged":
        git("tag", "v1.2.3")
    if state == "development":
        (root / "change.txt").write_text("next commit\n")
        git("add", "change.txt")
        git("commit", "-m", "Development fixture")
    elif state == "dirty":
        (root / "toolkit/words.txt").write_text("changed\n")
    expected = git("describe", "--tags", "--match", "v[0-9]*.[0-9]*.[0-9]*", "--always", "--dirty")
    result, header = build()
    assert result.returncode == 77, result.stdout + result.stderr
    assert "version fixture: stopping before compilation" in result.stderr
    assert f'forgeVersion = "{expected}";' in header.read_text()
    if state == "development":
        assert expected.startswith("v1.2.3-1-g")
    elif state == "dirty":
        assert expected == "v1.2.3-dirty"


def test_build_stops_at_unicode_data_without_its_names(versionBuild):
    root, _, build = versionBuild
    (root / "toolkit/unicode.txt").write_text("[ranges]\n")
    result, _ = build()
    assert result.returncode == 1, result.stdout + result.stderr
    assert result.stderr == "build.sh: unicode.txt has no [names] section: unicode.py writes the whole file\n"
    assert not (root / "toolkit/build/embedded.cpp").exists()


def test_sanitized_build_leaves_normal_outputs_alone(versionBuild):
    root, _, build = versionBuild
    _, release_header = build()
    release_version = release_header.read_bytes()
    database = root / "compile_commands.json"
    compile_commands = database.read_bytes()
    (root / "toolkit/words.txt").write_text("make the sanitizer build's version different\n")

    result, header = build("--json", "--san")
    assert result.returncode == 77, result.stdout + result.stderr
    # The mock compiler stops the build at the first compile, which bootstraps the plan's driver
    # (a release build); the sanitizer flags and objects are in the plan that driver would run.
    plan = json.loads((root / "toolkit/build/san/plan.json").read_text())
    compile = next(task for task in plan["tasks"] if task["id"] == "build/san/obj/forge.obj")
    assert "-fsanitize=address,undefined" in compile["run"]
    assert "-fno-sanitize-recover=all" in compile["run"]
    assert compile["outputs"] == ["build/san/obj/forge.obj"]
    assert "-dirty" in header.read_text()
    assert release_header.read_bytes() == release_version
    assert database.read_bytes() == compile_commands


def test_skill_table_names_exactly_the_commands_forge_help_lists(forge):
    """An agent picks a tool from the forge-tools skill's table, so a command the table lacks is,
    to the agent, a command that does not exist: clean, watch, bounds, keys and claims were missing
    for a week, and an agent told its owner Forge had no data-cleaning tool. A row for a command
    forge no longer has would send the agent to an error instead."""
    index = subprocess.run([forge, "help"], capture_output=True, text=True, timeout=20)
    assert index.returncode == 0, index.stderr
    listed = set(re.findall(r"^  ([a-z]+)  +\S", index.stdout, re.MULTILINE))
    assert len(listed) >= 40, index.stdout  # the check must have read the real index
    skill = (Path(__file__).parents[1] / "skills/forge-tools/SKILL.md").read_text(encoding="utf-8")
    table = skill.split("## Select the tool", 1)[1].split("\n## ", 1)[0]
    named = set(re.findall(r"`forge ([a-z]+)\b", table))
    assert listed - named == set(), "forge help lists commands the skill's table does not name"
    unlisted = named - listed
    if os.name != "nt":
        # The table is one file for every platform. Off Windows, forge help leaves out a command
        # that has no usage to print there (forge memory); its row says "(Windows)", so the agent
        # is told. Only such a row may name a command the help does not list.
        unlisted -= {name for row in table.splitlines() if "(Windows)" in row for name in re.findall(r"`forge ([a-z]+)\b", row)}
    assert unlisted == set(), "the skill's table names commands forge help does not list"
