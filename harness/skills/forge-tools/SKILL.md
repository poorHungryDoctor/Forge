---
name: forge-tools
description: >-
  Use the Forge CLI (`forge`) instead of shell pipelines and ad-hoc scripts:
  text search and safe multi-file replace (`forge grep`, `--replace`), line
  ranges, head, tail and diff (`forge lines`), JSON and JSONL/CSV queries
  (`forge json`, `forge table`), C/C++ review checks (`tidy`, `traps`,
  `traits`, `odr`, `layout`, `headers`, `similar` clone and helper search),
  source dependency and change-impact graphs (`deps`, `impact`), formatting and
  comment spelling, build-time, binary-size, CPU and memory profiling,
  benchmarks (`bench`), process, lock, disk, hardware and binary inspection
  (`ps`, `locks`, `du`, `hardware`, `inspect`), filename search (`seek`), AI
  training data (`clean` UTF-8, PII, exact and near-duplicate and eval
  contamination audits; `pack` splits; `eval` comparisons), monitoring long
  runs (`watch`), and AI session retrospectives (`retro`). Also use for
  building Forge from source, Forge Process Metrics, and Forge Branch Review in
  VS Code. `forge help` lists every command.
---

# Use Forge tools

Forge is a local deterministic CLI; it never calls an AI. Invoke `forge help`
first for the command index, and `forge <command> --help` before using a command.
Help is plain text when captured; stdout data must not be mixed with stderr.
Do not invent flags, capabilities, measurements, or a successful check.
Use `forge --version` to identify the executable on PATH; it reports the Git
description of the checkout it was built from. Forge is built from source
(`toolkit/README.md`, "Build"); there are no packaged releases.

## Select the tool

