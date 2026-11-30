import importlib.util
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

SCRIPT = Path(__file__).parents[1] / "hooks/similarStop.py"
FORGE_EXE = Path(__file__).parents[2] / "toolkit/build" / ("forge.exe" if os.name == "nt" else "forge")


@pytest.fixture
def hook():
    spec = importlib.util.spec_from_file_location("similarStop", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def runHook(stdin, env=None):
    return subprocess.run([sys.executable, "-I", str(SCRIPT)], input=json.dumps(stdin), capture_output=True,
                          text=True, env=env, timeout=600)


def git(cwd, *args):
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *args], cwd=cwd, check=True,
                   capture_output=True)


def occ(file, first, last):
    return {"file": file, "first": first, "last": last}


def match(bits, here, others):
    return {"bits": bits, "tokens": 9, "here": here, "occurrences": others}


def result(*ranges):
    """ranges: (file, first, last, [matches])"""
    return {"ranges": [{"file": f, "first": a, "last": b, "matches": m} for f, a, b, m in ranges]}


def test_stop_hook_active_is_silent_even_in_a_repository_that_opted_in(tmp_path):
    git(tmp_path, "init")
    (tmp_path / "compile_commands.json").write_text("[]")
    run = runHook({"session_id": "s1", "cwd": str(tmp_path), "stop_hook_active": True})
    assert (run.returncode, run.stdout, run.stderr) == (0, "", "")


def test_stop_hook_active_comes_before_forge_is_looked_for(tmp_path):
    git(tmp_path, "init")
    (tmp_path / "compile_commands.json").write_text("[]")
    env = {**os.environ, "FORGE_SIMILAR_HOOK_FORGE": str(tmp_path / "nowhere")}
    run = runHook({"session_id": "s1", "cwd": str(tmp_path), "stop_hook_active": True}, env)
    assert (run.returncode, run.stdout, run.stderr) == (0, "", "")


def test_not_a_repository_is_silent(tmp_path):
    run = runHook({"session_id": "s1", "cwd": str(tmp_path), "stop_hook_active": False})
    assert (run.returncode, run.stdout, run.stderr) == (0, "", "")


def test_repository_without_a_database_is_silent(tmp_path):
    git(tmp_path, "init")
    run = runHook({"session_id": "s1", "cwd": str(tmp_path), "stop_hook_active": False})
    assert (run.returncode, run.stdout, run.stderr) == (0, "", "")


def test_forge_missing_from_path_is_a_named_error(tmp_path):
    git(tmp_path, "init")
    (tmp_path / "compile_commands.json").write_text("[]")
    gitDir = str(Path(shutil.which("git")).parent)
    env = {**os.environ, "PATH": gitDir}
    env.pop("FORGE_SIMILAR_HOOK_FORGE", None)
    run = runHook({"session_id": "s1", "cwd": str(tmp_path), "stop_hook_active": False}, env)
    assert run.returncode == 1 and run.stdout == ""
    assert "forge not found on PATH" in run.stderr


def test_bad_session_id_is_a_named_error(tmp_path):
    git(tmp_path, "init")
    (tmp_path / "compile_commands.json").write_text("[]")
    run = runHook({"session_id": "../x", "cwd": str(tmp_path), "stop_hook_active": False})
    assert run.returncode == 1 and "session_id" in run.stderr


def test_findForge_prefers_the_test_override_then_path(hook, tmp_path):
    exe = tmp_path / "override.exe"
    exe.write_text("")
    assert hook.findForge({"FORGE_SIMILAR_HOOK_FORGE": str(exe)}, lambda name: "onPath") == str(exe)
    assert hook.findForge({}, lambda name: "onPath") == "onPath"
    with pytest.raises(hook.HookError, match="PATH"):
        hook.findForge({}, lambda name: None)


