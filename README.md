# Forge

**Find copied C and C++ code in any repository, without building it.**

```
cd your-repository
forge similar --source --all --text
```

![forge similar --source on micropython: the same timer and network code in two ports](docs/similarSource.svg)

`forge similar --source` reads every C and C++ file, headers too, with its own
preprocessor and parser, and lists the code that was copied, best first:
identical, renamed (only the names differ) or edited (statements added, removed
or changed), with the copy to keep marked. It needs no compile database; with
one, each file is read with its own flags. On micropython it finds
`ports/renesas-ra` and `ports/stm32` holding the same timer, storage and thread
code; on libgit2, `commit_graph.c` and `midx.c` as one reader written twice. Of
240 copies labelled by reading the code of 22 revisions of three projects (Forge
33, Ipopt 103, nektar++ 5.0.3 104), on which its rules were tuned, one finding
holds at least half of both the copy and its original for 158 (jscpd 168), and
for 140 also lies mostly inside them (jscpd 102). Every tool under three rules,
examples, how to read the output and what it costs:
[docs/similar.md](docs/similar.md#how-well-it-finds-copies-and-what-it-costs).
Download it for Windows x64 or Linux x64, or build it from source: [Getting started](#getting-started).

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
tools that `format`, `similar`, `tidy`, `opt`, `layout`, `buildtime`, `odr`, `traits`, `keys`, and `run` call and the Windows Performance
Toolkit behind `cpu`.

## What's here

| Area | Capabilities | Details |
| --- | --- | --- |
| Code quality | [Format changed or selected C/C++ files](toolkit/README.md#forge-format), [check comment spelling](toolkit/README.md#forge-spell), [explain conditional claims](toolkit/README.md#forge-claims), [find copied C/C++ code with nothing built](docs/similar.md), [review repeated code introduced on a branch](toolkit/README.md#forge-similar), [run clang-tidy checks](toolkit/README.md#forge-tidy), [check annotated string arguments against JSON Schema](toolkit/README.md#forge-keys), [search and safely replace text across files](toolkit/README.md#search-and-replace---replace), [minimize failing inputs](toolkit/README.md#forge-shrink), and [detect hidden nondeterminism](toolkit/README.md#forge-shake). | Native `forge` CLI |
| Analysis | [Inspect PE/ELF binaries, loader search paths, and `PATH` shadowing](toolkit/README.md#forge-inspect), [identify files by their bytes: binary format, text encoding, BOM, and line endings](toolkit/README.md#forge-file), [slice, count and diff lines in files and stdin](toolkit/README.md#forge-lines), [analyze PE+PDB / ELF binary size, template bloat, duplicate statics, and diffs](toolkit/README.md#forge-bloat), [profile C/C++ compile times and template/header costs](toolkit/README.md#forge-buildtime), [detect cross-TU ODR and ABI layout drift](toolkit/README.md#forge-odr), [find C++ moves that copy or are not noexcept and fields left indeterminate](toolkit/README.md#forge-traits), [audit header weight, blast radius, and unused `#include`s](toolkit/README.md#forge-headers), [analyze DAGs and what-if bottlenecks, and run them with locks, timeouts and content-hash skips](toolkit/README.md#forge-plan), [report LLVM optimization remarks](toolkit/README.md#forge-opt), [analyze C/C++ struct padding and safe field reordering](toolkit/README.md#forge-layout), [bound floating-point roundoff from LLVM IR](toolkit/README.md#forge-bounds), [search filenames fuzzily](toolkit/README.md#forge-seek-windows), [clean](toolkit/README.md#forge-clean) or [split and pack](toolkit/README.md#forge-pack) AI training data, [query and aggregate JSONL/CSV/TSV streams](toolkit/README.md#forge-table), and [gate paired eval runs](toolkit/README.md#forge-eval). | Native `forge` CLI |
| Scripts | [Run single-file C/C++23 scripts and inline snippets](toolkit/README.md#forge-run) from a content-addressed cache of compiled binaries, with `#!` support; `.py` through `uv run`. | Native `forge` CLI |
| Hardware and profiling | Report [CPU, memory, NUMA, and GPU hardware](toolkit/README.md#forge-hardware-windows); [inspect or safely clear file/directory locks](toolkit/README.md#forge-locks); [sample CPU profiles](toolkit/README.md#forge-cpu); [simulate a run's caches: misses per access site, reuse distances and false sharing](toolkit/README.md#forge-cache); [monitor process memory or capture heap activity](toolkit/README.md#forge-memory-windows); [monitor long HPC/training runs](toolkit/README.md#forge-watch); and [benchmark A/B commands](toolkit/README.md#forge-bench). | Windows profiling commands; `locks`, `cpu --sample-child`, `cache`, `watch`, and `bench` are cross-platform |
| AI workflow history | Correlate git history with Claude Code, Copilot CLI/Agent Host, and VS Code Chat sessions; report tokens, available costs, skills, and subagents; `--tools` emits tool-call records with resolved script/subcommand targets, failure streaks and search patterns; `--episodes` extracts claims, failures, user corrections, and cross-session repeated hypotheses; `--sessions` emits one record per session of every project, no git needed (tokens with cache writes, tokens by day and model, typed skill commands, calls and errors per tool). | [`forge retro`](toolkit/README.md#forge-retro) / `forge retro --stdout` / `forge retro --tools --summary` / `forge retro --episodes --summary` / `forge retro --sessions` |
| VS Code extensions | [Live process metrics and saved CPU/memory profile views](vscode/metrics/README.md); [review committed branch changes and compare clone pairs](vscode/branch-review/README.md). | Forge Process Metrics and Forge Branch Review |
| AI workflow skills | [Forge CLI usage](harness/skills/forge-tools/SKILL.md), [code & diff audit](harness/skills/audit/SKILL.md), [retrospectives](harness/skills/retro/SKILL.md), [create tested extensions](harness/skills/create-extension/SKILL.md), and [narrated tutorial videos](harness/skills/tutorial-video/SKILL.md). | `forge:forge-tools`, `forge:audit`, `forge:retro`, `forge:create-extension`, `forge:tutorial-video` |

The [CLI reference](toolkit/README.md) documents every command and its platform
requirements. When commands or user-facing capabilities change, keep this
overview aligned; see the [contributor conventions](CONTRIBUTING.md#conventions).

## Getting started

### Download

Each [release](https://github.com/poorHungryDoctor/Forge/releases/latest) has one
package per system, both x64, the two [VS Code extensions](#vs-code-extensions), and
`SHA256SUMS`, which has each file's SHA-256; `<version>` is the release's tag:

| System | Package |
| --- | --- |
| Windows x64 | `forge-<version>-windows-x64.zip` |
| Linux x64 | `forge-<version>-linux-x64.tar.xz` |
| VS Code 1.90 or newer | `forge-metrics.vsix` (Forge Process Metrics), `forge-branch-review.vsix` (Forge Branch Review) |

Check the package against `SHA256SUMS`, unpack it anywhere, and put the folder it
made, named like the package, on `PATH`. On Linux, in the folder the package and
`SHA256SUMS` were downloaded to, with no other forge package there:

```bash
sha256sum --check --ignore-missing SHA256SUMS
package=$(ls forge-*-linux-x64.tar.xz)
tar -xJf "$package"
echo "export PATH=\"$PWD/${package%.tar.xz}:\$PATH\"" >> ~/.bashrc && source ~/.bashrc
```

On Windows, in PowerShell in that folder, the hash printed must equal the
package's line in `SHA256SUMS`:

```powershell
$package = (Get-Item forge-*-windows-x64.zip).Name
(Get-FileHash $package -Algorithm SHA256).Hash.ToLower()
Expand-Archive $package -DestinationPath .
```

Then add the folder it made to the user `PATH` in Settings (not with `setx`,
which truncates `PATH` at 1,024 characters) and open a new terminal. In a
repository:

```
cd your-repository
forge similar --source --all --text
```

The package holds `forge` (`forge.exe` on Windows), `LICENSE`, `THIRD-PARTY-NOTICES`
(the notices of the code from others that it carries) and a short README; the
Windows one also holds the headers the pinned clang ships (`lib/clang/23`: clang's,
compiler-rt's and openmp's, with each one's licence), read when no pinned LLVM is in
the toolchain cache.

The C and C++ standard headers come from the machine. On Windows that needs Visual
Studio or its Build Tools with the C++ workload, or the MSVC and Windows SDK headers
that `bash toolkit/fetchMsvc.sh` fetches from a clone of this repository; without
them forge says so on stderr, with how many units were read without them. On Linux
it asks the gcc and g++ on `PATH`, and the package needs glibc 2.38 or newer.

The commands that run the pinned LLVM (`format`, `tidy`, `similar`
without `--source` and the others named [above](#why-forge-exists)) need a build
from source.

### Build from source

#### Prerequisites

- **Windows x64:** [Git for Windows](https://git-scm.com/download/win) (for Git Bash).
  The build compiles with the pinned clang-cl and links with its lld-link; it needs
  Microsoft's C/C++ runtime and Windows SDK headers and libraries, from either Visual
  Studio 2022 or its Build Tools with the **Desktop development with C++** workload, or,
  on a machine with neither, `toolkit/fetchMsvc.sh`. That script asks first, then puts
  MSVC 14.44.35207 and Windows SDK 10.0.26100.0 in
  `%LOCALAPPDATA%\toolchains\msvc-14.44.35207` (a 277 MB download; 733 MB kept, measured
  on Windows 11, 2026-12-05), where `build.sh` and `forge` find them. The files are under
  the Visual Studio licence terms.
- **Linux x64:** Bash, `curl`, `tar` with xz support, and a C++ standard library with
  C++23 support; CI builds on Ubuntu 24.04.
- Free disk for the pinned LLVM, fetched once per machine: 1.6 GB on Windows (a 901 MB
  download; 643 MB kept) and 3.2 GB on Linux (a 2.0 GB download; 1.1 GB kept).

#### Quick setup

In Git Bash on Windows, or Bash on Linux:

```bash
git clone https://github.com/poorHungryDoctor/Forge.git   # or: gh repo fork poorHungryDoctor/Forge --clone
cd Forge
bash setup.sh
```

`setup.sh` fetches the pinned LLVM, builds and tests `forge`, adds
`toolkit/build` to your `PATH` (including Windows User `PATH` and `~/.bashrc`),
and configures any detected integrations (Claude Code harness, Copilot skills
under `~/.copilot/skills/`, and VS Code extensions). Pass `--cli-only` to skip
auto-detected integrations, `--claude`, `--copilot`, or `--vscode` to require
one, and `--no-path` to leave your PATH settings alone. Open a new terminal
(or `source ~/.bashrc`) and verify with `forge --version`. To use Windows capture
from Forge Process Metrics, set `forgeMetrics.forgePath` in VS Code to the
absolute path to `toolkit\build\forge.exe`.

To update later: `git pull && bash setup.sh`.

#### Manual component setup

<details>
<summary>Individual build and integration steps (if you prefer not to run setup.sh)</summary>

##### Build the CLI

```bash
bash toolkit/fetchLlvm.sh   # the pinned LLVM 23.1.1, once per machine
bash toolkit/fetchMsvc.sh   # Windows without Visual Studio: asks, then fetches the MSVC and SDK files
bash toolkit/build.sh       # builds forge and runs its tests
echo "export PATH=\"$PWD/toolkit/build:\$PATH\"" >> ~/.bashrc && source ~/.bashrc
forge --version             # forge <commit>: the checkout it was built from
```

For PowerShell, cmd, or the VS Code extensions on Windows, add
`...\Forge\toolkit\build` to the user `PATH` in Settings (not with `setx`, which
truncates `PATH` at 1,024 characters). The [build notes](toolkit/README.md#build)
give the toolchain search order and what the Linux binary needs from glibc.

To debug Forge itself, use [a separate sanitizer build](toolkit/README.md#sanitizer-builds):
`bash toolkit/build.sh --san`.

##### VS Code extensions

From a [release](#download): download `forge-metrics.vsix` or `forge-branch-review.vsix`,
check it against `SHA256SUMS` as above, and install it:

```bash
code --install-extension forge-metrics.vsix   # or forge-branch-review.vsix
```

Or, with Node.js 22, package and install each extension from its folder in the clone:

```bash
cd vscode/branch-review   # or vscode/metrics
npm ci && npm run package
code --install-extension forge-*.vsix
```

##### Claude Code harness

Needs [`uv`](https://docs.astral.sh/uv/) (no system Python assumed) and
[Claude Code](https://claude.com/claude-code). From the clone:

```bash
bash harness/bootstrap.sh
```

Links `~/.claude/skills/forge` to the clone's `harness/` (a directory junction
on Windows, a symlink elsewhere) and adds one import line for
[`PHILOSOPHY.md`](harness/PHILOSOPHY.md) to `~/.claude/CLAUDE.md`. Skills load
live as `forge:<skill>`; `git pull` to update, no separate install step.
For Copilot discovery of the same skill files, see [Contributing](CONTRIBUTING.md#add-a-skill).

Machine without a clone: `claude plugin marketplace add poorHungryDoctor/Forge` then
`claude plugin install forge@forge` — but never on a machine that also has
the junction, it produces a second, divergent copy.

</details>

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
  `uv` project (`pyproject.toml`, `tests/`: setup and CLI-help tests).
- `.claude-plugin/marketplace.json` — self-hosted marketplace pointing at `./harness`.
- `docs/` — user guides: duplicate-code review.
- `.superpowers/`, `.worktrees/`, `internal/` — local-only (gitignored; not cloned).

## Contributing

Fork Forge and open a pull request against `main` from a branch in your fork.
See [`CONTRIBUTING.md`](CONTRIBUTING.md) for the workflow, tests, and conventions.
