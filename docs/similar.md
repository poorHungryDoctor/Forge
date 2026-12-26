# Finding and reviewing duplicate code

## Find copied C and C++ code: `forge similar --source`

Run one command at the top of any C or C++ repository. Nothing is built and no
compile database is needed: forge reads every C and C++ file, headers too, with
its own preprocessor and parser, and lists the code that was copied, best first.
Copies are found when they are identical, when only names differ (renamed), and
when statements were added, removed or changed (edited).

```
cd your-repository
forge similar --source --all --text            # the 20 best entries
forge similar --source --all --text --top 0    # every entry
forge similar --source --all --no-tests --text # leave out copies only in tests
forge similar --source --changed --text        # copies touching your uncommitted edits
forge similar --source --base origin/main --text   # copies touching your branch
forge similar --source --all                   # the same as JSON, for scripts
```

Download the package for your system, Windows x64 or Linux x64, from the
[latest release](https://github.com/poorHungryDoctor/Forge/releases/latest), check it
against `SHA256SUMS`, unpack it and put its folder on `PATH`
([README](../README.md#download)), or [build it from source](../README.md#build-from-source).
On Windows it needs Visual Studio or its Build Tools with the C++ workload, or the
files `toolkit/fetchMsvc.sh` fetches from a clone; on Linux, the gcc and g++ on `PATH`.

With a `compile_commands.json` at the top, each file is read with its entry's
include directories, macros and language, and the compiler's own headers are
searched as that compiler searches them (clang-cl, clang or gcc). Without one,
forge reads each file with the headers installed on the machine.

### What it finds in real projects

From the top 5 entries of each, run on the projects' upstream trees (micropython
`0fd6c57`, folly `5b47ae4`, libgit2 `49e408b`, 2026-12-20):

| Project | Copy found |
|---|---|
| micropython | `ports/renesas-ra` and `ports/stm32` hold the same `timer.c`, `storage.c` and `pybthread.c` code; `extmod/network_ppp_lwip.c` and `ports/esp32/network_ppp.c` share nine groups, the largest edited (311 tokens) |
| folly | `hash/detail/ChecksumDetail.cpp` repeats a 626-token checksum block; `SpookyHashV1.h` and `SpookyHashV2.h` share six groups |
| libgit2 | `commit_graph.c` and `midx.c` are one reader written twice: 16 groups, the largest 338 tokens, most edited |

The micropython output, as printed (`forge similar --source --all --text --top 5`,
the first two entries), on Windows with MSVC 14.44 and Windows SDK 10.0.26100's
headers. Other headers give other counts: the same build with MSVC 14.39 and SDK
10.0.22621 gives 4,012 groups, not 4,046.

```
forge similar: 2330 units (1485 with a header not found, 0 cut short, 1 unreadable), 11963 functions (0 vendored and 50 generated left out), 4131 units read from text, 11334 classes, 8983900 hits, 126995 pairs, 4046 groups, 4046 listed in 18.4 s
forge similar: 7312349 pairs of places of one fingerprint not formed: each place pairs with at most the 256 after it
1. identical, 2 copies, 214 tokens, 100% spelled alike
   ports/renesas-ra/timer.c:235-285  keep
   ports/stm32/timer.c:1215-1265
   + edited, 2 copies, 131 tokens, 100% spelled alike
     ports/renesas-ra/timer.c:159-179  keep
     ports/stm32/timer.c:1069-1094
   + edited, 3 copies, 40 tokens, 90% spelled alike
     ports/stm32/timer.c:890-897  keep
     ports/renesas-ra/timer.c:139-145
     ports/stm32/timer.c:1325-1329
2. identical, 2 copies, 195 tokens, 100% spelled alike
   ports/mimxrt/network_lan.c:236-278  keep
   ports/stm32/network_lan.c:130-172
   + renamed, 2 copies, 85 tokens, 99% spelled alike
     ports/mimxrt/network_lan.c:186-202  keep
     ports/stm32/network_lan.c:78-96
   + identical, 2 copies, 37 tokens, 100% spelled alike
     ports/mimxrt/network_lan.c:223-233  keep
     ports/stm32/network_lan.c:117-127
```

An edited copy, further down the same list (`--top 0`, entry 179 of 4,046): two
boards' clock setup, 330 lines each, and a 5-board family inside it.

```
179. edited, 2 copies, 1166 tokens, 100% spelled alike
   ports/mimxrt/boards/MIMXRT1062_clock_config.c:162-491  keep
   ports/mimxrt/boards/MIMXRT1064_clock_config.c:162-491
   + edited, 5 copies, 662 tokens, 97% spelled alike
     ports/mimxrt/boards/MIMXRT1021_clock_config.c:161-372  keep
     ports/mimxrt/boards/MIMXRT1011_clock_config.c:147-335
     ports/mimxrt/boards/MIMXRT1052_clock_config.c:170-405
     ports/mimxrt/boards/MIMXRT1062_clock_config.c:164-408
     ports/mimxrt/boards/MIMXRT1064_clock_config.c:164-408
```

### Reading an entry

- The kind compares each copy with the group's centre: **identical**;
  **renamed**, the names mapped one to one and nothing else different; or
  **edited**, statements added, removed or changed. "spelled alike" is the share
  of the matched tokens spelled the same, so an edited copy can be 100% spelled
  alike: what matches is unchanged, and the rest was added or removed.
- Tokens are those written inside the copy; a macro's definition is not counted.
- `keep` marks the copy to keep if you merge them: production code before tests,
  examples and other projects' code.
- A `+` entry is listed under the one above it: it lies between the same files,
  or overlaps one of its copies.
- Entries are ranked by lane (production code first, then copies only in tests,
  examples, other projects' code or separate programs, then small copies), then
  kind, then share, then size. Vendored and generated files are left out and
  named in the JSON summary.
- Status goes to stderr, one line per message:
  - The first line counts what was read. "with a header not found" means an
    include forge could not find; such a header's code is not read.
  - The second says how many pairs a cap left unformed: a place is paired with
    at most the 256 places after it that share its fingerprint.
  - One names the platform's headers that were not found: on Windows clang's
    own, on Linux the gcc on `PATH` to ask.
  - On Windows with no MSVC or Windows SDK found, one says how many units were
    read without their headers and how to get them: the Visual Studio Build
    Tools with the C++ workload, or `toolkit/fetchMsvc.sh` from a clone of this
    repository.
  - One says when git did not list the files (not in a git repository, or git
    could not be started): every file below the working directory that no
    `.gitignore` names was read.
- Two expansions of one macro, or one call site read twice, are not copies.

The JSON has the same entries with every field; `forge similar --help` and [the
command reference](../toolkit/README.md#forge-similar) define them all.

### After a finding

- Open both places: each copy's file and lines are in the entry.
- Merge them into the copy marked `keep`, or leave them and say why in a comment
  just above a copy or inside it ("copied from", "keep in sync"): the entry is
  then marked "acknowledged in a comment" (JSON `acknowledged`) and keeps its
  place in the list.
- To keep new copies out of a review, run `forge similar --source --changed`
  before committing (copies touching your uncommitted edits) or
  `forge similar --source --base origin/main` before asking for a review (copies
  touching your branch).

### How well it finds copies, and what it costs

240 copies were labelled by reading the code of 22 revisions of three projects:
Forge's own repository (33 copies, 11 revisions), Ipopt (103, 10 revisions) and
nektar++ 5.0.3 (104). forge's matching rules were tuned on these labels, which
favours it here. forge 0.6.0 finds 198 of them (26, 89 and 83). jscpd 5.4.3 in
its rename-tolerant mode finds 198 too, PMD CPD 7.30.0 in its rename-tolerant
mode 181 (on 20 larger open-source trees, among them those in the table below,
it ran out of memory or time on 10), and Duplo 2.3.15 124 to 129.

forge and jscpd both find the same 184; each finds 14 the other misses, and
neither finds 28.

- forge's 14 all lie inside function bodies: 5 are the same job written
  differently, 5 copies changed after copying (renamed or edited) and 4
  identical. For example nektar++'s `HexExp::v_GetCoord`,
  `library/LocalRegions/HexExp.cpp:690-707`, and `TetExp.cpp:514-531`: the two
  differ only in the class name, an `ASSERTL1` whose comparisons are reversed
  and a call commented out. `ASSERTL1` expands to nothing unless `NEKTAR_DEBUG`
  is defined, so forge reads the same statements in both, and jscpd's run of
  matching tokens is cut at the comparisons (reasoned).
- jscpd's 14 are 12 copies changed after copying, 1 identical and 1 the same
  job written differently; 12 lie inside function bodies and 2 are
  declarations. For example nektar++'s `CompressibleSolver::v_Solve`,
  `solvers/CompressibleFlowSolver/RiemannSolvers/CompressibleSolver.cpp:57-131`,
  against `NonlinearSWESolver::v_Solve` and `LinearSWESolver::v_Solve` in
  `solvers/ShallowWaterSolver/RiemannSolvers/`: different functions whose
  shared run is their head and parameter list. forge compares function bodies,
  and a parameter list is not in one (reasoned). The other 13, each reasoned
  from the code, not measured:
  - `Forcing::EvaluateTimeFunction` (nektar++): as above, the shared run
    includes the parameter list.
  - Two loops of different structure, and case blocks with different map types
    (nektar++ `OutputNekpp.cpp`).
  - File-scope declarations of fewer than 12 tokens each, below forge's
    declaration unit, and a function prototype, not a unit forge compares
    (Ipopt).
  - Two blocks edited beyond renaming: an index expression, a call against a
    constructor (Ipopt).
  - Four sibling runs of four statements in one block, which forge takes as one
    list (Ipopt, 4 labels).
  - One-statement function bodies (nektar++).
  - One Ipopt function, `IFTSchurDriver::SchurFactorize`, that an earlier forge
    build found: not yet explained.

Against PMD CPD's rename-tolerant mode, forge finds 31 labels CPD misses, 13 of
them on preprocessor lines (`#define` and `#if`), and CPD 14 that forge misses.

Each tool prints a different kind of entry. A jscpd entry is one pair of places.
A forge group lists every copy of one piece of code, two places or more, and
holds the related groups listed under it. On the 22 revisions, counting each
related group, forge prints 72,475 groups for its 198 labels and jscpd 194,889
pairs for its 198: 366 entries and 984 for each label found.

Wall time and peak memory, `--all --jobs 8`, minimum wall and maximum peak of 3
interleaved runs (AMD Ryzen AI Max+ PRO 395, 16 cores, no other work, 2026-12-20):

| Tree | Wall | Peak |
|---|---|---|
| JarkViewer | 17.9 s | 5.8 GB |
| ros2_medkit | 18.4 s | 4.1 GB |
| Panda3DS | 20.9 s | 4.6 GB |
| libgit2 | 22.4 s | 3.4 GB |
| cpython | 17.4 s | 4.4 GB |
| Forge | 3.3 s | 2.9 GB |

Memory grows with `--jobs`, one reading per thread: lower it on a small machine.
The output does not depend on it.

### What it does not do

It finds code that was copied. The same work written another way is not a copy
here; for that, see the IR modes below. Code under `#if` arms the configuration
does not take is read too, but only in the file the arm is in, not in the
headers it includes. An entry's rank comes from its best group, so a small group
elsewhere in the tree can move a copy's rank.

## Search before writing a helper: `forge similar --find`

Use `forge similar --find "intent"` before writing a helper. This is a local
source search across C/C++, Python, and JavaScript/TypeScript: functions whose
name the query matches (exactly, as a prefix, substring or abbreviation, or
misspelled) come first, then BM25 ranks names, signatures, nearby comments, and
callees, functions in test code last. A plain-English request works: its filler
words (`I need a routine to`) are dropped, and a word and its synonyms in
`toolkit/synonyms.txt` (read, load, slurp) are one concept, with functions having
the word itself before those having only a synonym; the JSON names both
in `dropped` and `expanded` (`toolkit/README.md`, "forge similar", has the
rules). For C and C++, a definition's declaration (in a header, say) is attached
when it is the only one that fits by name, class and parameter types, and is
shown in `declared` with its file, line and comment: the header to include.
That comment is searched too, but left out of the function's length; the README
has the measurement. It is not
semantic clone detection and does not need a compilation database.

Every query returns a full list, so each result says how much of the query it
answers: `matched` and `missing`, the query's concepts BM25 found in it or not,
and `coverage`, the matched concepts' share of the query weighted by BM25's
inverse document frequency (a rare word counts most), 0 to 1. `unmatched` lists
the concepts no function has. Read the best result's `missing`: a request with
no answer here (`send an email`) still returns functions matching part of it
(e-mail address scanners, missing `send`). Nothing labels a result weak: on 52
right answers and 31 requests with no answer, no rule without a tuned cutoff
separated them (`toolkit/README.md`, "Measured: weak results").
Use repeatable `--exclude` patterns to skip vendored sources before indexing, for
example `forge similar --find "parse duration" --exclude "vendor/" --exclude "deps/**"`.
The patterns use `.gitignore` syntax without negation and are evaluated relative
to the search root. A basename pattern such as `vendor/` matches at any depth.

## IR modes: compiled code with a compile database

After making an edit, run `forge similar --changed` to inspect repeated C/C++
code on working-tree changes, or `forge similar --like path.cpp:10-40` to look
for functions with related IR even when their exact token runs differ.
`forge similar --all` audits the whole compilation database, including existing
clones unrelated to any branch.

Add `--source` to any of these forms to read the parser's trees instead, with
nothing compiled (the first section).

## Review a committed branch

1. Use a clean, full tracked checkout with a current root `compile_commands.json`
   and pinned Clang. Set up any generated sources or headers required by the
   compile commands.
2. Run `forge similar --base origin/main` with a locally available base ref, or
   use **Forge Branch Review** in VS Code to inspect source side by side.
3. Review the strongest groups first. `here` points to matching IR on added or
   modified lines. `occurrences` points to existing copies, also located on
   `HEAD`. Matching instructions alone do not prove that the two blocks can
   safely share a helper; check side effects, lifetime, control flow, types,
   and the calling context before extracting anything.

For a selected pair, run `forge similar --explain old.cpp:14-33 new.cpp:48-68`.
The report aligns source lines and no-inline canonical IR tokens. When a
simple literal, type, or callee varies in an otherwise aligned item, it
identifies that substitution as a possible helper parameter. The estimates
count one copy of aligned identical material before call and helper overhead,
not net savings, a safety check, or an estimate of binary size.

For CI, the result records the immutable `base`, `head`, and `mergeBase` IDs.
An exit status of `0` means the scan ran, not that there are no matches; status
`2` means an error or incomplete compilation, even if partial JSON was printed.
Use a checkout with sufficient local history and explicitly decide what score
and findings are actionable for that repository. Do not copy the turn hook's
100-bit threshold into a CI gate without checking your own findings first.

## How it works

IR modes compile each configured translation unit with pinned Clang at `-O2`,
with and without inlining. The reader keeps source line attribution but
canonicalizes operands and control-flow layout. Exact mode finds left-maximal
repeats using suffix and longest-common-prefix arrays. The scorer discounts
frequent IR-BPE idioms and repeated internal bigrams, and uses the dominant
source-line cluster to avoid presenting disjoint inlined lines as one giant
snippet. When an occurrence is attributed to only one source line, its score
is discounted so long compiler lowerings of one expression don't dominate
multi-line clones. `--like` instead ranks function-level weighted token shingles.

Branch mode compares `mergeBase..HEAD`, tracks rename pairs, and uses only the
new side of zero-context Git hunks. It joins those ranges with actual IR line
locations, not just bounding spans. This is a committed range filter on the
current corpus, not an analysis of what LLVM compiled on the base branch.
Neither it nor the finder rewrites source files; IR modes write local build
caches. Use IR modes only with a trusted compilation database.

Per-unit token caches validate the compile arguments and source dependencies.
After a successful exact scan, a checked, size-capped clone index stores the
scored groups and their actual line sets, and a shingle index stores the
`--like` corpus. Both are keyed by the token fingerprints, so an edit that
recompiles to the same tokens (a changed integer constant, say) reuses them.
Partial compiles never update either index.

A run that compiles nothing first checks `build/similar/manifest.bin`
instead of every unit's cache. The manifest records the Clang drivers'
sizes and times, every unit's arguments and token fingerprints, each
dependency's size, time and content hash, and the listings of include and
dependency directories. Files under the repository, and files whose time
falls near the manifest's own, are always re-hashed. Every directory is
listed again, so a new header that would shadow an include also misses.
Any mismatch, or a damaged manifest or index, falls back to the full
validation, which rewrites them.

Warm runs on Forge's 24 units (48 compiles, Windows, 2026-11-30, minimum of
five interleaved runs; the summary's own clock, which stops before the JSON
is written, and the wall time from Git Bash, which includes about 0.10 s
to start a process):

| Query | With manifest | Manifest deleted | Wall, with / deleted |
|---|---|---|---|
| `--all` (16.2 MB JSON) | 0.053 s | 0.481 s | 0.254 s / 0.732 s |
| `--like` one function | 0.074 s | 0.527 s | 0.217 s / 0.704 s |
| `--changed` (87 ranges) | 0.091 s | 0.530 s | 1.042 s / 1.526 s |

The JSON was byte-identical in each pair. `--changed` spends most of its
wall time before the index is read, diffing the edited files against `HEAD`
(here about 1,860 changed lines; `forge spell` on the same diff took
0.56 to 0.68 s); that is reasoned, not profiled. Monorepo scale is not
measured.

An edit that changes a unit's tokens costs that unit's compile and one
matching of the whole corpus. On Forge's 44 units (1.07 million tokens,
54,938 groups, i5-1035G4, 2026-12-08) the matching takes 2.8 s, and an
edit to `similar.cpp`, one of its largest sources, 17.5 to 18.2 s in all
(six runs).

A first run, or an edit to a header every unit includes, compiles
everything: each unit's front end once, then the optimiser on its bitcode
for each of the two passes. On those 44 units that took 105.8 to 144.7 s
(five runs), where two whole compiles per unit took 167.3 to 203.0 s. What
this means for a unit built with a sanitizer, a profile or LTO is in the
command reference.

The compilation database defines coverage. Standalone headers, uninstantiated
templates, inactive preprocessor paths, and code optimized away may be absent.
The IR score is evidence of repetition, not a byte-size estimate or proof of
equivalence. See [the command reference](../toolkit/README.md#forge-similar).