| Need | Command | Output and exit status |
| --- | --- | --- |
| Format changed C/C++ | `forge format` / `forge format --changed <path>...` | Writes changed files (or only changed lines in named paths); stdout names changed paths. 0 success, 1 error. |
| Format named files / all tracked files | `forge format <path>...` / `forge format --all` | Mutates selected files whole. Do not use `--all` for a scoped edit. |
| Check changed comment spelling | `forge spell` / `forge spell --changed <path>...` | Read-only; stdout `path:line:column: word`. 0 known, 1 unknown word or error. |
| Check named files / all tracked files | `forge spell <path>...` / `forge spell --all` | Same selection rules as format. |
| Explain conditional claims (if, only if, if and only if, unless) in comments or text | `forge claims <path>...` / `forge claims --text <text>` / `forge claims --stdin` | C/C++ comments or UTF-8 text, read-only: implications, contrapositives, and the converses/inverses a conditional does not imply; ambiguous or unsupported scope is reported as such. `--grammar` is an experimental number-agreement stub. 0 analysis complete, 1 input/usage error. |
| Find existing helpers before writing new code | `forge similar --find "<name, abbreviation, intent or types>" [--limit N] [--lang cpp\|js\|py] [--text]` | Functions of C/C++ sources & headers, JS/TS and Python (no compile needed). Name matches first (exact, prefix, substring, subsequence such as `prsUInt64`, then misspellings such as `parseUnsinged`; `match` says which), then BM25 over names, comments, signatures and calls; a query word no function has is replaced by its nearest misspelling and reported in `corrected` and on stderr. Kept in `build/similar/functions.index`, re-reading only changed files (stderr says how many). Compact JSON, or `--text` one `file:line: signature  [match]` per hit. 0 ok, 2 bad args. |
| Find repeated / similar C/C++ code in IR | `forge similar --changed\|--all\|<file:a-b>\|--like <file:a-b>` | Compiles `compile_commands.json` units to canonical IR (cached in `build/similar/*.tok`), discounts corpus idioms via IR-BPE; `--like` scores edited/reordered functions by weighted IR shingles. 0 ok, 2 error/compile failure. |
| Review repeats introduced on a committed branch | `forge similar --base <rev>` | Clean tracked checkout; checks `<rev>...HEAD` added/modified lines against existing code. Read `groups[].here` and `groups[].occurrences`; exit 2 means the scan was incomplete. No fetch. |
| Decide whether two matches can share a helper | `forge similar --explain <left:a-b> <right:a-b>` | Aligns source and canonical IR, identifies potential literal/type/callee parameters, and estimates duplicate lines/bits before helper overhead. Review correctness; the result is advisory. |
| Run clang-tidy performance/bugprone/analyzer checks | `forge tidy [--changed\|--base REV\|--all\|PATH...] [--checks LIST] [--fix] [--jobs N] [--text]` | Uses `compile_commands.json` and per-source `.clang-tidy` settings. Read-only unless `--fix`. 0 clean, 1 findings, 2 invalid input or incomplete check. |
| Report LLVM optimization remarks (missed inlining/vectorization) | `forge opt [--changed\|--base REV\|--all\|PATH...] [--all-remarks] [--pass NAME] [--text]` | Recompiles using `compile_commands.json`; keeps explicit optimization levels, defaults to `-O2`. Summaries count all matching kinds even when only misses are listed. 0 complete, 2 error. |
| Bound floating-point roundoff of a scalar function | `forge bounds <file.ll> --function <name> --magnitudes <m0,m1,...>` | One basic block of float/double `fadd`/`fsub`/`fmul`/`fneg`, `fpext`/`fptrunc`, `llvm.fma`/`llvm.fmuladd`; magnitudes bound each argument. Unsupported instructions or possible overflow are named errors. stdout one JSON report of magnitude and absolute-error bounds. 0 bounded, 2 no bound. |
| Analyze C/C++ struct/class padding & safe field reordering | `forge layout [--changed\|--base REV\|--all\|PATH...] [--min-save N] [--all-structs] [--cross-access] [--text]` | Parses `compile_commands.json` units with pinned `libclang`; reports target-ABI offsets, padding, cache lines, optimal field order, and reorder hazards (`packed`, `extern-c`, `explicit-alignas`, `static-assert`/`offsetof`, `positional-init`, `structured-binding`, `ctor-init-order`). Read-only. 0 complete, 2 error. |
| Analyze PE+PDB / ELF64 binary size, template bloat, duplicate statics, and diffs | `forge bloat <bin> [--diff <after>] [--pdb <path>] [--top N] [--min-bytes N] [--by MODE] [--text]` | Cross-platform PE32+/ELF64 size attribution (Windows offline `dbghelp` PDB + ELF `.symtab`/`STT_FILE`), collapses template families, flags duplicate internal-linkage statics and dynamic startup initializers, and diffs two builds. Read-only. 0 ok, 2 error/bad args. |
| Profile C/C++ compile time, header self/inclusive costs, and template instantiations | `forge buildtime [--changed\|--base REV\|--all\|PATH...] [--trace PATH...] [--top N] [--jobs N] [--save FILE] [--diff BASELINE] [--text]` | Recompiles selected units with pinned Clang `-ftime-trace` (or aggregates existing trace JSONs), ranks headers (inclusive & self ms), templates, and backend functions, and diffs against saved baselines. 0 ok, 2 error/bad args. |
| Detect cross-TU C/C++ ODR & ABI layout drift | `forge odr [--all\|--changed\|--base REV\|PATH...] [--include-all] [--jobs N] [--text]` | Parses `compile_commands.json` units in parallel with pinned `libclang` (defaults to `--all`) and compares `sizeof`, `alignof`, bases, and field offsets/types/bitfields across TUs, reporting flag diffs (`-D`, `/Zp`, `-fpack-struct`). Read-only. 0 clean, 1 drift found, 2 error/bad args. |
| Find C++ moves that copy or are not noexcept, and fields default-initialization leaves indeterminate | `forge traits [--changed|--base REV|--all|PATH...] [--class NAME]... [--all-records] [--include-all] [--jobs N] [--text]` | Parses `compile_commands.json` units twice with pinned `libclang` (as written, then with a probe trailer) and reads the compiler's own trait builtins and `T(T&&)` / `T& = T&&` overload selection: `move-copies`, `move-assign-copies`, `move-not-noexcept`, `indeterminate` (with default-init sites), `move-call-copies`, `inconsistent`; causes at file:line:column. Read-only. 0 complete, 2 error. |
| Audit C/C++ header weight, blast radius, and unused `#include`s | `forge headers [--all\|--changed\|--base REV\|PATH...] [--top N] [--jobs N] [--heavy NAME...] [--text]` | Parses `compile_commands.json` units in parallel with pinned `libclang` (defaults to `--all`); flags possibly unused direct `#include`s (honoring `// IWYU pragma: keep` / `// forge-headers: keep`), ranks heavy STL/platform headers by wasted units and byte blast radius with `via` project-header lines, and lists heaviest TUs. Read-only/advisory. 0 ok, 2 error/bad args. |
| Audit C++ `noexcept`→`terminate`, object slicing, dangling views, boundary narrowing, nondeterminism, `vector<bool>`, and heap misuse | `forge traps [--changed\|--base REV\|--all\|PATH...] [--check KIND]... [--include-all] [--jobs N] [--text]` | Parses `compile_commands.json` C++ units in parallel with pinned `libclang` (skipping C units): flags `noexcept-throw`, `object-slicing` of polymorphic types, `dangling-view` (`std::string_view`/`std::span` from temporaries/locals/by-value params), `boundary-narrowing` at call/return/struct-init boundaries (ignoring safe constants and explicit casts), `nondeterminism` (pointer sorts, unordered or pointer-keyed iteration, floating-point atomics and `std::reduce`), `vector-bool`, `heap-in-loop`, and `needless-heap` (small non-escaping heap objects). Read-only. 0 clean, 1 findings, 2 error/bad args. |
| Check string keys passed to annotated C/C++ parameters against a JSON Schema | `forge keys [<path>...] [--compile-commands <p>]` | Parameters marked `FORGE_KEY` (README, "forge keys"); libclang over `compile_commands.json`, cached in `build/keys/`. stdout `path:line:column: error: "<key>" is not in <file>#<pointer>` and `unchecked:` places. 0 clean, 1 a key outside its set or an error; no annotated parameter is an error. |
| Run a reusable C/C++23 script or a one-off snippet instead of a Bash/PowerShell/heredoc helper | `forge run [--rebuild] [--print-cache] <script.cpp\|.c\|.py> [args...]` / `forge run --cpp '<main body>' [args...]` | Compiles once with the pinned clang into `%LOCALAPPDATA%\Forge\scripts` (Linux `~/.cache/forge/scripts`), then reruns the cached binary; `// forge: std= opt= libs= defines=` directives, `#!/usr/bin/env -S forge run` shebangs, `.py` via `uv run`. Inherits stdin/stdout/stderr. Exit: the script's own code; 125 forge error; 126 compile error. |
| Read binary dependencies/exports/imports, loader search order, or `PATH` shadowing | `forge inspect <path>...` / `forge inspect --resolve <bin>...` / `forge inspect --path [name...]` | PE32+/ELF64 JSON (`--resolve` checks missing DLLs/SOs `0xC0000135`, 32/64-bit collisions `0xC000007B`, missing symbols/ordinals `0xC0000139`; `--path` checks dead/duplicate dirs & shadowed binaries). 0 ok, 1 findings (`--resolve`/`--path`), 2 error/bad args. |
| Inspect Windows hardware | `forge hardware [section...\|--all]` | Windows only, compact JSON (~90 ms fast default; ~25 ms single section like `storage`/`pci`; pass `thermals` or `--all` for ACPI thermal zones). Covers CPU/clocks/NUMA, SMBIOS/BIOS/DIMMs, DXGI/CUDA, displays/EDID/HDR, disks/NVMe SMART/volumes, network/Wi-Fi, PCIe/USB/PnP problems, power/battery health. 0 ok, 1 error, 2 bad args. |
| List, filter, inspect, or manage processes | `forge ps [--name X\|--port P\|--tree\|--sample 200\|--top 10]` | Windows only; compact JSON (~52 ms vs ~500 ms for `tasklist`/PowerShell). Also `wait`, guarded `kill`/`suspend`/`resume`/`priority` (`--dry-run`, `--create-time`, `--yes`), and interactive `top`. 0 ok, 1 error, 2 bad args/confirmation required. |
| Find or clear processes locking files or build dirs | `forge locks <path>... [--kill [--force] [--dry-run] [--yes]]` | Cross-platform; unelevated Windows Restart Manager + `NtQueryInformationFile` + CWD/exe and Linux `/proc/<pid>/{fd,maps,cwd,exe}`. Refuses PID 0/4/self/ancestors and checks `createTime` against PID reuse. 0 ok, 1 missing path/kill error, 2 bad args/confirmation required. |
| Query, shape, format, diff, check, or edit JSON | `forge json shape\|get\|pretty\|compact\|check\|diff\|set\|del` | Cross-platform (~24–37 ms vs 438–592 ms for PowerShell `ConvertFrom-Json`/`ConvertTo-Json`); pipes stdin or reads files, preserves exact 64-bit numbers, `--in-place` atomic writes, explicit truncation metadata on `--limit`. 0 ok/equal, 1 error/mismatch, 2 bad args/missing path. |
| Validate DAGs, critical paths, diffs, cuts, schedules, mode/crash costs, or counterfactuals; run a DAG of commands | `forge plan check\|waves\|critical\|diff\|cut\|schedule\|optimize\|whatif\|run` | Cross-platform; compact JSON (`--text`, `--mermaid` alternatives), strict 64-bit integers. `whatif` overlays `--trace` durations, traces limiting dependency/resource chains, flags false bottlenecks, and ranks tasks, locks, and worker counts by makespan saved. `run` executes each task's `"run"` argv (no shell) with `-j N`, locks, `timeoutMs` process-tree kills, `inputs`/`outputs` content-hash skips, `--dry-run`, `--keep-going`, per-task logs, `--json`, and `--trace` for `whatif`. 0 ok/feasible, 1 invalid/infeasible/unseparable/unknown/overflow, 2 bad args/schema, 3 (`run`) a task failed or was not run. |
| Analyze source dependency graphs, cycles, and file locks | `forge deps [--root DIR] [--of PATH] [--fail-on-cycle] [--locks] [--emit-plan]` | Cross-platform; parses C/C++ (`compile_commands.json` + `-I`), JS/TS (`tsconfig.json`), and Python imports respecting `.gitignore`. Emits compact JSON (`--text`, `--mermaid`, or `--emit-plan` piping directly into `forge plan`). 0 ok, 1 error/cycle, 2 bad args. |
| Compute change blast radius and affected tests/targets | `forge impact [--diff\|--base REV\|--stdin\|PATH...] [--emit-plan]` | Cross-platform; computes direct/transitive reverse dependents with shortest `via` chains, `affectedTests`, `affectedTargets`, `outsideGraph`, `lockGroups`, and `--emit-plan` for `forge plan`. Defaults to working-tree git diff + untracked. 0 ok, 1 error, 2 bad args/TTY stdin. |
| Find indexed filenames | `forge seek "query" --limit 20` | Windows only; paths on stdout, age/status on stderr. 0 matches, 1 none, 2 error. |
| Find what uses disk space | `forge du [path...] [--depth N] [--top N] [--largest-files N] [--by-ext] [--ext a,b] [--older-than 30d]` | Windows only; compact JSON (`--text`, `--pretty` alternatives): logical and allocated bytes and `newestModified` (newest file, null if none) per directory, hardlinks counted once, junctions/symlinks reported not followed. Check `complete` (false when a directory was denied or failed) and `truncated`. 0 ok, 1 path unreadable, 2 bad args. |
| Sort, de-duplicate, or count lines | `forge sort [-n\|-h\|-V] [-i] [-r] [-u] [-k F,Gn] [--top N] [--freq] [--json] [file...]` | Cross-platform, bytewise UTF-8 order; reads files or stdin (a terminal with no file is exit 2). `-u` keeps the first line per key, `--freq` counts identical lines, `--top N` reports `truncated`/`total`. Unsupported GNU options are rejected, never approximated. Not faster than Git Bash `sort` on large files (single-threaded). 0 ok, 1 unreadable, 2 bad args. |
| Audit and clean AI training data: invalid UTF-8, whitespace, length/symbol/repetition filters, PII, exact or near-duplicate rows, train/eval contamination | `forge clean [--text-field F] [--dedup exact\|minhash\|none] [--near-dedup J] [--pii redact\|drop] [--eval <path>] [--out <path>] [--quarantine <path>] [--dry-run] [file...]` | JSONL/text/CSV; compact JSON audit report. Drops rows by default (`--dedup exact`, `--min-chars 1`): run `--dry-run` first and keep every dropped row with `--quarantine`. No command finds duplicate whole files: group a checksum list by hash with `forge table`. 0 complete, 1 unreadable input or write error, 2 bad args. |
| Filter, group, count, or aggregate JSONL/CSV/TSV records (instead of inline Python, `jq`, `ConvertFrom-Json`, `awk -F`) | `forge table [file...\|-] [--where f>n]... [--select a,b.c] [--group-by f --count --sum\|--p95 f] [--sort count:desc] [--top N] [--json\|--csv\|--text]` | Cross-platform, streaming; JSONL fields are `forge json` paths without the leading dot (`message.content[0].name`), CSV/TSV fields are header names. JSONL output by default, so it pipes into itself. Non-numeric values are counted (`skipped(f)`, stderr), never silently dropped; p50/p95 are exact nearest-rank. Malformed records stop with `file:line` unless `--skip-bad`. 0 ok, 1 malformed/unreadable, 2 bad args. |
| Search text in files (regex or `-F`) | `forge grep [-F] [-i] [-w] [-v] [-l\|-c] [-C N] [--glob PAT] [--type NAME] [--json] PATTERN [path...]` | Cross-platform, parallel, honours `.gitignore` (`--no-ignore` off), skips and counts binary files, reads stdin when piped (a terminal with no path is exit 2). Prints `path:line:text`, at most `--limit` (default 1000) matches; read `total`/`truncated`. Linear-time regex; backreferences/lookaround are rejected, never approximated. 4-7x faster than `findstr /s` and Git Bash `grep -rn` on 18,597 files (warm cache); about equal to `git grep` in a git repo. 0 match, 1 none, 2 bad args/pattern. |
| Replace text across files safely | `forge grep --replace TEMPLATE [--apply] [--when PAT] [--unless PAT] [--when-file PAT] [--unless-file PAT] [--lines A:B] [-F] [--glob PAT] [--type NAME] [--json] PATTERN path...` | Use instead of `sed -i` or inline edit scripts. Without `--apply` prints a unified diff and writes nothing; `--apply` writes each file atomically, keeping a BOM, CRLF/LF and every other byte, and never overwrites a file edited since it was read. `$N`/`${N}` groups, `$0`, `$$`; `-F` makes the template literal. A binary or invalid UTF-8 file that would change is refused, and then nothing is written. 0 something replaced/to replace, 1 nothing, 2 bad args or a refused file. |
| Identify a file by its bytes (Unix `file`), check encoding, BOM, or CRLF/LF | `forge file [--text] [--no-ignore] <path>...` | Magic bytes (PE/ELF/Mach-O with machine, kind, bits; zip/tar/gzip/zstd/xz/bzip2/7z/png/jpeg/gif/pdf/sqlite/wasm), else `binary` (a NUL byte) or `text` with `encoding` (ascii/utf-8/utf-16 by BOM/invalid-utf-8 with `invalidOffset`), `bom`, `lineEndings` with LF/CRLF/CR counts, `finalNewline`. Directories walked `.gitignore`-aware. Compact JSON, or `--text` one line per file. 0 ok, 2 bad args/unreadable path. |
| Show a line range, head or tail; count lines/words/bytes; diff two files (`sed -n`, `head`, `tail`, `wc`, `diff -u`, `Get-Content`/`Select-Object`) | `forge lines file:10-40` (`file:10-`, `file:-40`, `file:25`) / `forge lines --head N\|--tail N [file...\|-]` / `forge lines --count [--no-ignore] [path...]` (all take `--json`) / `forge lines --diff [-U N] OLD NEW` | Byte-exact output (CRLF kept); stdin when no path or `-`. `--tail` reads backwards from the end. `--count`: per-file lines (a final line without LF counts, unlike `wc -l`), words, bytes, blank lines and a total; directories walked `.gitignore`-aware in parallel, walked binary files skipped. 0 ok, 1 range past the end, 2 bad args/unreadable input. `--diff`: unified diff, line endings compared; 0 equal, 1 differ, 2 error. |
| Sample CPU hotspots | `forge cpu --sample-child [--interval-ms 2] [--duration-ms 10000] [--text] [--out profile.json] -- <cmd...>` | Cross-platform unelevated user-mode child stack sampler (schemaVersion 3 JSON or `--text` table; local PDB/ELF symbols, no admin/WPR). Windows also supports `--capture NEW_DIR [--elevate-recorder] -- C:\Work\app.exe` for WPR/xperf ETW capture. 0 success, 1 error. |
| Profile an owned process's memory (Windows) | `forge memory --monitor NEW.json ... -- <exe>` / `forge memory --window NEW.etl ... -- <exe>` | Read "Profile only an explicitly owned Windows process" below before running it. |
| Monitor a long run: a process, a log, GPUs or a Slurm job, with alerts | `forge watch [--pid <pid>\|--log <path>\|-- <cmd...>] [--tree] [--once] [--metric name=re] [--total-steps N] [--stall-timeout S] [--mem-warn-mb MB] [--detect-oom] [--json] [--out PATH] [--strict]` | CPU/RSS (`--tree` adds children), log metrics with rate and ETA, `--gpu` via nvidia-smi, `--slurm` via squeue; spike, stall, memory, leak, failure-pattern and OOM alerts. JSONL events, or one summary JSON with `--once`; the summary keeps each metric's peak. 0 ok, 1 runtime/IO error, 2 bad args, 3 critical alert with `--strict`. |
| Benchmark two commands | `forge bench [--max-regression PERCENT] -- A [args...] --vs B [args...]` | Cross-platform; alternating paired wall time, JSON samples and bootstrap interval. 3 when the lower interval bound exceeds the threshold, 0 otherwise, 1 runtime error, 2 bad args. |
| Split and pack training data | `forge pack [--group FIELD] [--ctx TOKENS] [FILE]` | Cross-platform JSONL. Stable hash splits by group and first-fit decreasing packing by explicit token counts; combined mode keeps splits separate. 0 complete, 1 invalid/unreadable input, 2 bad args. |
| Compare paired eval runs | `forge eval [diff] [--group FIELD] [--slice FIELD] [--max-regression DELTA] <base.jsonl> <cand.jsonl>` | Cross-platform JSONL; rejects duplicate/missing IDs, reports wins/losses/ties, slice deltas, and 2,000-draw paired or cluster bootstrap 95% CI. 3 on regression gate, 0 ok, 1 invalid/mismatched data, 2 bad args. |
| Minimize a failing input | `forge shrink [--mode auto\|lines\|jsonl\|bytes] [--out FILE\|--in-place] [--err-grep S] <file> -- <cmd...>` | Cross-platform content-cached Zeller `ddmin` (`{}` temp file or stdin), matching exact failure exit code and output patterns. 0 complete, 1 initial pass or runtime error, 2 bad args. |
| Detect hidden nondeterminism | `forge shake [--in PATH...] [--out REL...] [--factors LIST] -- <cmd...>` | Cross-platform; reruns `<cmd>` in isolated worktrees varying `repeat`, `path`, `order`, `tz`, `locale`, and `threads` one at a time (opt-in `init`: differential uninitialized-memory poison runs, needs a clang build inside the command), diffing outputs byte for byte. 0 deterministic, 3 nondeterminism found, 1 runtime/baseline error, 2 bad args. |
| AI workflow & cost retrospective | `forge retro [--since YYYY-MM-DD] [--stdout]` | Correlates git commits with Claude Code, Copilot CLI / Agent Host, and VS Code Chat sessions (tokens, credits, skill prompt/span cost, subagents). 0 success, 2 error. |
| Live AI workflow watcher | `forge retro --watch` | Keeps `~/.forge/retros/live.json` continuously updated as session transcripts change. |
| Session tool & shell-command records | `forge retro --tools [--summary] [--all-projects] [--since 30d] [--no-commands]` | One JSONL record per tool call across Claude Code, Copilot CLI and VS Code Chat (`host`, `sessionId`, `tool`, `isSubagent`, `command`, `heads`, `target`/`targets`, `failStreak`, `exitCode`, `error`); pipe into `forge table --group-by target --count`. Records include command text (may hold secrets) unless `--no-commands`. |
| Per-session records, every project | `forge retro --sessions [--since 30d] [--source S] [--session ID]` | One JSONL record per session under the transcript roots (nested layouts too), no git: the report's session object plus `cacheWriteTokens`, `byDayModel` (tokens per UTC day and model), `skillCommands` (skills typed as slash commands) and `tools` (`calls`/`errors` per tool). All history by default; unrecorded values are null. |
| Session claims, failures & cross-session episodes | `forge retro --episodes [--summary] [--all-projects] [--since 30d] [--no-commands] [--evidence-match S] [--evidence-chars N]` | Extracts compact `fail`, `correction`, and `claim` (`verified`/`refuted`/`unverified`) JSONL episodes (`--evidence-match` customizes error-line search, defaulting to error markers then tail); `--summary` counts failing targets and clusters repeated hypotheses/friction across sessions with routing hints (instructions/skills, hooks, or code comments). |
| Agent hook: steer shell calls and new functions | `forge nudge < hook.json` | Claude Code `PreToolUse` hook wired by `harness/hooks/hooks.json`; adds advice to the agent's context, never blocks. |

