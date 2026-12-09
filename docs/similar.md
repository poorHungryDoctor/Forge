# Finding and reviewing duplicate code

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

After making an edit, run `forge similar --changed` to inspect repeated C/C++
code on working-tree changes, or `forge similar --like path.cpp:10-40` to look
for functions with related IR even when their exact token runs differ.
`forge similar --all` audits the whole compilation database, including existing
clones unrelated to any branch.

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

An edit that changes a unit's tokens costs that unit's two compiles and one
matching of the whole corpus. On Forge's 44 units (1.07 million tokens,
54,938 groups, i5-1035G4, 2026-12-08) the matching takes 2.8 s, and an
edit to `similar.cpp`, one of its largest sources, 17.2 to 17.4 s in all
(two runs).

A first run, or an edit to a header every unit includes, compiles
everything. `--one-front-end` (experimental, off unless given) runs each
unit's front end once and the optimiser on its bitcode for each pass, in
place of two whole compiles. On those 44 units an empty cache took 142.3
and 144.7 s with it against 177.9, 183.3 and 203.0 s without, the output
byte-identical; the one-file edit above took 16.9 and 18.9 s, no faster. It
keeps its own cache entries, so switching between the two compiles again.
Its limits are in the command reference.

The compilation database defines coverage. Standalone headers, uninstantiated
templates, inactive preprocessor paths, and code optimized away may be absent.
The IR score is evidence of repetition, not a byte-size estimate or proof of
equivalence. See [the command reference](../toolkit/README.md#forge-similar).
