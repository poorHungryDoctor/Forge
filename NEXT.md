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

### 16. `forge layout` — Profile-Guided Function Ordering & Alignment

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