Format/spell support `.c .h .cc .cpp .hpp .cu`. With no paths, staged and unstaged
changes relative to HEAD plus whole untracked C/C++ files are selected. `--all`
means tracked files. Format uses pinned clang-format 23.1.1 and the repository
style, then reflows comments; inspect the diff afterward. Do not combine `--all`
with paths. Read stderr: an empty stdout is not proof that files were checked.

Seek matches filename/path subsequences, not file contents or typo corrections.
It needs no administrator and no watcher. A query brings the index up to date
from the NTFS journal first; with no usable index it builds one by listing
every directory, which takes minutes on a large drive, and says so on stderr.
Tell the user before a first query on a machine. `--as-indexed` searches
without updating or building. It needs fixed local NTFS and an existing USN
journal, and never creates one. Report what stderr says about the snapshot.
An old packaged v0.5.8 or earlier differs: there `--index` and `--watch` need an
administrator terminal and queries never refresh; check `forge --version`.

## Profile only an explicitly owned Windows process

Confirm the executable, literal arguments, cwd, and new output names first.
Use absolute local paths and no shell interpolation. Start with:

```text
forge memory --monitor NEW.json --interval-ms 50 --timeout-ms 60000 -- C:\Work\app.exe
forge memory --window NEW.etl --duration-ms 100 -- C:\Work\app.exe
```

Monitor samples private commit/working set; it does not attach a debugger or
attribute allocations. It creates its JSON exclusively and also writes it to
stdout: never redirect stdout to the same JSON path. Window is intrusive startup
heap ETW with stacks, a debugger through exit, and a matching adjacent target
PDB. Save window stdout to a separate new JSON sidecar, not to the ETL path.
Neither tool proves leaks, CPU function time, or whole-run allocation coverage.
Check exit status, completeness flags, event loss, errors, and symbol quality.
Cancellation controls only the launched PID, not descendants. Do not silently
retry by elevating or weakening capture validation.

## VS Code and maintenance

Forge Metrics offers live CPU/RAM graphs, explicit monitor/window capture, and
saved JSON profile viewing. An empty `forgeMetrics.forgePath` means
`%LOCALAPPDATA%\Forge\bin\forge.exe`; otherwise set it to the absolute path of
the built `forge.exe`.
The capture target must still be explicitly configured and confirmed.
Forge Branch Review shows committed merge-base-to-HEAD diffs, not working-tree
edits; cached remote refs can be stale. It never fetches or checks out branches.

Never edit unrelated user skills, settings, hooks, or instructions to make
Forge work.
