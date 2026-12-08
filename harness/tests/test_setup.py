"""Exercise setup without building or changing the user's environment."""

import os
import shutil
import subprocess
from pathlib import Path

import pytest


@pytest.fixture
def setup(tmp_path):
    bash = r"C:\Program Files\Git\bin\bash.exe" if os.name == "nt" else shutil.which("bash")
    if not bash or not Path(bash).is_file():
        pytest.skip("Bash unavailable")
    source = Path(__file__).parents[2]
    root = tmp_path / "Forge's checkout"
    home = tmp_path / "fake home"
    home.mkdir()
    (root / "toolkit").mkdir(parents=True)
    shutil.copy2(source / "setup.sh", root / "setup.sh")
    (root / "toolkit/fetchLlvm.sh").write_text("echo 'fetch stub'\n", newline="\n")
    (root / "toolkit/fetchMsvc.sh").write_text("echo 'fetch stub'\n", newline="\n")
    binary = "forge.exe" if os.name == "nt" else "forge"
    (root / "toolkit/build.sh").write_text(
        'cd "$(dirname "$0")"\n'
        f"mkdir -p build\nprintf '#!/usr/bin/env bash\\necho forge fixture\\n' > build/{binary}\n"
        f"chmod +x build/{binary}\n",
        newline="\n",
    )
    (root / "harness").mkdir()
    shutil.copy2(source / "harness/bootstrap.sh", root / "harness/bootstrap.sh")
    (root / "harness/.claude-plugin").mkdir()
    shutil.copy2(source / "harness/.claude-plugin/plugin.json",
                 root / "harness/.claude-plugin/plugin.json")
    skill = root / "harness/skills/fixture"
    skill.mkdir(parents=True)
    (skill / "SKILL.md").write_text("fixture skill\n")
    (home / ".copilot").mkdir()

    def run(*args):
        return subprocess.run(
            [bash, "setup.sh", *args], cwd=root, env={**os.environ, "HOME": home.as_posix()},
            check=False, capture_output=True, text=True, timeout=30,
        )

    return run, root, home


def test_setup_cli_only_leaves_path_and_integrations_alone(setup):
    run, _, home = setup
    result = run("--cli-only", "--no-path")
    assert result.returncode == 0, result.stderr
    assert "verified: forge fixture" in result.stderr
    assert "PATH was not changed" in result.stderr
    assert not (home / ".bashrc").exists()
    assert not (home / ".copilot/skills").exists()


def test_setup_can_link_copilot_twice_from_a_path_with_quotes(setup):
    run, root, home = setup
    for _ in range(2):
        result = run("--cli-only", "--copilot", "--no-path")
        assert result.returncode == 0, result.stderr
        assert (home / ".copilot/skills/fixture").samefile(root / "harness/skills/fixture")


def test_bootstrap_links_forge_and_individual_claude_skills_idempotently(setup):
    _, root, home = setup
    bash = r"C:\Program Files\Git\bin\bash.exe" if os.name == "nt" else shutil.which("bash")
    assert bash
    for _ in range(2):
        result = subprocess.run(
            [bash, "harness/bootstrap.sh"], cwd=root,
            env={**os.environ, "HOME": home.as_posix()},
            check=False, capture_output=True, text=True, timeout=30,
        )
        assert result.returncode == 0, result.stderr
        assert (home / ".claude/skills/forge").samefile(root / "harness")
        assert (home / ".claude/skills/fixture").samefile(root / "harness/skills/fixture")
