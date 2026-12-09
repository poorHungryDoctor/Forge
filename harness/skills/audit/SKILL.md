---
name: audit
description: >-
  Run Forge's deterministic code-analysis suite across changed files, a branch,
  named paths, or a whole repository and return a concise, triaged findings
  report. Use whenever the user asks to "audit this branch", "run Forge
  analysis", "run all checks", "review recent commits", "try out our new tools
  on the repo", "dogfood our tools", "pre-PR review", "check
  clones/headers/layout/ODR/tidy", or verify code quality and performance
  before committing. Runs read-only by default; reports findings before making
  any edits.
---

# Forge Code Audit (`audit`)

Orchestrate Forge's native, deterministic analysis tools and synthesize their
output into one concise, actionable findings report. Every tool runs offline
with no hidden model calls.

## Rules

- **Read-only by default.** Never modify files, run bare `forge format` without
  `--check`, commit, or push during the audit. Report findings first and offer
  concrete fixes.
- **Keep tool output bounded.** Always pass `--text` and `--top <N>` (especially
  for `similar`, `headers`, `buildtime`, and `bloat`) so multi-MB raw JSON never
  floods context.
- **Separate new vs. pre-existing.** Distinguish issues in the scoped diff or
  changed files from pre-existing noise in untouched shared headers or STL files.
- **Skip inapplicable checks cleanly.** Do not fail the audit because a repo is
  not C/C++ or lacks `compile_commands.json`; note skipped checks in the summary.

## Step 1: Locate `forge` and determine scope

Find `forge` on `PATH` (or `toolkit/build/forge.exe` / `toolkit/build/forge`
inside a Forge checkout). Translate the user's request into a scope:

| User asks for | Scope | Flags to pass |
|---|---|---|
| Default / "my changes" / "this diff" | Working tree + untracked | `--changed` |
| "this branch" / "vs `main`" / "PR" | Branch diff from merge-base | `--base <rev>` (for `format`/`spell`, pass the diff's C/C++ file paths with `--changed`) |
| Specific file(s) | Named paths | `<path>...` (use `--changed <path>...` for `format`/`spell` so only modified hunks are checked) |
| "whole repo" / "everything" | All tracked units | `--all` |
| "deep" / "perf" / "compile time" / "binary size" | Standard + Deep tier | Add the Deep-tier checks below |

Check whether `compile_commands.json` exists at the repository root (or working
directory) and whether the scoped files include C/C++ sources
(`.c .h .cc .cpp .hpp .cu`).

## Step 2: Run the Standard Pass (in parallel where independent)

Run independent read-only checks concurrently. Capture exit codes without
aborting on the first non-zero result.

### A. Polyglot checks (any repo)

1. **Dependency cycles:** `forge deps --fail-on-cycle --text`
2. **Blast radius & affected tests (diff/branch scopes):**
   `forge impact --text` (or `forge impact --base <rev> --text`)

### B. C/C++ hygiene checks (when C/C++ files are in scope)

3. **Formatting (read-only):** `forge format --changed --check [<path>...]`
   (or `forge format --all --check`)
4. **Comment spelling:** `forge spell --changed [<path>...]`
   (or `forge spell --all`)

### C. `compile_commands.json` static analysis (when `compile_commands.json` exists)

5. **Clang-tidy:** `forge tidy --only-targets --text <scope>`
   (note: modified headers in the git diff are still reported alongside target units)
6. **Cross-TU ODR & ABI layout drift:** `forge odr <scope> --text`
   (for `--changed` with only 1 unit, prefer `--all` if a shared header changed so
   cross-TU drift is actually visible)
7. **Struct padding & reorder hazards:** `forge layout <scope> --text`
   (respect `partial hazard coverage` notes on shared headers before suggesting reorders)
8. **Special members & default-initialization:** `forge traits <scope> --text`
   (moves that copy or are not `noexcept`, `std::move` calls that copy, fields a
   default-initialization site leaves indeterminate)
9. **Header weight & unused `#include`s (advisory):**
   `forge headers <scope> --top 20 --text`
10. **C++ footguns (`noexcept`, slicing, dangling views, narrowing):**
   `forge traps <scope> --text`
11. **Clone & similarity triage:**
   - `forge similar <scope> --cross-file --no-tests --top 15 --text`
   - `forge similar <scope> --no-tests --top 15 --text`
   Focus on high-bit clones (typically > 150–200 bits) that represent genuine
   duplicated logic rather than small idioms. `--no-tests` leaves out the groups
   that lie entirely in test code, which otherwise fill the first rows; run
   without it when the tests themselves are under review.

## Step 3: Deep Pass (only when requested or relevant)

Run only when the user asks for a deep/performance/binary audit or supplies a
target binary/command:

- **Compile-time hotspots:** `forge buildtime <scope> --top 15 --text`
- **LLVM missed optimizations:** `forge opt <scope> --text` (filter/summarize to
  project files, ignoring system/STL header remarks)
- **Binary size, template bloat & duplicate statics:**
  `forge bloat <binary> --top 15 --text` (or `--diff <before> <after> --text`)
- **Binary loader & DLL/SO resolution:** `forge inspect --resolve <binary>`
- **Unelevated CPU hotspot sampling:**
  `forge cpu --sample-child --text --top 15 -- <cmd...>`

## Step 4: Present the Findings Report

Synthesize all results into a crisp, scannable report — never paste raw walls
of tool logs. Use this structure:

```markdown
## Forge Audit Summary (`<scope>`)

### 1. Must-Fix (Correctness & Hygiene)
- Exact `file:line`, tool name, issue, and concrete fix (ODR drift, unresolved
  deps/cycles, formatting diffs, unknown comment words, new clang-tidy bugs,
  `traps` findings, `traits` indeterminate fields and inconsistent records).
  If none: "None."

### 2. Structure (Clones & Headers)
- High-signal `similar` clones (bits, token count, both locations, suggested helper).
- Actionable `headers` findings (unused direct `#include`s and heavy-header
  blast-radius `via` project headers with wasted unit counts).

### 3. Performance & Layout
- Shrinkable structs from `layout` (bytes/cache lines saved + any reorder hazards).
- `traits` moves that copy (`move-copies`, `move-assign-copies`, `move-call-copies`)
  and `move-not-noexcept` types, with their causes.
- Deep-pass highlights (`buildtime`, `bloat`, `opt`, `inspect`, `cpu`) if run.

### 4. Clean & Skipped Checks
- One-line tally of checks that passed cleanly and any checks skipped (with reason).
```

Conclude with a short numbered list of recommended follow-ups (highest leverage
first) and ask the user which fixes, if any, they want applied.