def test_a_match_whose_other_occurrences_all_lie_in_changed_ranges_is_skipped(hook):
    inside = match(200.0, [occ("a.cpp", 1, 10)], [occ("a.cpp", 20, 30)])
    outside = match(150.0, [occ("a.cpp", 1, 10)], [occ("a.cpp", 20, 30), occ("b.cpp", 5, 15)])
    changed = result(("a.cpp", 1, 40, [inside, outside]))
    chosen = hook.select(changed, set())
    assert [m["bits"] for m in chosen] == [150.0]
    # Only the occurrence outside every changed range counts as existing code.
    assert chosen[0]["others"] == [occ("b.cpp", 5, 15)]


def test_a_changed_range_in_another_file_does_not_hide_existing_code(hook):
    found = match(200.0, [occ("a.cpp", 1, 10)], [occ("b.cpp", 20, 30)])
    chosen = hook.select(result(("a.cpp", 1, 10, [found]), ("c.cpp", 1, 99, [])), set())
    assert len(chosen) == 1


def test_a_match_nested_in_a_stronger_one_is_dropped(hook):
    strong = match(300.0, [occ("a.cpp", 1, 10)], [occ("b.cpp", 100, 150)])
    nested = match(120.0, [occ("a.cpp", 3, 5)], [occ("b.cpp", 110, 120)])
    apart = match(110.0, [occ("a.cpp", 3, 5)], [occ("b.cpp", 200, 210)])
    chosen = hook.select(result(("a.cpp", 1, 10, [strong, nested, apart])), set())
    assert [m["bits"] for m in chosen] == [300.0, 110.0]


def test_the_threshold_is_100_bits(hook):
    low = match(99.9, [occ("a.cpp", 1, 2)], [occ("b.cpp", 1, 2)])
    edge = match(100.0, [occ("a.cpp", 3, 4)], [occ("b.cpp", 10, 20)])
    chosen = hook.select(result(("a.cpp", 1, 9, [low, edge])), set())
    assert [m["bits"] for m in chosen] == [100.0]


def test_the_five_strongest_of_seven_come_best_first(hook):
    matches = [match(100.0 + n, [occ("a.cpp", n, n)], [occ("b.cpp", 10 * n, 10 * n + 5)]) for n in (3, 1, 7, 5, 2, 6, 4)]
    chosen = hook.select(result(("a.cpp", 1, 9, matches)), set())
    assert [m["bits"] for m in chosen] == [107.0, 106.0, 105.0, 104.0, 103.0]


def test_the_same_match_under_two_ranges_is_one(hook):
    found = match(150.0, [occ("a.cpp", 1, 20)], [occ("b.cpp", 5, 15)])
    chosen = hook.select(result(("a.cpp", 1, 5, [found]), ("a.cpp", 10, 12, [found])), set())
    assert len(chosen) == 1


def test_reported_keys_hide_a_match_and_a_new_one_shows(hook):
    old = match(150.0, [occ("a.cpp", 1, 20)], [occ("b.cpp", 5, 15)])
    new = match(120.0, [occ("a.cpp", 30, 40)], [occ("b.cpp", 50, 60)])
    first = hook.select(result(("a.cpp", 1, 99, [old])), set())
    keys = {m["key"] for m in first}
    assert len(first) == 1
    assert hook.select(result(("a.cpp", 1, 99, [old])), keys) == []
    second = hook.select(result(("a.cpp", 1, 99, [old, new])), keys)
    assert [m["bits"] for m in second] == [120.0]


def test_a_reported_match_does_not_use_up_a_place_in_the_five(hook):
    matches = [match(100.0 + n, [occ("a.cpp", n, n)], [occ("b.cpp", 10 * n, 10 * n + 5)]) for n in range(1, 8)]
    everything = hook.select(result(("a.cpp", 1, 9, matches)), set())
    reported = {everything[0]["key"]}
    chosen = hook.select(result(("a.cpp", 1, 9, matches)), reported)
    assert [m["bits"] for m in chosen] == [106.0, 105.0, 104.0, 103.0, 102.0]


