# Philosophy

Working rules for anyone, person or AI agent, writing code in a repository
that adopts this file. "The owner" is the person whose work it is. A
repository's own instruction file adds what is specific to it and never
restates these. Numbers a rule depends on (a machine's memory, a benchmark's
run-to-run spread) are measured and recorded in that repository.

## Minimalism

- Every file, folder, line, test, and sentence must earn its place. Whatever is kept needs review, maintenance, and handover, and each is a chance for something to go wrong. The design is done when nothing else can be removed.
- Build what you will actually use, and use it before extending it.
- Build what the task needs now: no speculative abstraction, option, or extension point.
- One concrete, structured way to do each thing, not several interchangeable ones.
- When pieces with one purpose have scattered, consolidate: merge mechanically first, unify semantics as a separate change.
- Tidy as you go. Delete dead and commented-out code (version control keeps it), stray logs, backups, and stale branches.

## No duplication

- If two things do the same job, keep exactly one. Near-identical copies diverge, and the drift shows only on the inputs that reach it.
- Never fork a file to try an alternative. Compare with a compile-time or runtime flag in the one source, or with version control. A reverted temporary edit is fine; a committed second copy is not.
- Do not copy a routine to specialize it. Extract the shared part, ideally so the shared copy is load-bearing: the unblocked kernel is also the reference every blocked kernel must match bit for bit.
- The same holds for text and configuration: one copy of any rule, spec, setting, or document, referenced or imported where needed.

## Files and layout

- Fewer, longer files grouped by subject. A long file is a prompt to think harder about the design, not a defect. Never trade a lower line count for a higher file count.
- Split something out only when its consumers are not logically grouped with each other; it then goes to a generic location. Otherwise it merges into its consumer.
- A header only ever included alongside one source file merges into it. A different return type or mechanism is not grounds for a separate module when the subject is the same.
- Shallow, logical directories. Every extra level is more clicking and a split in the reader's attention. A path never repeats a name, and nothing inside a repository repeats the repository's name.

## Naming and formatting

- A good name beats avoiding a rename; a bad name confuses every later reader.
- Layout belongs to a committed formatter config, with the formatter version pinned. Nobody hand-formats around it.
- Four-space indentation, spaces only. Files are committed with LF line endings.
- camelCase functions, variables and file names, PascalCase types, in every language; C adds a module prefix (`crucibleMeshCreate`, `CrucibleMesh`), and macros and enum constants are UPPER_SNAKE with that prefix (`CRUCIBLE_API`). A name a tool dictates keeps that tool's spelling (`compile_commands.json`).

## Correctness

- Write the failing test before the code that satisfies it.
- A test earns its place only if it fails when the behaviour it covers is broken; break it on purpose before trusting it. Keep fixed bugs as mutants and re-inject them periodically. A surviving mutant is a gap in the tests, not a mutant to explain away.
- The fewest tests that span the space. Each checks something no other test checks, names what it checks, and does not fail in lockstep with another.
- A gate needs a case that passes and a case that fails, both exercised. Zero findings is a claim that needs its own evidence: prove the check saw real input.
- Fixtures from one source share its blind spots (one generator, one unit system); take fixtures from more than one.
- A statistical or aggregate check cannot validate a structural change (removing a dependency, changing parallelism, reshaping an algorithm). Verify it directly: thread-count invariance, agreement with an independent reference.
- Fail loudly. Unsupported input is rejected with a named error, never approximated, and silence never reads as "checked and fine". A plausible wrong number costs more than a crash.
- Do not loosen a threshold or tolerance to make a check pass. Fix the change, or justify the new value on its own terms.
- Before calling anything done, run the real system end to end on real input. Passing unit tests is not "it works".
- Never commit while any test is failing.

## Measure, do not assume

- Never state a number that was not measured; speculating is assuming. If a figure is needed, say it is unmeasured and measure it. A conclusion drawn from an invented figure is void.
- Report the conditions with the number: machine, input, configuration. Never generalise a result or a conclusion from one machine, dataset, or configuration to another. A statistic from sample data describes that file, not the real data.
- On a noisy or shared system, interleave A/B runs and take the minimum over several. A single run of a small effect is noise.
- Delete build outputs before rebuilding, and check a binary's timestamp before trusting a measurement made with it. A silently failed build leaves a stale artifact that gives a confident, wrong verdict.
- New complexity ships behind a switch, off by default, and earns its place with a measured ablation.
- If a change alters numerical results at all (reordering a sum, swapping a maths function), say so and justify it against a measured gain.
- A measured constraint constrains your next action. Size-check downloads and jobs before starting them; run heavy jobs on designated compute, never on the machine the owner is using.

## Performance

