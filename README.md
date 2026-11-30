# Forge

Forge combines a native, deterministic developer-tools CLI with reusable AI
workflow skills for Claude Code and GitHub Copilot. Its VS Code extensions add
native interfaces for process profiling and branch review. The CLI works
offline and does not call an AI; the plugin and skills live in `harness/`.

## Why Forge exists

Good developer workflows generate knowledge (what changed, how much effort it
took, which prompts recur) that normally evaporates. Forge reads and analyses
that history with tools you can read end-to-end and trust — no hidden model
calls, every line of output traceable to real git or transcript data.

**Why not a starred GitHub project?** Use one when it fits — Forge's bar for
building a tool is that no popular equivalent satisfies the constraint set:
runs on Windows, works offline, deterministic and auditable end-to-end, and
keeps session/knowledge data on local disk instead of a SaaS. The commands in
`toolkit/` build into one executable with no runtime dependency beyond the
operating system, except the pinned LLVM
tools that `format`, `similar` and `keys` call and the Windows Performance
Toolkit behind `cpu`.

## What's here

| Area | Capabilities | Details |
| --- | --- | --- |
| Code quality | [Format changed or selected C/C++ files](toolkit/README.md#forge-format), [check comment spelling](toolkit/README.md#forge-spell), [explain conditional claims](toolkit/README.md#forge-claims), [review repeated code introduced on a branch](toolkit/README.md#forge-similar), and [check annotated string arguments against JSON Schema](toolkit/README.md#forge-keys). | Native `forge` CLI |
| Analysis | [Inspect PE/ELF binaries](toolkit/README.md#forge-inspect), [bound floating-point roundoff from LLVM IR](toolkit/README.md#forge-bounds), and [search filenames fuzzily](toolkit/README.md#forge-seek-windows). | Native `forge` CLI |
| Hardware and profiling | Report [CPU, memory, NUMA, and GPU hardware](toolkit/README.md#forge-hardware-windows); [sample CPU profiles](toolkit/README.md#forge-cpu-windows); and [monitor process memory or capture heap activity](toolkit/README.md#forge-memory-windows). | Windows profiling commands; hardware and memory support details in the linked docs |
| AI workflow history | Correlate git history with Claude Code, Copilot CLI/Agent Host, and VS Code Chat sessions; report tokens, available costs, skills, and subagents. | [`forge retro`](toolkit/README.md#forge-retro) / `forge retro --stdout` |
| VS Code extensions | [Live process metrics and saved CPU/memory profile views](vscode/metrics/README.md); [review committed branch changes and compare clone pairs](vscode/branch-review/README.md). | Forge Process Metrics and Forge Branch Review |
| AI workflow skills | [Forge CLI usage](harness/skills/forge-tools/SKILL.md), [retrospectives](harness/skills/retro/SKILL.md), and [create tested extensions](harness/skills/create-extension/SKILL.md). | `forge:forge-tools`, `forge:retro`, `forge:create-extension` |

The [CLI reference](toolkit/README.md) documents every command and its platform
requirements. When commands or user-facing capabilities change, keep this
overview aligned; see the [contributor conventions](CONTRIBUTING.md#conventions).

## Install

### Build the CLI

There are no packaged releases; build from source. In Git Bash (Windows x64) or
Bash on Linux x64:

```bash
git clone https://github.com/poorHungryDoctor/Forge.git
bash Forge/toolkit/fetchLlvm.sh   # the pinned LLVM: a 901 MB download, once per machine
bash Forge/toolkit/build.sh       # builds forge and runs its tests
```

Then put `Forge/toolkit/build` on `PATH`. The [build notes](toolkit/README.md#build)
give the toolchain search order and what the Linux binary needs from glibc.

### VS Code extensions

With Node.js 22, package and install each extension from its folder:

```bash
cd Forge/vscode/branch-review   # or vscode/metrics
npm ci && npm run package
code --install-extension forge-*.vsix
```

### Claude Code harness

Needs [`uv`](https://docs.astral.sh/uv/) (no system Python assumed) and
[Claude Code](https://claude.com/claude-code).

```bash
git clone https://github.com/poorHungryDoctor/Forge.git
bash Forge/harness/bootstrap.sh
```

Links `~/.claude/skills/forge` to the clone's `harness/` (a directory junction
on Windows, a symlink elsewhere) and adds one import line for
[`PHILOSOPHY.md`](harness/PHILOSOPHY.md) to `~/.claude/CLAUDE.md`. Skills load
live as `forge:<skill>`; `git pull` to update, no separate install step.
For Copilot discovery of the same skill files, see [Contributing](CONTRIBUTING.md#add-a-skill).

Machine without a clone: `claude plugin marketplace add poorHungryDoctor/Forge` then
`claude plugin install forge@forge` — but never on a machine that also has
the junction, it produces a second, divergent copy.

## Quickstart

Run a workflow retrospective from the installed CLI:

```bash
forge retro --stdout  # last 7 days across Claude, Copilot CLI, and VS Code
forge retro --watch   # keep ~/.forge/retros/live.json updated in real time
```

## Repo map

- `toolkit/` — native `forge` CLI source, tests, and command reference.
- `vscode/` — Forge Process Metrics and Forge Branch Review extensions and docs.
- `harness/` — the plugin root: `.claude-plugin/plugin.json`, `PHILOSOPHY.md`
  (imported into `~/.claude/CLAUDE.md`), `skills/`, `bootstrap.sh`, and the one
  `uv` project (`pyproject.toml`, `tests/`: CLI-help and similarity-hook tests).
- `.claude-plugin/marketplace.json` — self-hosted marketplace pointing at `./harness`.
- `docs/` — user guides: duplicate-code review.
- `.superpowers/`, `.worktrees/`, `internal/` — local-only (gitignored; not cloned).

## Contributing

See [`CONTRIBUTING.md`](CONTRIBUTING.md) for how to add a skill and the
conventions.