def test_a_report_marks_every_match_worth_reporting_as_seen(hook):
    # Seven matches of 100 bits or more: the first report shows five and marks all seven seen, so the
    # next turn does not show the other two, which this turn's changes did not cause.
    matches = [match(100.0 + n, [occ("a.cpp", n, n)], [occ("b.cpp", 10 * n, 10 * n + 5)]) for n in range(1, 8)]
    shown, seen = hook.nextReport(result(("a.cpp", 1, 9, matches)), set())
    assert len(shown) == 5 and len(seen) == 7
    again, _ = hook.nextReport(result(("a.cpp", 1, 9, matches)), seen)
    assert again == []
    # A weaker match is not worth reporting and is not marked seen.
    weak = [match(99.0, [occ("a.cpp", 9, 9)], [occ("c.cpp", 1, 5)])]
    _, seen = hook.nextReport(result(("a.cpp", 1, 9, matches + weak)), set())
    assert len(seen) == 7


def test_format_names_every_place_and_the_bits_to_one_decimal(hook):
    found = match(166.04, [occ("toolkit/similar.cpp", 1438, 1447), occ("toolkit/similar.cpp", 1500, 1510)],
                  [occ("toolkit/forge.cpp", 1438, 1447), occ("toolkit/tests.cpp", 9, 12)])
    text = hook.reasonText(hook.select(result(("toolkit/similar.cpp", 1, 2000, [found])), set()))
    lines = text.split("\n")
    assert lines[0].startswith("forge similar: code changed since HEAD resembles code that already exists.")
    assert lines[1] == ("- toolkit/similar.cpp:1438-1447, toolkit/similar.cpp:1500-1510 ~ "
                        "toolkit/forge.cpp:1438-1447, toolkit/tests.cpp:9-12 (166.0 bits)")
    assert len(lines) == 2


SMALL_A = """#include <string>
#include <vector>
int scoreWords(const std::vector<std::string>& words, int bonus)
{
    int total = 0;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const std::string& w = words[i];
        if (w.size() > 3 && w[0] == 'a')
            total += static_cast<int>(w.size()) * bonus + 7;
        else if (w.empty())
            total -= bonus / 2;
        else
            total += static_cast<int>(w.size() % 5) * 3;
        for (char c : w)
            if (c == 'z')
                total ^= 0x55;
    }
    return total * 31 + static_cast<int>(words.size());
}
"""


@pytest.mark.skipif(not FORGE_EXE.exists(), reason=f"{FORGE_EXE} is not built")
def test_end_to_end_a_renamed_copy_of_committed_code_blocks_once(tmp_path):
    git(tmp_path, "init")
    (tmp_path / "a.cpp").write_text(SMALL_A)
    renamed = SMALL_A.replace("scoreWords", "rankNames").replace("words", "names").replace("total", "sum")
    (tmp_path / "b.cpp").write_text(renamed)
    flags = (["clang-cl.exe", "/nologo", "/clang:-std=c++23", "/O2", "/MT", "/EHsc", "/Z7", "/c"]
             if os.name == "nt" else ["clang++", "-std=c++23", "-O2", "-c"])
    database = [{"directory": str(tmp_path), "file": f, "arguments": [*flags, f]} for f in ("a.cpp", "b.cpp")]
    (tmp_path / "compile_commands.json").write_text(json.dumps(database))
    git(tmp_path, "add", "a.cpp")
    git(tmp_path, "commit", "-m", "a")
    env = {**os.environ, "FORGE_SIMILAR_HOOK_FORGE": str(FORGE_EXE)}
    stdin = {"session_id": "e2e-1", "cwd": str(tmp_path), "stop_hook_active": False}
    first = runHook(stdin, env)
    assert first.returncode == 0, first.stderr
    reason = json.loads(first.stdout)
    assert reason["decision"] == "block"
    assert "b.cpp:" in reason["reason"] and "a.cpp:" in reason["reason"].split("~")[1]
    second = runHook(stdin, env)
    assert (second.returncode, second.stdout) == (0, "")


