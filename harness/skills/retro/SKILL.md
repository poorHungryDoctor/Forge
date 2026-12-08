---
name: retro
description: >-
  Generate a deterministic retrospective for a git repo by correlating its
  commit history with AI session history across Claude Code, Copilot CLI, and
  VS Code (via the Forge `retro` tool). Use this whenever the user asks to look
  back on a period of work — "give me a retro", "retrospective", "how did last
  week go", "what did we ship this sprint", "recap the work on <branch/feature>",
  "how much effort/cost did X take", "which skills or subagents were used" —
  even if they don't say the word "retrospective". Maps the request to a time
  window, branch, or session, runs the tool, saves the report, and shows it
  inline. Prefer this over hand-rolling a git-log summary: it adds churn
  hotspots, rework/test signals, multi-host token/credit cost, skill prompt
  footprint + active-span cost, and subagent breakdowns that a plain git log
  can't see.
---

# Retrospective (`retro`)

`retro` is a deterministic Forge tool (no LLM) that joins **git history**
with **Claude Code**, **Copilot CLI / Agent Host**, and **VS Code Chat**
session history for a repo and emits a Markdown report: **Highlights /
Watch-outs / Stats**, Commits and Sessions tables, plus **Cost & Subagent
breakdown**, **Skills & workflow cost**, and **Subagents across the window**.
Your job is to map what the user asked for to the right invocation, run it, and
present the result clearly.

## The command

Run the `forge retro` subcommand, from PATH or, in a Forge checkout,
`toolkit/build/forge[.exe]`:

```
forge retro --project "<ABSOLUTE path to the target repo>" [scope flags]
```

For a live background monitor that stays continuously updated as transcripts are
written, run `forge retro --watch --project "<ABSOLUTE path>"`.

For tool-call counts, script targets (`build.sh`, `git status`), and failure
streaks without a full git report, run `forge retro --tools --summary`; it also
lists word pairs agents searched as alternatives (`error|failed`), evidence to
curate, not synonyms. Each `--tools` record's `patterns` holds what the call
searched for (grep/rg/Select-String patterns, search-tool arguments), as
sensitive as command text: `--no-commands` blanks both. For
claims (`verified`/`refuted`/`unverified`), user corrections, failing targets,
and cross-session repeated hypotheses with improvement hints, run
`forge retro --episodes --summary`. For per-session totals across every
project, with no git repository (tokens with cache read and write, tokens by
day and model, typed skill commands, calls and errors per tool), run
`forge retro --sessions [--since 30d]`: one JSON line per session, all history
by default.

**Recommended workflow for semantic cross-session review (prompts, comments, hooks):**
instead of reading raw transcripts, export compact secret-redacted episodes and
combine exact `forge` counts with a fast/cheap model pass over that JSONL:

```
forge retro --tools --summary --since 30d
forge retro --episodes --no-commands --since 30d --evidence-chars 300 > episodes.jsonl
```

Use `--tools --summary` / `forge table` for exact frequencies and streaks, then
have a fast model cluster `episodes.jsonl` semantically across sessions and
propose concrete instruction, code-comment, or hook fixes.

Always pass `--project` as an **absolute** path to the repo the user means
(default: the current working directory's repo). The tool keys session
discovery off the absolute path, so a relative path silently finds no sessions.

## Mapping the request to scope flags

The base unit is a **time window**. Translate the user's phrasing:

| User says | Flags |
|---|---|
| (nothing specific) / "lately" / "recently" | *(none — defaults to the last 7 days)* |
| "last week", "past N days", "since Monday" | `--since YYYY-MM-DD` (compute the date) |
| "in June", "between X and Y" | `--since YYYY-MM-DD --until YYYY-MM-DD` |
| "the `feat/foo` branch", "the foo feature" (a branch exists) | `--branch <name>` |
| "this session" / "that session <id>" | `--session <session-id>` |

Notes:
- `--since`/`--until` accept `YYYY-MM-DD` or full ISO (`2026-06-29T16:00:00`).
  Use today's date to compute relative windows.
- **`--until DATE` is a midnight boundary — make end-inclusive windows
  explicit.** `git` reads `--until 2026-06-30` as *before* 2026-06-30 00:00:00,
  so commits AND sessions dated on the 30th are silently dropped (session
  correlation compares against each session's end timestamp, which is almost
  always partway through a day). When the user names an end **day** they mean
  "through the end of that day" — so pass the **next day** (`--until 2026-07-01`)
  or an end-of-day time (`--until 2026-06-30T23:59:59`). Only use a bare
  same-day `--until` when the user gave an explicit time (e.g. "until 7pm" →
  `--until 2026-06-29T19:00:00`), which is already an exact instant.
- `--branch` scopes both commits and sessions to that branch. It must be a real
  ref; if the branch was already merged/deleted, fall back to a date window that
  covers when that work happened (find it with `git log`).
- `--session` needs a session id. If the user means "right now" and you don't
  know the id, prefer a tight date window instead.
- Threshold tuning is available (`--top N`, `--threshold key=value`) but rarely
  needed — only reach for it if the user asks to widen/narrow a signal.

## Default behavior: save AND show

Run the tool **without** `--stdout` so it writes the report to
`~/.forge/retros/<project>/<stamp>_<unit>.md` and prints that path. Then read
that file and show its contents inline in your reply. This gives the user both a
durable saved copy and an immediate read — which is what they want by default.

(If the user explicitly wants only the inline view and no saved file, add
`--stdout` instead and skip the file read.)

## Presenting the result

Show the report, then add a short, honest interpretation — 2-4 lines, grounded
in the numbers the tool produced:
- Call out the top Watch-out (e.g. a churn hotspot) and what it likely means.
- If the Stats show effort-vs-output, translate it (e.g. tokens/turns per net
  line) so it's legible.
- **Respect the `n/a (no session data)` path.** If a window has commits but no
  correlated sessions, say so plainly and why (the native session file may be
  absent, or fall outside the window) — never imply zero effort. This honesty
  is the point of a deterministic tool; don't paper over it.
- **When the report includes "Session detail" / "Tooling across the window",**
  call out the models/skills/agents/commands actually used — e.g. which skills or
  subagents did the heavy lifting, and whether a slash-command or skill recurs
  across sessions (a candidate to extract or standardise). Only mention what the
  tool reported.
- **When a `reusable_prompt_candidate` signal appears under Stats,** call it out by
  name as a concrete extraction/standardisation candidate (e.g. "skill X showed up
  in N of M sessions this window") — this is the tool's deterministic answer to
  "is there a good opportunity for extracting common prompts/skills." Don't invent
  candidates the tool didn't report.
- **When a `thinking_empty` signal appears under Watch-outs,** read it as a
  *session-store health* warning, not a comment on the work: the sessions in this
  window persisted no assistant reasoning text. It is usually an upstream
  Claude Code regression (thinking blocks written as `""`), and it means
  transcript ingest has only visible narration to mine. Say that plainly; do
  not attribute it to how the session was run.

Don't invent findings the tool didn't report. The value here is that every line
traces to real git/transcript data.

## When the result looks empty or wrong

- **0 commits:** the window/branch may be off, or `--project` isn't a git repo.
  Confirm the repo and widen the window.
- **0 sessions but commits present:** expected when no transcript overlaps the
  window — report it as the `n/a` case above, don't treat it as an error.
