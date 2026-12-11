# Next Ideas for Forge

Candidate capabilities aligned with Forge's constraints: offline, zero/minimal runtime
dependencies, deterministic, auditable end-to-end, and fast on Windows and Linux.

## 1. `forge tree` — Deterministic Decision Trees & LLM Triage

- **Mechanism:** Train and evaluate small CART/ID3 decision trees on CSV/JSONL in
  milliseconds, or run explicit JSON rule trees as a CLI router (`--explain` prints the
  exact predicate path).
- **Why Forge:** Lets `harness/` skills and scripts route routine classification/triage
  deterministically and escalate only ambiguous leaves to an LLM.
- **Tradeoff:** Overlaps with a short `scikit-learn` script when Python is already in
  the loop; wins on zero-dependency startup speed and auditable path traces.

## 2. `forge pack` — Leakage-Free Splitting & Context Packing

**Implemented:** [`forge pack`](toolkit/README.md#forge-pack) for JSONL.

- **Mechanism:** Pairs with `forge clean`. Performs deterministic hash-grouped
  train/val/test splits (by document/author/group ID so related rows never split across
  folds) and greedy/FFD bin-packing of variable-length JSONL records into fixed context
  windows (`--ctx 4096`).
- **Why Forge:** Eliminates silent group leakage and padding waste in pure C++ without
  pulling in Arrow or HuggingFace `datasets`.
- **Tradeoff:** Requires JSONL objects with explicit group IDs and/or token counts.

## 3. `forge bench` — Interleaved A/B Benchmark Runner

**Implemented:** [`forge bench`](toolkit/README.md#forge-bench).

- **Mechanism:** Codifies `harness/PHILOSOPHY.md`'s measurement rules: interleaves
  `cmdA` vs `cmdB` runs to cancel machine drift, reports min/median/p95 and bootstrap
  confidence intervals as JSON, and exits non-zero on regressions.
- **Why Forge:** Prevents noisy single-run benchmark claims across `toolkit/` and user
  projects.
- **Tradeoff:** `hyperfine` already covers basic CLI timing; Forge wins on native
  interleaved A/B regression gating and Windows/Git Bash integration.

## 4. `forge tensor` — Zero-Dep `.safetensors` & GGUF Inspector

- **Mechanism:** Extends `forge inspect`'s binary-parsing pattern to ML artifacts:
  parses `.safetensors` and GGUF headers without loading Python/PyTorch, prints tensor
  shapes/dtypes/metadata, scans weights for `NaN`/`Inf`, and diffs two checkpoints.
- **Why Forge:** Instant verification of multi-GB checkpoints on locked-down or
  CPU-only machines.
- **Tradeoff:** Limited to formats with simple, self-describing headers (no pickle/`.pt`
  arbitrary code execution).

## 5. `vscode/metrics` + `forge watch` Live Run Panel

- **Mechanism:** Stream `forge watch --json` telemetry into the existing
  `vscode/metrics` extension for live loss, VRAM, and RSS sparklines plus stall/`NaN`
  alerts.
- **Why Forge:** Offline, zero-SaaS alternative to Weights & Biases or TensorBoard for
  local and SSH-remote HPC runs.
- **Tradeoff:** Redundant on clusters where Grafana/W&B is already required and
  accessible.

---

## Bold / Far-Out Ideas

### 6. `forge distill` — Transcript-to-Decision-Tree Compiler

- **Mechanism:** Mines `forge retro` session histories for repeated agent triage and
  tool-routing decisions and compiles them into a deterministic `forge tree`.
- **Why Forge:** Gradually turns expensive, recurring LLM habits into zero-token local
  rules with auditable path traces.
- **Tradeoff:** Needs enough labeled session history before extracted trees generalize.

### 7. `forge probe` — OS-to-Step-Time Correlator

- **Mechanism:** Joins `forge watch` step-time spikes with OS/hardware telemetry
  (Windows ETW / `forge memory` / Linux `/proc` & `perf`) to pinpoint why a specific
  step stalled (NVMe dataloader thrash vs. page faults vs. thermal throttle).
- **Why Forge:** Bridges application-level training logs and kernel-level counters in
  one offline binary.
- **Tradeoff:** High-frequency kernel tracing requires elevated privileges on some hosts.

### 8. `forge sketch` — Sub-Linear Terabyte Corpus Profiler

- **Mechanism:** Single-pass streaming HyperLogLog + Count-Min + t-digest +
  entropy/compression-ratio profiler in constant RAM.
- **Why Forge:** Computes cardinality, heavy-hitter n-grams, and dataset drift on
  TB-scale corpora without loading them into memory.
- **Tradeoff:** Approximate sketches trade exactness for $O(1)$ memory (though bounded
  by known error guarantees).

### 9. `forge rewind` — Deterministic HPC Failure Reproducer

- **Mechanism:** Snapshots git SHA, environment, `forge hardware`, dataset hashes, and
  RNG state alongside `forge watch`; when a long run hits `NaN` or diverges, emits a
  minimal single-batch reproducer bundle.
- **Why Forge:** Turns 14-hour "heisenbug" cluster failures into local 10-second
  reproducers.
- **Tradeoff:** Requires cooperative seed/checkpoint hooks from the training script.

### 10. `forge synth` — Grammar-Driven Verified Data Generator

- **Mechanism:** Generates millions of ground-truth-labeled synthetic training examples
  (JSON, SQL, code mutations) from weighted grammars plus invariant checks.
- **Why Forge:** Zero LLM cost, zero hallucination, and 100% verifiable labels.
- **Tradeoff:** Limited to domains expressible as formal grammars or AST transforms.

---

## Habit-Forming / Sleeper Ideas

### 11. `forge why <artifact>` — Zero-Boilerplate Local Provenance Graph

- **Mechanism:** Every `forge clean`, `forge pack`, and `forge watch` run appends a
  compact content-addressed lineage edge (`input hashes + flags + git SHA + hardware
  -> output hash`) to local disk. `forge why <artifact>` prints the full reproducible
  DAG back to raw datasets and run logs.
- **Why Forge:** Full experiment lineage without running an MLflow server or cloud
  registry.
- **Tradeoff:** Only tracks steps invoked through Forge (unless wrapped).

### 12. `forge budget` — Pre-Flight Wall-Time, Energy & Bottleneck Simulator

- **Mechanism:** Combines `forge hardware` (TDP/VRAM), `forge clean` token/row counts,
  and a short `forge watch` pilot run to project total wall-time, kWh, and cluster
  cost before launching a multi-day job, flagging dataloader or thermal bottlenecks
  upfront.
- **Why Forge:** Catches wasted allocations before burning 72 hours of GPU time.
- **Tradeoff:** Projections degrade if workload scaling changes mid-run (e.g., sequence
  length curriculum).

### 13. `forge bisect` — Automated Training-Run & Data Binary Search

- **Mechanism:** Given a healthy run/checkpoint and a divergent one, automatically
  binary-searches across data shards, hyperparameter diffs, or commits to isolate the
  exact batch, shard, or flag causing `NaN`s, throughput drops, or eval regressions.
- **Why Forge:** Brings `git bisect` discipline to silent ML/HPC regressions.
- **Tradeoff:** Requires a deterministic/fast evaluation or replay hook per bisection
  step.

### 14. `forge cal` — Calendar Conflict Resolution & Optimal Day Planner

- **Mechanism:** Extends `forge plan schedule`'s RCPSP engine with `[earliest, latest]`
  time windows, optional/droppable tasks, `.ics` import, and a priority + deep-work
  contiguity objective (minimizing context-switch fragmentation and disruption).
- **Why Forge:** Reuses Forge's exact Branch-and-Bound and `locks`/pinning machinery
  to resolve meeting conflicts and pack focus blocks deterministically.
- **Tradeoff:** Requires explicit priorities/durations; cannot negotiate human
  preferences across external org calendars without `.ics`/export feeds.

### 15. `forge remote` / `forge serve` — Fast WinRM Client & Schema-Restricted Daemon

- **Mechanism:** Two-tier replacement for slow PowerShell/WinRM workflows:
  1. **Client-only (`forge remote`):** Native WinHTTP + SSPI (Kerberos/NTLM) client
     using persistent keep-alive sessions, raw `winrs` byte-stream shells (bypassing
     `wsmprovhost.exe` + CLIXML), and async multi-host fan-out.
  2. **Restricted-schema daemon (`forge serve`):** When a single static `forge.exe`
     can run on the target, an allowlist-configured RPC listener exposing only an
     explicit subset of operations (`hardware`, `ps`, `watch`, `grep`, named scripts)
     over authenticated binary/JSON framing—sub-10 ms round-trips with no PowerShell
     or SOAP/XML overhead.
- **Why Forge:** Eliminates the 1–3 s per-call runspace/CLIXML tax while keeping
  remote execution auditable and tightly scoped by a JSON schema allowlist.
- **Tradeoff:** Client-only mode still hits first-shell startup and AMSI on the
  remote; `forge serve` requires running a listener process and opening a port (or
  bootstrapping once over WinRM).

### 16. `forge order` — Profile-Guided Function Ordering & Alignment

- **Mechanism:** Reads a `forge cpu` (or Linux `perf`) call-stack sample profile plus
  binary symbol map (`forge inspect`), runs Call-Chain Clustering (C³ / HFSort) in
  C++23, and emits a linker ordering file (`lld-link /ORDER:@file` on Windows PE,
  `--symbol-ordering-file` on Linux ELF) to pack hot caller-callee pairs into
  adjacent 4 KB pages and isolate cold paths.
- **Why Forge:** Cuts I-cache, iTLB, and BTB misses without post-link binary
  rewriting or source changes, pairing directly with `forge cpu`, `forge inspect`,
  and pinned LLVM `lld`.
- **Tradeoff:** Gains depend on the workload having a large hot-code footprint that
  exceeds L1i/iTLB; small binaries see little effect and must be A/B measured.

---

## More Candidates

### 17. `forge eval diff` — Paired Model Regression Checks

**Implemented:** [`forge eval`](toolkit/README.md#forge-eval).

- **Mechanism:** Join scored JSONL runs by example ID. Reject duplicate or missing
  IDs instead of comparing only the overlap. Report wins, losses, ties, changed case
  IDs, and a paired confidence interval; optionally resample whole documents.
- **Why Forge:** `pack` keeps related examples together when building an eval set;
  `eval diff` keeps them together when measuring a change. It shows which cases
  regressed even when the average stayed flat.
- **Tradeoff:** Needs stable IDs and comparable scores. It does not run models,
  judge answers, or make a weak eval set reliable.

### 18. `forge shake` — Find Hidden Sources of Nondeterminism

**Implemented:** [`forge shake`](toolkit/README.md#forge-shake).

- **Mechanism:** Rerun a command against disposable copies of declared inputs,
  varying one factor at a time: file creation order, worktree path, time zone, or
  an application-specific thread count. Compare output trees and emit the smallest
  tested configuration pair that produces different bytes.
- **Why Forge:** Makes "the same inputs produce the same outputs" a testable
  contract for build tools, exporters, and data pipelines. `bench` measures timing;
  `shake` checks whether the result itself changed.
- **Tradeoff:** Extra runs cost time. It finds sensitivity to tested factors, not
  proof of determinism or isolation from undeclared inputs.

### 19. `forge shrink` — Minimize a Failing Input

**Implemented:** [`forge shrink`](toolkit/README.md#forge-shrink).

- **Mechanism:** Given a failing JSONL or text fixture and a user-supplied check,
  remove chunks and then individual records while keeping the same reported
  failure. Cache outcomes by content and report which removals were tested.
- **Why Forge:** Turns a failing dataset or numerical test case into a fixture
  small enough to read and keep in version control. Unlike `bisect`, it can retain
  several nonadjacent records that only fail together.
- **Tradeoff:** Needs a repeatable, reasonably fast check and a way to distinguish
  the target failure from errors caused by malformed candidates. It does not
  guarantee the globally smallest case.

### 20. `forge ferry` — Verify Artifact Transfers Without a Network

- **Mechanism:** Package artifacts as hashed chunks plus a manifest. At import,
  verify chunks independently and reuse those already present. Export a small
  missing-chunk manifest for a follow-up trip on removable media.
- **Why Forge:** Moves datasets, checkpoints, and build artifacts between
  disconnected Windows and Linux machines without a daemon. An interrupted or
  damaged copy need not restart from byte zero.
- **Tradeoff:** More bookkeeping than a ZIP. Hashes detect corruption, not who
  authored a manifest; the manifest must come from a trusted source.

### 21. `forge ghost` — What-If Replay for Build and Pipeline Traces

**Implemented:** [`forge plan whatif`](toolkit/README.md#forge-plan) (integrated directly into `forge plan`).

- **Mechanism:** Combine measured task durations with a `forge plan` DAG, then
  replay counterfactuals: halve one task's duration, increase the worker limit, or
  remove one serialization constraint. Report which dependency chain now limits
  completion time and where workers sit idle.
- **Why Forge:** Shows when optimizing the longest task would save no wall time.
  Turns a trace into a shortlist of changes worth testing with `forge bench`.
- **Tradeoff:** Replays observed durations, not contention. Changing concurrency
  can change task runtimes; predictions still need a real run.

### 22. `forge coast` — A Local Queue That Gives the Machine Back

- **Mechanism:** Run queued, explicitly configured jobs only when idle time, free
  memory, and power state meet user limits. Start with short jobs; for longer ones,
  call an opt-in checkpoint hook when the owner returns, then resume later.
- **Why Forge:** Lets a workstation index code, audit datasets, or run eval shards
  during otherwise unused time without turning it into a permanently busy server.
- **Tradeoff:** Does not promise deadlines. Checkpointing requires cooperation from
  the job, and idle or power signals vary by platform.

### 23. `toolkit/build.sh` — Parallel Compilation & Shared Object Cache

**Implemented:** [Toolkit build](toolkit/README.md#build).

- **Mechanism:** `build.sh` writes every compile and link as a task of a plan that
  `forge plan run` executes: translation units compile in parallel across CPU cores,
  object files that do not reference `FORGE_TESTS` are shared between `forge` and
  `tests`, and a task runs again only when the hash of its command, its source, the
  toolchain settings or a header its clang depfile named has changed. Objects go to a
  per-user cache that every worktree shares, so a second checkout restores them.
- **Why Forge:** Full sequential rebuilds of 37 translation units twice took ~14 min
  on Windows (`clang-cl`, up from ~300 s at 32 units); cutting incremental test loops to
  seconds speeds up every toolkit change without adding an external `ninja` or `cmake`
  dependency.
- **Tradeoff:** A fresh clone, or a main working tree built before the plan, compiles
  forge's sources twice: once in a plain loop for the forge that runs the plan, then in
  the plan. A no-op plan run reads and hashes every input and header, 336 MB for
  Forge, mostly the 94 objects the links take: 537 ms, where ninja comparing
  modification times over the same tasks and headers takes 39 ms (minimum of 10
  interleaved runs, i5-1035G4, Windows 11, 2026-12-10). Two thirds of its CPU samples
  are that hashing; reusing a recorded hash while a file's size and write time are
  unchanged would skip it (unmeasured).

### 24. `forge format --changed <path>...` — Diff-Scoped Formatting on Named Files

**Implemented:** [`forge format`](toolkit/README.md#forge-format) and [`forge spell`](toolkit/README.md#forge-spell).

- **Mechanism:** Allow `--changed` alongside explicit `<path>...` arguments in
  `forge format` and `forge spell` so `changedLines` against `HEAD` restricts
  formatting and spelling checks to modified hunks within only the named files,
  instead of formatting named files whole.
- **Why Forge:** In dirty worktrees with unrelated modified or untracked files,
  bare `forge format` touches every changed/untracked file while `forge format
  <path>` reformats the entire file (503 unintended hunks in a 6-file edit).
- **Tradeoff:** Adds one flag to `format` and `spell`, and still formats untracked
  named files whole since they have no `HEAD` base.

### 25. `forge cpu --sample-child` — Unelevated User-Mode Child Stack Sampler

**Implemented:** [`forge cpu --sample-child`](toolkit/README.md#forge-cpu).

- **Mechanism:** Launch an owned child process and periodically sample its threads
  from user mode (`SuspendThread` + `GetThreadContext` + `RtlVirtualUnwind` /
  `dbghelp` on Windows; `perf_event_open` or `/proc/<pid>/syscall` + unwind on
  Linux) without requiring Administrator ETW/WPR privileges.
- **Why Forge:** `forge cpu` currently requires an elevated terminal for WPR/xperf;
  an unelevated sampler pinpoints multi-second Win32/syscall or loop bottlenecks
  (such as repeated kernel handle-table scans) immediately in normal dev shells and
  AI agent sessions.
- **Tradeoff:** Cannot see kernel stacks, other processes, or hardware PMU counters,
  and `SuspendThread` sampling perturbs tight multi-threaded timing more than ETW
  while requiring local PDB/DWARF symbols for function names.

### 26. `forge traits` — Rule-of-0/5, Triviality, Silent Move-to-Copy & Container Init Audit

**Implemented:** [`forge traits`](toolkit/README.md#forge-traits), with trait values read from the
compiler's own builtins. The `std::vector(n)` / `resize(n)` / `new T[n]` audit was not built: it
needs dataflow to know a buffer is overwritten, and without it every `resize(n)` would be flagged.

- **Mechanism:** Parse `compile_commands.json` with pinned `libclang` to compute each
  class's effective special-member table (Rule of 0/3/5: default/copy/move/`noexcept`
  move/dtor, `is_trivial`, `is_trivially_copyable`), pinpoint the exact member or
  user-declared special function (e.g., `~Foo() = default;` suppressing implicit move,
  `const` member killing move assignment, or missing `noexcept` making `std::vector`
  copy on reallocation), and flag `std::move(...)` calls resolving to copy constructors
  plus `std::vector(n)` / `resize(n)` / `new T[n]` allocations that default-initialize
  large or non-trivial element buffers before overwrite.
- **Why Forge:** Compilers emit zero warnings when a refactor silently drops triviality
  or `noexcept` moves, and C++'s Rule-of-5 suppression rules are notoriously easy to
  misread without printing the compiler's actual generated matrix.
- **Tradeoff:** Static analysis shows type properties and call sites, not runtime
  allocation frequency; hot-path impact still needs profiling (`forge cpu` / `forge bench`).

### 27. `forge init` — Default-Initialization Impact & Differential Poison Testing

**Implemented, under other names:** the static audit is part of
[`forge traits`](toolkit/README.md#forge-traits) (`indeterminate` findings and the
`initializedOnlyByConstructor` lists), and the poison runs are
[`forge shake --factors init`](toolkit/README.md#forge-shake) (clang, clang++ and clang-cl
only; the heap is varied on Linux, not on Windows). `init` alone would read as "initialize a
project".

- **Mechanism:** Two-part Windows + Linux answer to missing MemorySanitizer on Windows:
  1. **Static trivialization audit (`libclang`):** Given a target class or git diff, list
     every default-initialized site (`T x;`, `new T`, uninitialized member in another
     struct) whose semantics silently change from initialized to indeterminate when
     removing a constructor or member initializer, distinguishing safe value-init (`T x{};`).
  2. **Differential poison runs:** Pair with `forge shake` to compile/run tests under
     opposite uninitialized-memory fill patterns (`-ftrivial-auto-var-init=zero` vs
     `=pattern` plus `0x00` vs `0xAA` heap fill) and flag any output or behavior drift.
- **Why Forge:** Valgrind and Clang MSan are Linux-only (and MSan requires an instrumented
  stdlib); this catches hidden zero-init assumptions deterministically on Windows too.
- **Tradeoff:** Differential fills catch values that affect observable behavior under the
  tested workload, not a full bit-exact shadow-memory proof like MSan.

### 28. `forge odr` — Cross-TU ODR & ABI Drift Detector

**Implemented:** [`forge odr`](toolkit/README.md#forge-odr).

- **Mechanism:** Reuse `forge layout`'s `libclang` record walker across all units in
  `compile_commands.json` and compare every shared `USR`'s `sizeof`, `alignof`, field
  count, and field bit-offsets across translation units, flagging any struct or class
  whose ABI layout differs due to mismatched `#define`, `#pragma pack`, or build flags.
- **Why Forge:** Compilers and `clang-tidy` inspect one TU at a time and linkers do not
  verify struct layouts, so ODR layout drift becomes silent heap corruption at runtime.
- **Tradeoff:** Only compares TUs present in `compile_commands.json`; ABI mismatches
  against prebuilt third-party binaries still require header/symbol discipline.

### 29. `forge cookies` — Stack Security-Cookie (`/GS` / `-fstack-protector`) Hotspot Audit

- **Mechanism:** Compile selected units to LLVM IR / assembly with pinned Clang using the
  project's real flags, identify functions emitting stack-protector cookies
  (`__security_check_cookie` / `__stack_chk_fail` or `ssp`/`sspstrong` attributes), and
  trace back to the exact local array or address-taken `alloca` that triggered the cookie
  so hot leaf functions can replace small local arrays with explicit scalars where safe.
- **Why Forge:** Windows `/GS` and Linux `-fstack-protector-strong` silently add prologue,
  epilogue, and spill overhead in tight functions, and neither `clang` nor `forge opt`
  explains which local variable triggered the protector.
- **Tradeoff:** Never disables security protections globally; it is strictly diagnostic,
  and removing a stack buffer is only worthwhile in measured hot functions.

### 30. `forge parallel` — Loop Dependence & Parallelization Advisor

- **Mechanism:** Combine pinned Clang's LLVM loop dependence/vectorization analysis
  (`-Rpass-analysis=loop-vectorize` / LLVM IR `LoopAccessInfo`) with `libclang` loop
  structure to classify loops into: dependence-free candidates for multi-threading or
  SIMD, and loops blocked by a single concrete obstacle (pointer aliasing needing
  `__restrict`, loop-carried reduction, non-const callee, or unknown trip count) with
  plain-English C++ guidance.
- **Why Forge:** `forge opt` surfaces raw compiler remarks, but translating them into
  loop-level parallelizability and actionable fixes bridges the gap between compiler
  internals and everyday C++ optimization.
- **Tradeoff:** Static dependence analysis cannot estimate runtime trip counts or thread
  synchronization overhead; parallelizing tiny loops can regress latency without `forge bench`.

### 31. `forge traps` — `noexcept`→`terminate`, Object Slicing, Dangling Views & Boundary Narrowing

**Implemented:** [`forge traps`](toolkit/README.md#forge-traps).

- **Mechanism:** Focused `libclang` audit for high-bug-rate C++ footguns that compilers
  either ignore or warn on too noisily: `noexcept` functions calling potentially-throwing
  callees (silent `std::terminate`), pass/assign-by-value object slicing of polymorphic
  types, `std::string_view`/`std::span` bound to temporaries across returns or struct
  members, and lossy implicit narrowing (`size_t`→`int`, `double`→`float`, pointer→`bool`)
  scoped strictly to function/struct API boundaries while ignoring safe constants.
- **Why Forge:** `-Wconversion` is too noisy for most codebases and compilers do not warn
  when `noexcept` calls throwing code; a boundary-scoped checker catches real bugs cleanly.
- **Tradeoff:** Cross-TU exception/lifetime flow is best-effort without whole-program
  summaries, so external library functions without `noexcept`/lifetime annotations may be
  reported conservatively.

### 32. `forge bloat` — PE+PDB / ELF Binary Size, Template Bloat & Duplicate-Static Diff

**Implemented:** [`forge bloat`](toolkit/README.md#forge-bloat).

- **Mechanism:** Extend `forge inspect`'s PE/ELF parser with PDB (`dbghelp`) and DWARF/ELF
  symbol-table reading to attribute executable and library bytes by section, compile unit,
  symbol, and demangled template family, diff two builds (`before` vs `after`), and
  specifically flag duplicated internal-linkage globals (`static` or namespace-scope `const`
  objects in headers) and their per-TU dynamic startup initializers / `atexit` destructors
  (where C++17 `inline constexpr` / `std::string_view` eliminates N-way duplication).
- **Why Forge:** `google/bloaty` has weak/awkward Windows PE+PDB ergonomics and doesn't
  directly call out header `static` duplication or startup-initializer bloat; Forge
  already ships PE/ELF parsing and `dbghelp` integration.
- **Tradeoff:** Full per-TU and template attribution needs debug symbols (PDB on Windows,
  unstripped/split DWARF on Linux); stripped release binaries can only be broken down by
  section and exported symbols.

### 33. `forge buildtime` — `-ftime-trace` Compile-Time & Template Cost Profiler

**Implemented:** [`forge buildtime`](toolkit/README.md#forge-buildtime).

- **Mechanism:** Compile selected `compile_commands.json` units with pinned Clang's
  `-ftime-trace`, aggregate the Chrome-trace JSON across all TUs, and rank the most
  expensive headers (self + transitive parse cost), template instantiations, and
  backend-optimization functions — with an A/B diff mode against a saved baseline.
- **Why Forge:** Brings `ClangBuildAnalyzer`-style build profiling into the same
  zero-setup Windows/Linux CLI as `forge opt` and `forge layout`, using the already-pinned
  Clang 23.1.1 toolchain.
- **Tradeoff:** Requires a clean recompilation pass of the selected units into a temp
  directory (like `forge opt`), so full-repo runs take roughly one compile time.

### 34. `forge headers` — Header Weight & Unused-`#include` Auditor

**Implemented:** [`forge headers`](toolkit/README.md#forge-headers).

- **Mechanism:** Pair `forge deps`'s include graph with pinned `libclang` AST references
  (and optional `-ftime-trace` header parse times) to flag directly included headers whose
  declarations are never referenced in a TU, plus "blast-radius" heavy headers (e.g.,
  `<regex>`, `<iostream>`, `<windows.h>`) pulled into widely included project headers.
- **Why Forge:** `include-what-you-use` is notoriously painful to version-match with Clang
  and noisy on MSVC STL headers; focusing on clearly unused direct includes and heavy
  transitive fan-out gives most of the compile-time payoff with far fewer false positives.
- **Tradeoff:** Macros, ADL, template specializations, and transitive platform headers
  can make unused-include removal subtle, so findings stay read-only/advisory rather than
  blindly deleting `#include` lines.

### 35. `forge similar` — `--top`, `--min-bits`, `--cross-file`, and `--text` Triage Output

**Implemented:** [`forge similar`](toolkit/README.md#forge-similar).

- **Mechanism:** Add bounded triage flags (`--top <N>`, `--min-bits <N>`, `--cross-file`
  to exclude same-file repeats, and `--text` dense summary output) to `forge similar` so
  large `--changed` or `--all` runs can be read directly without post-processing multi-MB
  JSON.
- **Why Forge:** Dogfooding `forge similar --changed` across 4 new files emitted 58–64 MB
  of JSON (68,000+ groups) and required an ad-hoc script just to surface the top 10
  cross-file clones.
- **Tradeoff:** Filtered output hides lower-ranked matches unless total/truncated counts
  are reported alongside the top rows (following `forge grep` / `forge sort` conventions).

### 36. `forge tidy` — Target-Scoped Diagnostics & Header Noise Filtering

**Implemented:** [`forge tidy`](toolkit/README.md#forge-tidy).

- **Mechanism:** Add `--only-targets` (or default filtering to selected source files /
  explicit header filter) plus a per-check summary count in `forge tidy --text`, and
  exclude system/STL headers (e.g., MSVC `xfilesystem_abi.h`) unless explicitly requested.
- **Why Forge:** Dogfooding `forge tidy` on 4 new `.cpp` files emitted 29 warnings from
  shared `forge.h` and 3 from MSVC STL headers against only 8 findings in the target
  files, obscuring actionable regressions in changed code.
- **Tradeoff:** Filtering header diagnostics can hide real warnings introduced in a
  modified header unless modified headers in the git diff are still included.

### 37. `forge layout` — Partial-Coverage Header Hazard Warnings

**Implemented:** [`forge layout`](toolkit/README.md#forge-layout).

- **Mechanism:** When `forge layout` runs on a subset of `compile_commands.json`
  (`--changed`, `--base`, or named paths) rather than `--all`, flag header-defined structs
  whose hazard scan covered only part of the database (e.g., `"hazardCoverage": "partial"`
  and a short `--text` note).
- **Why Forge:** Dogfooding `forge layout --changed` recommended reordering `GrammarParse`
  in `forge.h` without seeing its positional aggregate initializer in untouched
  `claims.cpp:524`; surfacing partial hazard coverage prevents silent breaks on shared
  headers.
- **Tradeoff:** Checking all TUs that include a header costs extra parses, so labeling
  coverage honestly is cheaper and safer than silently assuming completeness.

### 38. `forge buildtime` — Windows MSVC Symbol Demangling & Bounded `--text` Columns

**Implemented:** [`forge buildtime`](toolkit/README.md#forge-buildtime).

- **Mechanism:** Demangle MSVC `?`-prefixed names in `Functions` and `Passes` on Windows
  via `UnDecorateSymbolName` (already linked through `dbghelp.lib`), and truncate or wrap
  overlong STL template names and system header paths cleanly in `--text` tables.
- **Why Forge:** Clang `-ftime-trace` emits raw MSVC mangled names on Windows, making
  `Functions` and `Passes` hard to scan compared to `Headers` and `Templates`.
- **Tradeoff:** Demangled names can be long and ambiguous across overloads if parameters
  are stripped, so JSON should keep the raw name or include both raw and demangled forms.

### 39. `forge bloat` — Windows PDB File-Static Duplication Detection

**Implemented:** [`forge bloat`](toolkit/README.md#forge-bloat).

- **Mechanism:** Extend `forge bloat`'s Windows PDB duplicate-static detector beyond
  `SYMFLAG_LOCAL` (which `dbghelp` sets for function-local variables rather than
  file-scope `static` globals) by grouping `SymTagData` symbols in `.rdata`/`.data`/`.bss`
  that share identical undecorated names across distinct RVAs / compile units (or querying
  `TI_GET_DATAKIND` for `DataIsFileStatic`).
- **Why Forge:** Dogfooding `forge bloat` on `forge.exe` + `forge.pdb` accurately broke
  down sections, units, templates, and startup initializers, but reported 0 duplicate
  statics on PE where ELF `STB_LOCAL` catches them cleanly.
- **Tradeoff:** PDB `SymEnumSymbolsW` does not always expose compile-unit file paths for
  data symbols without extra DIA/type queries, so RVA/name grouping must avoid false
  positives on unrelated function-local statics with common names.

---

## Session-Driven Shell & Workflow Replacements

Ideas surfaced by mining 138 local Claude Code, Copilot CLI, and VS Code Chat sessions
(34,236 tool calls; 12,086 terminal commands) for recurring Windows/POSIX shell pain points.

### 40. `forge grep --replace` — Safe Previewable & Conditional Search-and-Replace

**Implemented:** [`forge grep --replace`](toolkit/README.md#search-and-replace---replace);
`--changed` not built (the existing changed-file lister returns only C/C++ files).

- **Mechanism:** Extend `forge grep` with `--replace <template>` (supporting literal `-F`
  and linear-time regex capture groups), defaulting to a read-only unified diff preview and
  requiring `--apply` for atomic writes that preserve UTF-8 BOM and CRLF/LF line endings.
  Add conditional guards (`--when <pattern>` / `--unless <pattern>` per line or file,
  `--lines A:B`, `--changed`, `--glob`, `--type`) plus structured JSON summaries.
- **Why Forge:** Session history showed ~817 shell replace/edit invocations (280 conditional
  or filtered across lines/files, 227 `sed -i`, 239 inline Python file-edit scripts);
  `forge grep` already has the `.gitignore`-aware, binary-skipping parallel engine.
- **Tradeoff:** Pure text/regex replacement is not syntax-aware like a `libclang` rename;
  dry-run diffs and `--when`/`--unless` guards keep edits auditable and bounded.

### 41. `forge lines` — Fast Cross-Platform Line Slicing, Counting (`wc`) & Diffing

**Implemented:** [`forge lines`](toolkit/README.md#forge-lines), with `--diff` on the unified
diff `forge grep --replace` previews with.

- **Mechanism:** Single native command replacing slow PowerShell `Get-Content` /
  `Select-Object` / `Measure-Object` and POSIX `head`/`tail`/`sed -n`/`wc` across
  files and stdin: exact line ranges (`file:10-40`), `--head N`/`--tail N`, parallel
  `.gitignore`-aware line/word/byte/blank counts (`--count`), unified text diffing, and
  `--json` output.
- **Why Forge:** Reading, slicing, and counting lines accounted for 7,664 terminal calls
  across 138 sessions (`Select-Object` 2,062, `Get-Content` 1,885, `head` 1,701, `tail` 849,
  `wc` 272); Windows has no fast native equivalent without PowerShell startup overhead or
  Git Bash quoting quirks.
- **Tradeoff:** Small overlap with editor file viewers; shines in shell pipelines,
  multi-file line/code counts, and deterministic bounded log slicing.

### 42. `forge flow` (`forge plan run`) — Local Deterministic DAG Workflow Runner

**Implemented:** [`forge plan run`](toolkit/README.md#forge-plan).

- **Mechanism:** Execute declarative `forge plan` JSON/YAML DAGs locally with parallel wave
  scheduling, resource `locks` mutual exclusion, content-hash input/output step skipping,
  per-step timeouts and structured JSON logs, a preview unless `--apply`, and `--trace` output that pipes
  directly back into `forge plan whatif`.
- **Why Forge:** Chained 3+ step shell commands appeared 5,290 times across sessions (plus
  80 Python `subprocess` orchestrators). Forge already has the entire planning half
  (`plan`, `deps --emit-plan`, `impact --emit-plan`, `plan whatif`) — adding execution
  replaces fragile bash/PowerShell glue and cloud-locked automation tools offline.
- **Tradeoff:** Not a full build system like Ninja/Bazel or a hosted CI scheduler; targets
  reproducible local multi-step engineering and verification workflows.

### 43. `forge table` — Streaming JSONL / CSV / TSV Query & Aggregation

**Implemented:** [`forge table`](toolkit/README.md#forge-table).

- **Mechanism:** Zero-dependency streaming processor for JSONL, CSV, and TSV (or a `--jsonl`
  mode in `forge json`) supporting field projection, predicate filtering (`--where`),
  `--group-by` / counts / numeric aggregates (`sum`/`min`/`max`/`p50`/`p95`), sorting,
  `--top N`, and `--json` / `--text` table output.
- **Why Forge:** Sessions included 358 inline Python JSON/JSONL scripts, 398 `jq` /
  `ConvertFrom-Json` calls, and 226 CSV/TSV/`awk -F` slices — one native streaming tool
  eliminates most ad-hoc heredoc scripts and PowerShell JSON overhead.
- **Tradeoff:** Intentionally narrower than DuckDB or full SQL; favors instant startup and
  predictable flags for everyday log, transcript, and dataset slicing.

### 44. `forge file` — Zero-Dep Magic-Byte, Encoding, BOM & Line-Ending Inspector

**Implemented:** [`forge file`](toolkit/README.md#forge-file).

- **Mechanism:** Fast cross-platform replacement for Unix `file` with zero `libmagic`
  dependency: inspects magic bytes (PE/ELF/Mach-O, ZIP/tar/gzip/zstd, PNG/JPEG/PDF/SQLite),
  detects binary vs. UTF-8/UTF-16 text, reports BOM, CRLF/LF/mixed line endings, and emits
  compact JSON or `--text`.
- **Why Forge:** Windows ships no `file` utility, and Forge already implements PE/ELF,
  UTF-8 validation, BOM, and line-ending classification internally.
- **Tradeoff:** Covers high-value developer/binary/text formats cleanly rather than
  maintaining thousands of obscure `libmagic` signatures.

### 45. `forge run` — Cached Single-File & Inline C, C++23 & Python Script Runner

**Implemented:** [`forge run`](toolkit/README.md#forge-run).

- **Mechanism:** Execute standalone `.c`/`.cpp` scripts (with `#!/usr/bin/env -S forge run`
  shebang support and optional `// forge: std=c++23 libs=...` header directives) or inline
  `--cpp` snippets by compiling once with Forge's already-pinned Clang 23.1.1 into a
  content-addressed binary cache (`~/.cache/forge/scripts/<sha256>`) and re-running the
  cached native binary in milliseconds; optionally dispatch `.py` scripts through `uv run`.
- **Why Forge:** Turns Forge into a single cross-platform script runner that replaces
  fragile Bash/PowerShell scripts and throwaway heredoc helpers with typed, fast,
  identical-on-Windows-and-Linux C++23 or isolated Python scripts.
- **Tradeoff:** Cold-cache C++ compile takes ~0.5–2 s before repeat runs become instant,
  so dedicated subcommands (`grep`, `lines`, `table`, `json`) remain faster for one-off
  probes while `forge run` wins for reusable scripts and custom transforms.

### 46. `forge retro --tools` — Cross-Host Session Tool & Shell-Command Frequency Miner

**Implemented:** [`forge retro --tools`](toolkit/README.md#forge-retro); VS Code
`chatSessions/*.json` (the older format) is not read.

- **Mechanism:** Extend `forge retro`'s existing Claude Code, Copilot CLI, and VS Code Chat
  transcript readers (covering both VS Code `chatSessions/*.json` and newer `*.jsonl`) to
  emit structured tool-call and shell-command records (JSON/JSONL) alongside a concise
  summary. Designed to compose directly with **`#43 forge table`** (and `#42 forge flow` /
  `forge sort`) so several small Forge calls piped together produce the full cross-host
  tool-usage table view.
- **Why Forge:** Turns the ad-hoc session mining that uncovered `#40`–`#45` into a
  repeatable, composable Forge pipeline so new high-leverage automation targets surface
  automatically from real usage without inline Python scripts.
- **Tradeoff:** Shell command classification uses heuristic command-head/pattern matching,
  so counts are directional workflow signals rather than exact AST telemetry.

### 47. `forge hardware --require` & ISA Use in `forge inspect` — CPUID/OS ISA Gate and Binary-vs-Fleet Check

**Idea, not committed.** Nothing here is built or measured.

- **Today:** `forge hardware` (`cpu.usableInstructions`, Windows only) lists an extension
  only when CPUID reports it and, for AVX-class ones, the OS has enabled the register state
  (OSXSAVE, AVX bits, and XCR0 via `_xgetbv(0)`; AVX-512 additionally needs the opmask and
  ZMM XCR0 bits). Listed: sse2, sse3, ssse3, sse4.1, sse4.2, pclmulqdq, popcnt, aes, rdrand,
  bmi1, bmi2, rdseed, sha, lzcnt, avx, fma, f16c, avx2, avx512f/dq/bw/vl. It runs on the
  executing core only, and a missing entry does not say whether the CPU lacks it or the OS
  hides it. `forge inspect` reads PE/ELF headers, imports, needed libraries and machine
  (x86-64, aarch64); it does not decode machine code, so it cannot say which ISA a binary uses.
- **Motivation:** Any wider-ISA path needs runtime CPUID dispatch, tests that force each path,
  and a record of which machines and CI runners have which ISA. The dev laptop (Intel Ice Lake
  i5-1035G4) has AVX2 and AVX-512BW; GitHub-hosted runners are not guaranteed to have AVX-512
  (reasoned, not measured here). The first candidate, the JSON string scan in `forge.cpp`, was
  measured and stays SSE2: AVX2 and AVX-512BW versions gave no gain on that laptop (numbers in
  the comment on `jsonPlainRunEnd`), so no dispatch exists yet to check.
- **Option A, gate:** `forge hardware --require avx2,avx512bw` exits non-zero and names each
  missing extension, saying whether the CPU lacks it or the OS has it disabled (needs the raw
  CPUID bit reported next to the OS-state check). Use: CI runner preflight, choosing which SIMD
  paths a test run can exercise. Case against: the dispatch code already asks CPUID at run
  time, so the gate only helps tests decide to skip a path, and a skipped path is silent
  coverage loss unless the skip is reported.
- **Option B, binary side:** an `inspect` option listing the ISA classes a binary's code uses,
  to answer "would this fault with an illegal instruction on machine X". Mechanisms: LLVM's MC
  disassembler from the pinned LLVM (an explicit dependency decision: link size and build cost
  unmeasured), or a small decoder recognising VEX (`C4`/`C5`) and EVEX (`62`) prefixes for
  coarse classes only. Case against: code behind runtime dispatch (target attributes) is
  present but runs only when CPUID allows, so presence is not requirement; a coarse prefix
  scan over-reports, and a linear scan of `.text` can misread data and padding as prefixes.
  Per-function attribution would need symbols, which stripped binaries lack.
- **Option C, must not get wrong:** hybrid parts whose cores differ in ISA, and features
  disabled by the OS or hypervisor. Checking the executing core alone, as now, can pass or fail
  a machine incorrectly; a per-core check needs pinning to each logical processor
  (`GetLogicalProcessorInformationEx` already supplies the topology and efficiency classes).
  Case against: per-core pinning is more code for a case the owner's machines may not exhibit
  (unmeasured).
- **Why Forge:** `forge hardware` already holds the CPUID and XCR0 logic and `forge inspect`
  already owns PE/ELF parsing, so a gate and a binary check share both without a new tool.
- **Tradeoff:** Option A is small and testable on any machine by requiring a known-present
  and a known-absent extension; B is the large part and should wait until a wider-ISA path
  exists to check. Do A first, and only if a second ISA path is actually written.

### 48. Flaky Tests: `ps` Native Suspend, Windows `cpu` Root and Stray Frames, Linux `cpu` Child Exit

**Implemented:** all fixed; the Linux one is reasoned, not reproduced.

- **`ps` native suspend (Windows):** `NtSuspendProcess` suspends only the threads that exist
  when it runs. A thread-pool worker that the kernel's worker factory creates during the call
  runs on. Measured with scratch probes: `ping.exe` suspended 35 to 45 ms after start left a
  worker running in 1 of 30 runs, created 0.2 ms after the call. A process churning its pool
  did so in 12 of 40. Fix: after the call, `suspendEscapedThreads` suspends every thread
  again, keeps the ones it was first to suspend (previous count 0), resumes the rest, and
  repeats until a pass finds none (at most 20, then an error). Test: 60 fresh `pool-churn`
  children, each suspended 50 ms after start through `nativeSuspendOrResume`, with no thread
  that existed when it returned left running. Without the fix, 10 of 60; with it, 0 in three
  runs and 0 of 200 probe runs. Called through `forge ps suspend` the race is rarer (2 to 3 of
  40 at 100 to 150 ms), because the process snapshot taken first delays the suspend.
  **Limit, measured:** once every worker is suspended with work queued, the factory injects
  new ones within 200 ms (31 of 40 runs). Suspending threads cannot stop that, so `forge ps`
  can later show a suspended pool process as running.
- **`cpu` root frames (Windows):** the first module-list read fails while the target starts,
  and the sampler retried it only every 10 ms. Meanwhile the 2 ms sampler walked stacks with no
  unwind tables loaded. dbghelp then treats every frame as a leaf, so a walk ends after two
  frames at a stray address. Measured with a probe: walks without modules on ticks 2 to 4 in 9
  of 10 runs. Fix: retry every tick. The test's old check (root inclusive hits at least the
  work loop's self hits) caught this only under load, 26 of 150 runs with four busy cores,
  because samples with other leaves made up the count. The new check takes the chain: work loop
  inclusive ≤ its caller's ≤ the root's. The 10 ms code fails it in 26 of 30 profiles, and
  the fix in 0 of 30. The test runs three profiles, so the old code passes with probability
  about 0.2%.
- **`cpu` child exit (Linux):** CI once reported a 180 ms child as running at the 5 s
  `--duration-ms` limit (`stopReason` "duration"). Mechanism, reasoned from the code and those
  fields: the sampler's `waitpid` on the main thread, whose tid is the process id, can return
  the process's exit instead of the interrupt stop. That consumes the exit, and every later
  `waitpid(childPid)` gets only `ECHILD`. Fix: `linuxTargetExit` decodes an exit from any
  `waitpid` result, and the sampler records it there too. Its self-check covers the decoding;
  the race itself has no deterministic test.
- **`cpu` stray frames at process start (Windows):** 12 of 40 `cpu-deep` profiles had
  `unknown!` frames, all next to samples under `LdrInitializeThunk`. **Refuted:** walks through
  a DLL loaded after the last module refresh are wrong. A child that loads `ucrtbase.dll` 150 ms
  in and spins under its `qsort` gave no `ucrtbase` function a stray caller in 7 of 7 runs: dbghelp
  unwinds a module the sampler has not registered. Found with a `loader-spin` child, which spins
  200 ms in a TLS callback before main:
  - The first tick walked the thread before the module list was read (it fails in the first
    milliseconds), giving stray stacks that can land inside modules. Fix: walk nothing until the
    list is read. Without it, 20 of 20 `cpu-deep` profiles had a sample not ending at a thread's
    root frame; with it, 4 of 20, each from one sample; two of the four walks ended in
    `msvcrt.dll`, which the child does not keep loaded.
  - Strays of unknown cause under DLL loading: frames in no module (8 of 40 profiles), a caller of
    `LdrInitializeThunk` inside ntdll (1 of 40), a leaf in no module (1 of 60). Fix,
    `framesOfWalk`: end a walk before its first frame in no module, after a leaf in no module, and
    after `LdrInitializeThunk` or `RtlUserThreadStart`, which nothing calls. Case against: a walk
    through JIT code now stops there.
  - Tests: a unit check of `framesOfWalk`, and ten `loader-spin` profiles checked for stray
    frames. Without `framesOfWalk` a profile fails in 10 of 30, so ten pass with probability about
    2%; with it, 0 of 60 failed. **Gap:** no test fails without the walk skip; its measured effect
    is a stray inside a module, which only the root count shows, and that count is not exact.
