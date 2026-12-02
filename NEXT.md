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

- **Mechanism:** Compile translation units in parallel across CPU cores, share
  object files that do not reference `FORGE_TESTS` between `forge` and `tests`
  (recompiling only the handful of `FORGE_TESTS`-gated units twice), and key
  incremental rebuilds on compiler flags plus header dependencies rather than
  wiping every `.obj` on each run.
- **Why Forge:** Full sequential rebuilds of 37 translation units twice took ~14 min
  on Windows (`clang-cl`, up from ~300 s at 32 units); cutting incremental test loops to
  seconds speeds up every toolkit change without adding an external `ninja` or `cmake`
  dependency.
- **Tradeoff:** Dependency tracking in shell must never serve a stale `.obj` when a
  header or flag changes; any ambiguity must fall back to a clean compile.

### 24. `forge format --changed <path>...` — Diff-Scoped Formatting on Named Files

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

