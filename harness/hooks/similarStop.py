"""Stop hook: tell the agent when the code it changed resembles code that already exists.

Runs `forge similar --changed` (docs/similar.md) at the end of a turn and, when a match is worth acting
on, answers `{"decision": "block", "reason": ...}` so Claude Code keeps the agent working with the reason
as its next instruction. It runs at the end of a turn, not after every edit, because a unit costs seconds to compile and a half-made edit often does not compile.

Silent (exit 0, no output) when: the agent is already continuing because of a stop hook; the directory is not
in a git repository; the repository has no compile_commands.json at its root (it has not opted in); or nothing
new is worth reporting. A missing forge, or a forge that printed no JSON, is exit 1: Claude Code shows that to
the user and does not block.

The hook's timeout is 300 s (hooks.json). An empty cache took 48.6 s on this repository on 2026-10-21; a cold
first run in a larger repository takes longer, and later runs recompile only the units an edit touched.

Test-only: FORGE_SIMILAR_HOOK_FORGE names the forge executable to use instead of looking for one.
"""

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

# Matches below this are left out. Chosen 2026-10-21 by hand-labelling about 55 matches from replaying the
# hook on two commits of agent-written code in this repository: below 50 bits they were idioms
# (`if (!x.empty())`, error printing), 70-100 mixed, and at 100 and above the 30 checked were real repetition
# (a git call with its error handling, a third hand-written JSON writer, test repository setup). One replay of
# agent-written code: a knob to re-measure after real use, not a correctness constraint.
MIN_BITS = 100.0

# What one message can carry for a reader to act on [reasoned, not measured].
MAX_MATCHES = 5

HEADER = ("forge similar: code changed since HEAD resembles code that already exists. Reuse or fold the "
          "existing code where it does the same job; where the resemblance is only an idiom, carry on. "
          "Say which you did.")

_TEST_FILE_RE = re.compile(
    r"(?:^|/)(?:tests?/|[^/]*_(?:test|spec)\.[^/]+|[^/]*\.(?:test|spec)\.[^/]+|tests?\.[^/]+)$",
    re.IGNORECASE,
)


class HookError(Exception):
    """A failure to show the user (exit 1); it does not block the agent."""


def placeText(occurrence):
    return f"{occurrence['file']}:{occurrence['first']}-{occurrence['last']}"


def isTestFile(path):
    return bool(_TEST_FILE_RE.search(path.replace("\\", "/")))


def overlaps(occurrence, ranges):
    return any(r["file"] == occurrence["file"] and occurrence["first"] <= r["last"] and r["first"] <= occurrence["last"]
               for r in ranges)


def within(inner, outer):
    return inner["file"] == outer["file"] and outer["first"] <= inner["first"] and inner["last"] <= outer["last"]


def _occurrenceContentKey(occurrence, root, fileCache):
    """Stable content fingerprint of an occurrence so line shifts above it do not re-trigger reports.
    Falls back to file:first-last when root is unavailable or the file cannot be read."""
    if root is None:
        return placeText(occurrence)
    rel = occurrence["file"]
    lines = fileCache.get(rel)
    if lines is None:
        path = Path(root) / rel
        if not path.is_file():
            fileCache[rel] = []
            return placeText(occurrence)
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            fileCache[rel] = []
            return placeText(occurrence)
        fileCache[rel] = lines
    if not lines:
        return placeText(occurrence)
    start = max(0, occurrence["first"] - 1)
    end = min(len(lines), occurrence["last"])
    snippet = "\n".join(line.strip() for line in lines[start:end] if line.strip())
    if not snippet:
        return placeText(occurrence)
    digest = hashlib.sha256(snippet.encode("utf-8")).hexdigest()[:16]
    return f"{rel}#{digest}"