def test_content_hashed_keys_survive_line_shifts_above_the_match(hook, tmp_path):
    (tmp_path / "a.cpp").write_text("int f() {\n    return 42;\n}\n")
    (tmp_path / "b.cpp").write_text("int g() {\n    return 42;\n}\n")
    first = result(("b.cpp", 1, 3, [match(150.0, [occ("b.cpp", 1, 3)], [occ("a.cpp", 1, 3)])]))
    shown, seen = hook.nextReport(first, set(), root=tmp_path)
    assert len(shown) == 1
    # Insert 5 comment lines above g() in b.cpp: line numbers shift from 1-3 to 6-8,
    # but the content key stays identical so the hook does not re-report.
    (tmp_path / "b.cpp").write_text("// 1\n// 2\n// 3\n// 4\n// 5\nint g() {\n    return 42;\n}\n")
    shifted = result(("b.cpp", 6, 8, [match(150.0, [occ("b.cpp", 6, 8)], [occ("a.cpp", 1, 3)])]))
    again, _ = hook.nextReport(shifted, seen, root=tmp_path)
    assert again == []


def test_overlapping_superset_submatches_do_not_flood_the_top_five(hook):
    # Longer clone has 2 occurrences (300 bits); shorter sub-matches overlap `here` and match 1 extra
    # incidental site (so strict `within` fails, but majority-overlap subsumes them).
    strong = match(300.0, [occ("a.cpp", 10, 20)], [occ("b.cpp", 100, 110)])
    sub1 = match(250.0, [occ("a.cpp", 11, 19)], [occ("b.cpp", 101, 109), occ("c.cpp", 5, 9)])
    distinct = match(180.0, [occ("a.cpp", 40, 50)], [occ("d.cpp", 1, 10)])
    chosen = hook.select(result(("a.cpp", 1, 60, [strong, sub1, distinct])), set())
    assert [m["bits"] for m in chosen] == [300.0, 180.0]


def test_test_vs_test_matches_are_skipped_while_prod_matches_stay(hook):
    t2t = match(200.0, [occ("toolkit/tests.cpp", 10, 20)], [occ("toolkit/tests.cpp", 50, 60)])
    p2p = match(150.0, [occ("toolkit/plan.cpp", 10, 20)], [occ("toolkit/deps.cpp", 50, 60)])
    chosen = hook.select(result(("toolkit/tests.cpp", 10, 20, [t2t]), ("toolkit/plan.cpp", 10, 20, [p2p])), set())
    assert [m["bits"] for m in chosen] == [150.0]


@pytest.mark.skipif(not FORGE_EXE.exists(), reason=f"{FORGE_EXE} is not built")
def test_broken_compile_exits_nonzero_instead_of_silent_clean(tmp_path):
    git(tmp_path, "init")
    (tmp_path / "a.cpp").write_text("int ok() { return 1; }\n")
    (tmp_path / "bad.cpp").write_text("int broken( { return 0; }\n")
    flags = (["clang-cl.exe", "/nologo", "/clang:-std=c++23", "/O2", "/MT", "/EHsc", "/Z7", "/c"]
             if os.name == "nt" else ["clang++", "-std=c++23", "-O2", "-c"])
    database = [{"directory": str(tmp_path), "file": f, "arguments": [*flags, f]} for f in ("a.cpp", "bad.cpp")]
    (tmp_path / "compile_commands.json").write_text(json.dumps(database))
    git(tmp_path, "add", "a.cpp")
    git(tmp_path, "commit", "-m", "a")
    env = {**os.environ, "FORGE_SIMILAR_HOOK_FORGE": str(FORGE_EXE)}
    run = runHook({"session_id": "e2e-broken", "cwd": str(tmp_path), "stop_hook_active": False}, env)
    assert run.returncode == 1
    assert "bad.cpp" in run.stderr