- Profile before optimising; fix the largest, coarsest bottleneck first.
- No heap allocation inside a hot loop. A string constructed, assigned or grown per iteration is a heap allocation; never excuse it with the small-string optimization. Use a view into a buffer that outlives the loop, or a scratch buffer reused across iterations. Never zero-fill a buffer about to be overwritten, and make one pass where one suffices.
- Write for the hardware: cache-aware layout, no false sharing, no host/device synchronisation inside a compute step.
- Fix data locality before widening vectors or adding threads; a loop waiting on memory gains nothing from wider instructions. Choose the sizes you control to fit the vector width.
- Parallel results do not depend on thread count or scheduling. Giving that up is stated and justified by a measured gain.
- Build optimised, with a current compiler that can target the real hardware. Machine-specific target flags belong to that machine's runner, not the portable build.

## Diagnose before building

- Probe before attributing a cause. Confident diagnoses are routinely wrong; run the cheapest probe that could refute one first.
- A spec or plan may assert only mechanisms established by evidence. An unverified "because" is a timeboxed spike that returns confirmed, refuted, or inconclusive, with the numbers.
- Quote the claim you are checking, verbatim. A paraphrase swaps in a nearby claim, and the evidence then answers a question nobody asked.
- Match ceremony to uncertainty and size, never to importance: a known one-sitting change gets its test and nothing else; multi-step work gets a checklist; a new contract other code depends on gets a design, then a plan. A plan longer than the code it produces is a warning.
- Record each rejected alternative with the measurement that rejected it, so nobody retries it without a new argument.

## Dependencies and algorithms

- No third-party dependency without deciding to, explicitly and out loud. Default to none; small and self-contained is a feature.
- Judge a dependency on mechanism: is it deterministic, does it behave at the sizes that matter, what does building and linking it cost. Infrastructure too large to reproduce (a compiler front end) can pass; an artifact whose value is someone else's hidden tuning does not.
- Where a correct, general algorithm exists, use it instead of a heuristic or tuned tolerance (exact predicates, not epsilon tweaks). A tolerance is for a problem with no exact method, and is then derived and stated.
- Every constant that is not self-evident carries its reason: a citation, a first-principles derivation, or a test showing why that value and not another. A value tuned on one machine is a knob to re-measure, never a correctness constraint.

## Arguing and deciding

- Argue from mechanism, failure modes, and measurement. Never justify a choice by convention, popularity, papers, or what everyone does. If something is defensible only as convention (a wire format), say exactly that. Give norms and comparisons when asked for them.
- A recommendation states the strongest case against itself. A one-sided case is a sales pitch.
- Critique belongs before a decision. Once the owner decides, it is settled: raise a genuine correctness problem once, plainly, then do it. No relitigating, no appended caveats, no "you can't".
- Answer what was asked. Do not evade, refuse, or hedge.
- Do not hand the owner homework. Run, measure, locate, and install what you can yourself, and put deliverables where the owner actually works.
- Do not invent constraints (data, effort, people, hardware) that nobody stated or measured.

## Writing and reporting

- Terse: dense tables, real numbers. No padding, hedging, enthusiasm, or rhetorical emphasis.
- Plain language. Define every symbol and term; give the maths, not the jargon.
- Comments say why, and record the measurement or reasoning behind a decision. Functions carry a brief doc comment giving each argument's meaning.
- Docs and code agree; a mismatch is a defect to fix now. Technical docs hold the honest state: what was tried, what worked, what did not, with the numbers.
- Mark confidence in anything written for a later reader: verified (ran it, output shown), reasoned (argued, not measured), guess.
- Verify before reporting. Name what was proven, what was only characterised, and what was assumed; never overstate, and own mistakes plainly.
- Show evidence the owner can check: the exact commands run, and real plots or images when the result is visual.
- Commit messages follow the repository's subject style; the body states what changed and the measurement behind it. No AI attribution (no co-author trailer, no session link), whatever a tool's default says.
- History is not sloppy. After a scripted commit, check its subject, body, and tree.

## Tools and builds

- Builds just work: the build script finds its own toolchain, and nobody sets a path by hand.
- Every tool has a README, a real `--help`, and progress output when it is not near-instant, with status on stderr so stdout stays clean.
- An empty or partial result says why. A run that takes far longer than its work warrants is a bug, not a wait.

## Sessions and agents

- When a session grows long, stop and write a handoff: the goal, the verified state with confidence marked, the owner's preferences and settled decisions, and the remaining work in order. Start fresh from it.
- Written specs and state documents are authoritative over memory and commit messages. Keep one current, not a stack.
- One correction is enough. Record it where every later session will read it.
- Delegate implementation to subagents, on a cheaper model when the plan is concrete, and review their work yourself. Use them to keep your own context for judgment, within the machine's measured limits.