def select(result, reported, limit=MAX_MATCHES, root=None):
    """The matches to report from forge's query JSON, best first, each as
    {"bits", "here", "others", "key"}. others holds only occurrences outside every queried range (existing
    code). reported is the set of keys already reported in this session; limit caps the list, None for all.
    When root is provided, keys hash the normalized source lines at each occurrence so line-number shifts
    do not re-report already-seen matches."""
    ranges = result["ranges"]
    fileCache = {}
    byKey = {}
    for queried in ranges:
        for found in queried["matches"]:
            others = [o for o in found["occurrences"] if not overlaps(o, ranges)]
            if not others:
                continue
            # Test-vs-test arrange/assert boilerplate causes repeated false blocks.
            if all(isTestFile(h["file"]) for h in found["here"]) and all(isTestFile(o["file"]) for o in others):
                continue
            hereKeys = sorted({_occurrenceContentKey(h, root, fileCache) for h in found["here"]})
            otherKeys = sorted({_occurrenceContentKey(o, root, fileCache) for o in others})
            key = " , ".join(hereKeys) + " ~ " + " , ".join(otherKeys)
            if key not in byKey or byKey[key]["bits"] < found["bits"]:
                byKey[key] = {"bits": found["bits"], "here": found["here"], "others": others, "key": key}
    kept = []
    for candidate in sorted(byKey.values(), key=lambda m: -m["bits"]):
        # Drop weaker matches whose existing code is inside a stronger one's, OR whose `here` overlaps a
        # stronger match's `here` with at least half its `others` overlapping that match's `others`
        # (prevents shorter superset sub-matches of the same clone from flooding the top 5).
        subsumed = False
        for stronger in kept:
            if all(any(within(o, big) for big in stronger["others"]) for o in candidate["others"]):
                subsumed = True
                break
            if any(overlaps(h, stronger["here"]) for h in candidate["here"]):
                overlapOthers = sum(1 for o in candidate["others"] if overlaps(o, stronger["others"]))
                if overlapOthers * 2 >= len(candidate["others"]):
                    subsumed = True
                    break
        if subsumed:
            continue
        kept.append(candidate)
    # Reported matches go before the cut so they do not use up the places.
    return [m for m in kept if m["bits"] >= MIN_BITS and m["key"] not in reported][:limit]


def nextReport(result, reported, root=None):
    """(the matches to show now, the keys seen after showing them). Every match worth reporting is marked
    seen, not only the ones shown: --changed covers everything since HEAD, so marking only the shown five let
    later turns work through the backlog five at a time, matches the latest changes did not cause (measured on
    this repository, 2026-10-21)."""
    worth = select(result, reported, limit=None, root=root)
    return worth[:MAX_MATCHES], reported | {m["key"] for m in worth}


def reasonText(matches):
    lines = [HEADER]
    for found in matches:
        lines.append(f"- {', '.join(map(placeText, found['here']))} ~ {', '.join(map(placeText, found['others']))} "
                     f"({found['bits']:.1f} bits)")
    return "\n".join(lines)


def findForge(env, which):
    """The forge executable: the test override FORGE_SIMILAR_HOOK_FORGE in env, else forge on PATH
    (which: shutil.which or a stand-in). Raises HookError when neither names one."""
    override = env.get("FORGE_SIMILAR_HOOK_FORGE")
    if override:
        return override
    onPath = which("forge")
    if onPath:
        return onPath
    raise HookError("forge not found on PATH; build it (toolkit/README.md) and add toolkit/build to PATH")


def sessionFile(root, sessionId):
    if not isinstance(sessionId, str) or not re.fullmatch(r"[A-Za-z0-9-]+", sessionId):
        raise HookError(f"session_id {sessionId!r} has characters other than A-Z a-z 0-9 and -")
    return Path(root) / "build/similar" / f"hookReported-{sessionId}.json"


def repositoryRoot(cwd):
    try:
        run = subprocess.run(["git", "rev-parse", "--show-toplevel"], cwd=cwd, capture_output=True, text=True)
    except OSError:
        return None
    return run.stdout.strip() if run.returncode == 0 and run.stdout.strip() else None


def main(stdin, env):
    event = json.loads(stdin.read())
    if event.get("stop_hook_active"):
        return 0, ""
    root = repositoryRoot(event.get("cwd") or ".")
    if root is None or not (Path(root) / "compile_commands.json").is_file():
        return 0, ""
    reportedPath = sessionFile(root, event.get("session_id"))
    forge = findForge(env, shutil.which)
    run = subprocess.run([forge, "similar", "--changed"], cwd=root, capture_output=True, text=True)
    try:
        result = json.loads(run.stdout)
    except ValueError:
        raise HookError(run.stderr.strip() or f"forge similar printed no JSON (exit {run.returncode})")
    reported = set(json.loads(reportedPath.read_text(encoding="utf-8"))) if reportedPath.is_file() else set()
    matches, seen = nextReport(result, reported, root=root)
    if not matches:
        # Silence must never read as "checked and fine" when a unit failed to compile (exit 2).
        if run.returncode != 0:
            raise HookError(run.stderr.strip() or f"forge similar exited with code {run.returncode}")
        return 0, ""
    reportedPath.parent.mkdir(parents=True, exist_ok=True)
    reportedPath.write_text(json.dumps(sorted(seen)), encoding="utf-8")
    return 0, json.dumps({"decision": "block", "reason": reasonText(matches)})


if __name__ == "__main__":
    try:
        code, output = main(sys.stdin, os.environ)
    except (HookError, ValueError, OSError) as error:
        print(f"similarStop: {error}", file=sys.stderr)
        sys.exit(1)
    if output:
        print(output)
    sys.exit(code)
