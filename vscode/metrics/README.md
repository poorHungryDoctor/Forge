# Forge Process Metrics

See how busy your program is, find its CPU hotspots, or inspect its memory use without leaving VS Code.

## Start here

| I want to... | Use | Requirements |
| --- | --- | --- |
| See live CPU and RAM graphs | [Monitor a process](#live-cpu-and-ram-graphs), or start debugging with F5 | Windows or Linux; extension only |
| Find which native functions use CPU | [Capture a sampled CPU profile](#quick-start-find-cpu-hotspots-on-windows) | Local Windows, matching Forge CLI, target PDB, WPR/xperf |
| Compare before/after CPU runs | [Compare two CPU runs](#compare-two-cpu-runs) | Two complete saved CPU reports |
| Record memory growth or allocation stacks | [Capture a memory profile](#capture-a-windows-memory-profile) | Local Windows and matching Forge CLI; allocation stacks also need the target PDB |
| Reopen a report someone recorded earlier | **Forge Metrics: Open CPU Profile...** or [Open Memory Profile...](#saved-memory-profiles) | Any VS Code desktop platform; saved JSON only |

Live graphs answer **"How busy is the process?"** A sampled CPU profile answers
**"Which functions were doing the work?"** You do not need profiling tools just to
watch the live graphs or open a saved report.

## Install

Download `forge-metrics.vsix` from a [Forge release](https://github.com/poorHungryDoctor/Forge/releases/latest),
check it against the release's `SHA256SUMS`, and install it with
`code --install-extension forge-metrics.vsix` or **Extensions: Install from VSIX...**.
Or package it from a Forge checkout with Node.js 22
(`cd vscode/metrics && npm ci && npm run package`) and install that VSIX the same way.
Requires VS Code 1.90 or newer.

For capture, also get the Forge CLI, which the VSIX does not contain: the Windows package
of the same release, or [build it](https://github.com/poorHungryDoctor/Forge#build-the-cli)
from the same checkout. Set `forgeMetrics.forgePath` to the absolute path of its
`forge.exe` (`toolkit\build\forge.exe` in a checkout), or leave it empty and copy that
executable to `%LOCALAPPDATA%\Forge\bin\forge.exe`. This is the same Forge used for the
other CLI commands, not a second profiler executable. An explicit path takes precedence;
a missing/invalid explicit path fails rather than falling back. No user settings are
rewritten.

**CPU feature compatibility:** v0.5.6 and earlier do not include sampled CPU capture.
Use a matching newer release that includes the CPU commands, or a matched preview
VSIX/CLI pair. Do not mix a new extension with an older CLI. From a new terminal,
`forge cpu --help` should describe `--capture`; if Forge is not on PATH, invoke the
configured executable by its full path instead. This checks support without starting a capture.

## Quick start: find CPU hotspots on Windows

This records the beginning of a **new program launch**, not an attachment to a
process that is already running. Nothing is added to F5 automatically.

### 1. Prepare your program and the optional tools

- Open your project in a normal, **not Administrator**, local Windows VS Code window.
  Trust the workspace only if you trust its contents. CPU capture does not run in SSH or WSL.
- Use a representative input that keeps your program doing CPU work for several seconds.
  Profile the build you want to optimize; an optimized build with debug symbols is
  useful. You do not need to switch to a slow Debug build just to get symbols.
- Place the matching PDB beside the executable with the same basename:
  `C:\Work\bin\program.exe` and `C:\Work\bin\program.pdb`. Both must come from
  the **same build**. A PDB maps machine code back to function names and optional
  source locations; renaming an unrelated PDB will not
  work. If you only have an EXE, obtain its matching symbols from its builder before
  using this workflow.
- Install Microsoft's [Windows Performance Toolkit](https://learn.microsoft.com/en-us/windows-hardware/test/wpt/)
  if it is missing. In the [Windows ADK installer](https://learn.microsoft.com/en-us/windows-hardware/get-started/adk-install),
  select **Windows Performance Toolkit**; Forge CPU capture does not need the
  deployment tools or the separate Windows PE add-on. Forge uses Windows `wpr.exe`
  and toolkit `xperf.exe`. It finds xperf on PATH or in
  `C:\Program Files (x86)\Windows Kits\10\Windows Performance Toolkit`.
  You do not need to learn or open WPA to use the Forge hotspot tree.

### 2. Tell Forge what to launch

Press **Ctrl+Shift+P**, run **Preferences: Open Workspace Settings (JSON)**, and
merge this example into your settings. **Keep your existing settings.** Replace the
example paths with your program's actual paths:

```json
{
	"forgeMetrics.cpuProfileTarget": {
		"executable": "C:\\Work\\bin\\program.exe",
		"args": [],
		"cwd": "C:\\Work",
		"durationMs": 10000
	}
}
```

- `executable`: the absolute EXE path, with its matching PDB beside it.
- `args`: your program's ordinary arguments, one string per argument. For example,
  `["input with spaces.dat", "--quality", "20"]` only if your program accepts those
  arguments. Use `[]` for no arguments; do not add shell quotes inside each string.
- `cwd`: the working directory. A relative input filename in `args` is resolved
  here, not beside the EXE.
- `durationMs`: recording length in milliseconds; `10000` is ten seconds.
  Choose 100..60,000 ms. This is a launch-prefix capture, so increase the duration
  if useful work starts later.

Use literal paths and arguments, not `${workspaceFolder}`, `%VARIABLE%`, shell
commands or an entire command line in one string. JSON Windows paths need doubled
backslashes, as shown above. With a manual CLI install, also add
`"forgeMetrics.forgePath": "C:\\Tools\\Forge\\forge.exe"` to the same settings object.

### 3. Capture

1. Run **Forge Metrics: Capture Sampled CPU Profile...** from the Command Palette.
2. Choose an existing local folder for reports. Forge creates a new
   `cpu-profile-...` subfolder without overwriting earlier captures.
3. Check the executable, arguments and working directory in the confirmation, then
   choose **Capture**.
4. Approve the Windows UAC prompt for the **recorder helper only**. VS Code, your
   program and symbol analysis remain unelevated.
5. Wait for recording and analysis. The **Forge CPU Profile** section opens in
   Explorer with quality information and two hotspot rankings. If Explorer is
   hidden, open it with **Ctrl+Shift+E**.

**Recording stops, not your program.** At the time limit, or if you press Cancel,
an already-started target continues running. Manage it normally if it needs to be
stopped. Cancelled captures retain evidence but do not automatically open a report.
Setup, stopping the recorder and analysis can take longer than the requested recording length.

### 4. Decide what to investigate

- Start with **Self CPU hotspots**: a high share identifies a function where sampled
  instructions were executing. This is a good lead for expensive inner work.
- Use **Inclusive CPU hotspots** to find the surrounding algorithm or call path.
  A wrapper such as `main` can be high simply because it contains most of the run;
  that does not mean the wrapper itself needs optimizing.
- Expand **Threads** to inspect the self and inclusive hotspots for one target
  thread. The thread percentages are relative to that thread's sampled stacks,
  while the regular rankings remain process-wide. Thread IDs are shown; names are
  not currently resolved.
- Expand a hotspot to inspect its direct callers and callees. When the matching
  PDB includes line data, its source entry can be opened from the hotspot. That is
  the function's entry location, **not** the hottest sampled instruction or a
  line-by-line profile.
- Expand **NUMA topology** to see Windows NUMA nodes and their logical processors.
  This is machine topology, not a measurement of where the target's threads ran or
  where memory was allocated. The capture does not measure local-versus-remote
  memory traffic.
- Check completeness, transport loss and sample count before drawing conclusions.
  A "target still running" warning is expected when the recording ends before the
  program exits; it does not mean the capture failed.
- Repeat the representative workload before acting. After a change, compare
  equivalent builds, inputs and capture settings, and measure application runtime
  separately. A lower hotspot percentage alone is not proof of a speedup.

Percentages are shares of **target sampled-stack hits**, not exact function
durations. Inclusive shares overlap: **do not add them**. This workflow does not
explain time spent waiting, cache misses, memory bandwidth or remote NUMA access.

### Compare two CPU runs

Run **Forge Metrics: Compare CPU Profiles...** and select the baseline first,
then the candidate. The comparison view ranks increases and decreases in each
function's **share of sampled self CPU**, and shows inclusive-share changes
separately. A larger share is not necessarily a performance regression; inclusive
counts overlap and should not be added. Matching is by fully qualified symbol
name, not address, so rebuilt code with changed addresses can still compare.

Both reports must have complete captures and analyses with samples. The tool
cannot verify that builds, input data, thread settings, machine state or workload
are equivalent. A change in sample share is not by itself a runtime speedup;
measure representative application time independently and compare repeat runs.

### Reopen or share a CPU report

In your chosen folder, look for `cpu-profile-...\profile.json`. Run
**Forge Metrics: Open CPU Profile...** and choose that JSON, **not the ETL**.
The saved viewer needs neither Forge nor WPR/xperf and works on any VS Code desktop
platform. Review even the JSON before sharing: it contains paths and function names.

Each capture also saves raw `cpu.etl`, `target.log` and tool diagnostics.
**Raw recording is system-wide**, although the hotspot report analyzes only the
launched PID, not descendants. ETL can include other processes' names, modules and
sampled stacks. Keep it private unless you have reviewed and approved its contents.

### CPU troubleshooting

Open **View: Toggle Output** and select **Forge Capture** for capture diagnostics.
If a report folder was created, keep it while investigating; it contains the saved
JSON and any available recorder/analysis logs.

| Symptom | What to do |
| --- | --- |
| The CPU capture command is missing, or Forge reports an unknown `cpu` command | Install a matching VSIX/CLI pair containing CPU support. Reload VS Code. Check `forgeMetrics.forgePath`; an explicit old path takes precedence over a newer Forge on PATH. |
| Forge executable is missing | Extract the matching Windows CLI ZIP and set its absolute path, or restart VS Code after a standard Forge installation. The extension alone does not install the CLI. |
| `xperf.exe` is unavailable | Install the **Windows Performance Toolkit** component of the ADK, in its standard location or on PATH. The Windows copy of WPR by itself is not enough. |
| Adjacent PDB is missing or its GUID/age does not match | Rebuild or obtain the EXE and PDB together, and put the PDB beside the EXE with the same basename. Do not use a PDB from a different build. |
| Forge says the parent is elevated | Close the Administrator VS Code window and reopen VS Code normally. Approve only the recorder helper's UAC prompt. |
| UAC was declined, or WPR cannot start | Retry only if you intend to authorize recording. Inspect `recorder-start.log` or `recorder-error.txt` if present. Organization policy may prevent profiling even after consent; consult your administrator rather than disabling protections. |
| There are no useful target stacks or too few samples | Choose a longer, CPU-active representative workload and check the capture duration. This records the launch prefix; a program waiting for input may do little CPU work in that interval. |
| System functions are unnamed | Expected with target-local symbols only. If your own functions are also unnamed, check the target PDB and capture diagnostics. No symbol server is configured. |
| The report is incomplete, has loss, or analysis failed | Do not treat it as a complete profile. Keep the evidence, read the error and available `xperf.log`, and retry only after addressing the reported cause. |
| The target is still running, or its log keeps growing | Expected after a CPU duration limit or cancellation. The report records its PID. Stop the program normally when you are finished; Forge does not terminate a resumed CPU target. |
| No report opened after Cancel | Intentional. Open a saved JSON manually if one was produced; cancellation may leave only incomplete evidence. |

## CPU capture details and limits

The viewer opens schema-1, schema-2 and schema-3 CPU JSON and shows the top 100 self
and top 100 inclusive function identities separately. Schema-2 and schema-3 reports
also include exact per-thread sampled stack totals and rankings; schema-3 adds
caller/callee edges, optional function-entry source locations and system NUMA
topology. Threads created during recording are included when they appear in the
recorded process/thread events. Per-thread analysis is offline and can add time
after recording. It is currently bounded to 128 target threads; exceeding that
limit leaves the process-wide report available but marks analysis incomplete.
Thread IDs, rather than thread names, are displayed.
Names are literal text; report paths never become executable commands. Reports are
bounded to 16 MiB, 10,000 function identities per ranking and 100,000 total
function rows across the report. Malformed counts, inconsistent self totals and
future schemas are rejected instead of silently changing the totals.

The recorder requests 8 MiB of trace buffers and samples an approximate 256 MiB
evidence-size guard every 250 ms, in addition to the duration guard. These are not
hard memory/disk quotas. A continuing target can grow its log after recording ends.
There are no automatic tool or symbol downloads. Only the local target PDB directory
is configured for symbol search; unrelated WPR sessions are not stopped.

Zero reported transport loss does not prove complete stack coverage. Inlining,
unresolved system symbols and optimized code limit attribution. Source locations
identify function starts only; sampled source-line heat, inline chains,
scheduler/wait analysis, thread-to-processor residency and hardware counters are
not provided. NUMA topology does not identify local or remote memory accesses.
Target state is observed when STOP is requested; its eventual exit is not inferred,
and exit 0 alone does not prove a correct workload result.

## Capture a Windows memory profile

Capture is explicit and available only in a trusted, local Windows workspace. It does not attach to
an existing process or change F5. The matching Forge CLI must support `forge memory` and
`--cancel-stdin`; older versions fail the capability check. Memory capture does not elevate Forge.
It does not need WPR/xperf; those are optional prerequisites for CPU capture only.

In VS Code settings, supply a literal target argument array and absolute local
paths. Set `forgeMetrics.forgePath` only to override the standard install:

```json
{
	"forgeMetrics.forgePath": "C:\\Tools\\forge.exe",
	"forgeMetrics.memoryProfileTarget": {
		"executable": "C:\\Work\\bin\\program.exe",
		"args": ["input with spaces.dat", "--quality", "20"],
		"cwd": "C:\\Work",
		"intervalMs": 50,
		"timeoutMs": 60000,
		"durationMs": 100
	}
}
```

Run **Forge Metrics: Capture Memory Monitor...** for private commit and working set, without a
debugger, ETW or symbols. Run **Forge Metrics: Capture Startup Allocation Window...** for heap
allocation stacks during a startup prefix, followed by memory monitoring to process exit. The
window action is intrusive: a debugger stays attached through exit and heap ETW can substantially
slow the target. It requires a matching adjacent local PDB; GUID/age is checked before launch.
It is not CPU function profiling or whole-run allocation accounting.

An explicit `forgeMetrics.forgePath` must be an absolute local path. Both explicit
and discovered executables undergo the same local-path and capability checks. The extension checks
`forge.exe memory --help` for `forge memory` usage, the requested mode and `--cancel-stdin`, then
invokes that subcommand with literal arguments. Forge's own PDB is not required for monitor/window;
the window requirement is the target executable's adjacent PDB.

Choose a report folder and confirm the executable, cwd and literal arguments. Shell text and
environment/workspace-variable interpolation are not supported. Interval is 10..10,000 ms;
monitor timeout is 100..3,600,000 ms; window duration is 10..1,000 ms with a 60-second target
deadline. Synchronous STOP/flush can extend the prefix beyond the requested duration.

Each capture uses new random filenames. Monitor produces JSON and a target log; window produces
ETL, a JSON sidecar and a target log. Completion opens the JSON in the existing viewer. Failure
reports remain in the chosen folder and usable partial reports open with a warning. Diagnostics
are bounded in the **Forge Capture** output channel. Existing files are never overwritten.

Cancel requests cooperative native cleanup and waits for Forge to exit. The owned target is
terminated; cancellation/disposal retains reports but does not automatically open them. Only that
PID is controlled: descendants are neither captured nor terminated. Setup, waits and ETW STOP can
delay cancellation. Forced Forge termination and OS cleanup failures are outside this contract.
Capture rejects SSH, WSL, virtual workspaces, UNC/device paths, symlink/noncanonical paths and
mapped paths that resolve outside a canonical drive. It is not a security sandbox against
concurrent path replacement. Saved-report viewing and ordinary live metrics remain separate.

## Saved memory profiles

Run **Forge Metrics: Open Memory Profile...** and select a saved JSON report produced by
`forge memory` in monitor, window, or launch mode. Historical `memoryProbe` reports still work:
the report schema is unchanged. The viewer accepts existing reports without a
schema version and reports with `schemaVersion: 1`. Future schema versions are rejected.
Reports remain local. This command does not start or attach to a process, capture ETW, open ETL,
download tools or symbols, change F5, or include a native executable.

The timeline shows process private commit and working set. Query details retain QPC frequency,
query duration and phase. Window shading spans observed trace-ready to STOP-return boundaries;
resume and STOP-request are separate markers. These are observation boundaries, not exact event
coverage. STOP flushing can extend the captured prefix. Sampled peaks are lower bounds; the last
query is not a final process-exit counter, and `preResume` is suspended rather than an initialized
baseline.

For window and launch reports, select **Traffic**, **Requests**, or **Live at window end** / **Live
at captured process end**. Traffic is cumulative requested heap bytes, including realloc requests;
requests are group request counts. Live is observed live bytes at the report's captured boundary,
not a leak claim. Group peaks are never summed into graph weights. Stack frames are displayed
root to allocation leaf. Zoom, breadcrumbs, literal name search and sortable stack hotspots operate
on the saved aggregate groups, not on CPU time or a selected timeline range. No thread-live
attribution is inferred. Optional source locations appear as text only; there is no source jump.

Monitor-only reports show the process timeline without invented allocation attribution. Incomplete
capture/accounting/monitoring, lost events, accounting gaps and missing symbols are shown prominently.
Unnamed frames retain module and offset; missing end-live fields disable that metric rather than
inventing zeros. Empty and single-query reports retain their limited scope.

The viewer rejects oversized or malformed input instead of silently truncating it: at most 16 MiB
of JSON and normalized message data, 10,000 groups, 128 frames per group, 60,000 total frames/tree
nodes, 100,000 monitor samples and 4,096 characters per displayed input string. Hotspots are paginated
without changing aggregate totals. Numbers outside JavaScript's safe nonnegative integer range are
rejected for byte/count/QPC fields.

## Live CPU and RAM graphs

Install Forge Process Metrics in VS Code and reload the window. Start a local **launch** debug
configuration with F5. The graph view opens immediately and begins updating when the debugger reports
the program's local process ID. If it says **waiting for PID**, click **Select process...** in the
view and choose the program; some debuggers do not provide a usable PID.

For a program started with **Run Task**, opt in with a direct process task in your project's
`.vscode/tasks.json`:

```json
{
	"version": "2.0.0",
	"tasks": [
		{
			"label": "Metrics: my program",
			"type": "process",
			"command": "${workspaceFolder}/bin/my-program",
			"windows": { "command": "${workspaceFolder}/bin/my-program.exe" }
		}
	]
}
```

Run **Tasks: Run Task** and select **Metrics: my program**. The graphs open when the program starts.
The `Metrics: ` label prefix opts the task in. Shell tasks, unmarked tasks, and tasks used as a
configured `preLaunchTask` are not monitored automatically; F5 monitors the debugged program instead.
Use `"type": "process"` with the actual program as `"command"`, not a shell or build script.

For a process started in a terminal or elsewhere, click **Process metrics** in the status bar or run
**Forge Metrics: Monitor Process...** from the Command Palette. Search by name or PID and select the
process. The status bar shows live CPU and RAM; click it to see up to 90 seconds of history. Use
**Select process...** in the history view to switch.

If the process isn't listed, choose **Enter PID...** in the picker and enter its process ID. You can
also run **Forge Metrics: Enter Process ID...** from the Command Palette. On Windows, find the PID in
Task Manager's **Details** tab; on Linux, use `ps`.

Simply starting a program in a terminal does not automatically select it.

### What the live graphs mean

- **CPU** is process CPU time over elapsed time. 100% means one fully busy logical core, so a
	multithreaded program can exceed 100%. The first CPU reading is `--` until a second sample arrives.
- **RAM** is resident memory (Windows working set or Linux RSS), not total allocations or a leak
	detector. Children, other processes, GPU memory, and other machines are not included.
- Samples update about once per second. Monitoring stops when the process exits or the window closes.
	The last graph stays visible after exit; you can select another process at any time.

The extension samples on the same machine as the VS Code workspace extension host. For SSH or WSL
workspaces, install it in that remote environment and choose a process running there. Debuggers that
do not report a local system PID cannot be followed automatically. macOS live sampling is not supported. No
metrics are sent to a service or downloaded from one.