# toolkit

`forge`: one executable of deterministic developer tools, for Windows and Linux. Nothing in it calls an
AI; the AI side of Forge is `harness/`.

## Shared JSON number handling

The shared parser and writer use C++ `std::from_chars` and `std::to_chars`, independent
of the numeric locale. Parsing requires a complete document and JSON number syntax.
Numbers must fit a finite `double`; overflow and nonzero values that underflow to zero
are rejected. Integer literals in signed 64-bit range retain their exact integer value,
even when the double approximation differs. The integer representation is optional:
`intOr(fallback)` returns the fallback outside signed 64-bit range; in-range fractional
values truncate toward zero.

The writer preserves fixed-decimal report formatting, rounding to the requested number
of places, including trailing zeros and negative zero. Negative precision means six
decimal places, matching the previous printf behavior. Signed and unsigned integer
output remains exact. Callers can also request shortest-round-trip double output,
including scientific notation; existing fixed-decimal callers are unchanged.
This does not make the parser a complete JSON conformance validator.

## Install and help

Each `v<major>.<minor>.<patch>` release holds a Windows x64 zip and a Linux x64 tar.xz: `forge` or
`forge.exe`, `LICENSE`, `THIRD-PARTY-NOTICES` (the licences of `english.txt` and `unicode.txt`,
compiled in), a README, and on Windows a copy of the pinned LLVM's `lib/clang/<major>/include` with the
`LICENSE.TXT` of clang, compiler-rt and openmp, whose headers it holds, read when no pinned LLVM is in
the toolchain cache, in one folder to unpack anywhere and put on `PATH` ([README](../README.md#download)).
`bash toolkit/package.sh`, run after `build.sh`, packs them (`build/package/forge-<version>-<platform>-x64`,
`<version>` as `forge --version` prints it); CI runs it on a tag push or `workflow_dispatch`, checks each
package on a runner with no LLVM, and opens a draft release for a `v<major>.<minor>.<patch>` tag. The
release also holds the VS Code extensions as CI packs and tests them, `forge-metrics.vsix` and
`forge-branch-review.vsix`, installed with `code --install-extension forge-metrics.vsix`
([README](../README.md#vs-code-extensions)). Each one's version, and the Claude Code plugin's, must
be the tag's number, or the release stops naming the file, so before tagging set `version` to it in
the `package.json` and `package-lock.json` (the top-level entry and `packages[""]`) of
`vscode/metrics` and `vscode/branch-review`, and in `harness/.claude-plugin/plugin.json`. To build instead, see [Build](#build), then put `toolkit/build` on `PATH`.

`forge help`, `forge --help`, and `forge -h` are equivalent: an index of every command
grouped by subject, one row each, within 80 columns. `forge <command> --help` gives that command's
forms, options, output and exit codes. `forge help options` lists the option names every command
shares (`-j`/`--jobs`, `--top`, `-ms` durations, `--apply`) and each retired name with its
replacement and the commands that had it; a retired name exits 2 with one line naming the
replacement. Help headings and command labels use color, and the
`(Windows)` tag of a Windows-only row is dimmed, only on terminals (including Git Bash);
captured/redirected help and all JSON/path data stay plain. `NO_COLOR=1` or `TERM=dumb` disables
help color.

`forge --version` prints the version embedded in the executable on PATH: Git's
description of the checkout it was built from, such as `forge 1a2b3c4-dirty` (the
abbreviated commit ID, and `-dirty` when tracked files differ; with a `vX.Y.Z` tag, the
distance from it, such as `forge v1.0.0-3-g1a2b3c4`). It writes one plain-text line to
stdout, nothing to stderr, and exits 0. Git is needed at build time, not to report a version.

## forge hardware (Windows)

```
forge hardware [section...] [--all] [--help]
forge hardware > hardware.json
forge hardware storage
forge hardware pci usb
forge hardware --all
```

Fast, unelevated Windows hardware investigation printed as one compact JSON document. Bare
`forge hardware` collects every fast section (~90 ms cold vs 2,259 ms for multi-class PowerShell
CIM and 3,594 ms for `systeminfo`) while preserving all original top-level keys (`cpu`,
`physicalCores`, `logicalProcessors`, `groups`, `packages`, `cores`, `numaNodes`, `caches`,
`memory`, `dxgi`, `cuda`) and adding `system`, `displays`, `storage`, `network`, `pci`, `usb`,
`power`, and `problems`. Pass one or more section names to emit only those sections, or `--all` to
also include `thermals` (~315 ms via PerfLib v2 `Thermal Zone Information`).

Sections:
- `system` — SMBIOS (`GetSystemFirmwareTable('RSMB')`) system/SKU/family, BIOS, baseboard, chassis,
  and `GetFirmwareType` (`uefi` / `bios`).
- `cpu` — CPUID brand/vendor/family/model/stepping and usable x86 instruction sets (with OS AVX/AVX-512
  state checks on the executing core), SMBIOS socket, per-CPU clocks and idle states
  (`CallNtPowerInformation`), plus top-level physical/logical counts, processor groups, packages,
  per-core affinity masks (hex strings scoped to their group), caches, and NUMA nodes.
- `memory` — `GlobalMemoryStatusEx` total/available physical RAM plus SMBIOS Type 16 memory array
  (slots, max capacity, ECC) and Type 17 per-DIMM specs (locator, bank, populated, size, DDR/LPDDR
  type, form factor, rated/configured MT/s, manufacturer, part number).
- `gpu` — DXGI 1.4 adapters (`software` flag, dedicated & shared memory, `IDXGIAdapter3` local/non-local
  VRAM budget and usage, LUID) and optional dynamically loaded `nvcuda.dll` CUDA devices (`dxgiIndex`
  LUID match and `TCC`/`WDDM`/`null` driver mode).
- `displays` — active `QueryDisplayConfig` outputs: resolution, preferred mode, rational refresh rate,
  output technology, EDID 3-letter manufacturer & product code, bits per channel, HDR support/enabled,
  and DXGI `adapterLuid`.
- `storage` — physical disks opened unelevated with `dwDesiredAccess = 0` (`IOCTL_STORAGE_QUERY_PROPERTY`,
  `IOCTL_DISK_GET_DRIVE_GEOMETRY_EX`, `IOCTL_DISK_GET_DRIVE_LAYOUT_EX`): bus type, model, firmware,
  serial, size, sector size, SSD/HDD seek penalty, TRIM, GPT/MBR partition layout, drive temperature
  and thresholds, 512-byte NVMe SMART / Health Information Log (page `0x02`: temperature, spare %,
  percentage used, data read/written bytes, power cycles/hours, unsafe shutdowns, media errors), and
  volumes mapped to physical disk numbers.
- `network` — non-loopback `GetAdaptersAddresses` interfaces (type, status, MAC, MTU, TX/RX link
  speed, IPv4/IPv6 CIDR, gateways, DNS) plus conditionally loaded `wlanapi.dll` Wi-Fi radio info
  (SSID, PHY `802.11a`..`802.11be`, signal %, RX/TX Kbps) when a Wi-Fi adapter is up.
- `pci` / `usb` — present PCI/PCIe and USB devices via `cfgmgr32` + direct `HKLM\...\Enum` registry
  reads (avoiding DriverStore INF loading), with parsed vendor/device/product IDs, class, driver
  version, location, PCIe current/max link generation & width, and Device Manager `problemCode`.
- `power` — AC status, active power plan (`PowerGetActiveScheme`), charge %, and smart battery health
  (`IOCTL_BATTERY_*`: design vs full capacity mWh, health %, cycle count, chemistry, voltage, live rate).
- `problems` — count of all present PnP devices and any device with a non-zero `problemCode`.
- `thermals` — ACPI thermal zones via PerfLib v2 (`Thermal Zone Information`, 0.1 K resolution,
  passive throttle limit %, throttle reasons); excluded from default unless `thermals` or `--all` is passed.

Every section includes a `"status"` string so partial or unavailable APIs fail visibly rather than
silently returning empty arrays. Windows-only; writes no files; exits 0 on success, 1 on runtime
error or unsupported platform, and 2 on invalid arguments.

### forge hardware measure

```
forge hardware measure [--quick] [--text] [--out FILE]
```

Measures the constants other analyses need on the machine it runs on and prints them as one compact
`forge-machine-1` JSON object (`--text`: a table; `--out FILE`: also write the JSON). x86-64 only;
unlike the sections above it needs nothing Windows-specific (Linux branches: CPU list through
`sched_getaffinity`, pinning through `pthread_setaffinity_np`, caches from `/sys/devices/system/cpu/cpu0/cache`;
unverified, CI builds them but nothing has run them). Run it with the machine otherwise idle: a few
seconds, 5 interleaved repetitions of each measurement, the minimum kept; `--quick` (2 repetitions,
under a second) is for tests.

- `clock.cyclesPerSecond`: a chain of dependent 64-bit adds, taken as 1 cycle each (Intel optimization
  manual and uops.info list `ADD r64, r64` at latency 1). Timestamp ticks are not core cycles under
  turbo, so every cycle count converts seconds with a clock measured in the same phase.
- `ops["<class>.<width>"]`: `latency` from one dependent chain, `perCycle` from 12 independent chains;
  classes `fadd fmul fma fdiv iadd imul`, widths `scalar` (double, 64-bit integer), `v128`, `v256`
  (four doubles; `iadd` is `paddq`, `imul` is `pmuludq`, 32 x 32 to 64 bit). Kernels are compiled twice
  with a function target attribute (x86-64 baseline; `avx2,fma`) and chosen from CPUID and XGETBV. A
  CPU without AVX2 and FMA, or an OS that does not save YMM state, gets no `fma.*` and no `*.v256` keys.
  An empty GNU `asm volatile` with a register operand after each step stops the compiler folding or
  reassociating the chains (clang-cl accepts it; the compiled listing shows `addsd` / `vdivpd` etc.
  with no extra instruction between the empty `#APP`/`#NO_APP` pairs; `fdiv` uses `c / x` so the
  operands stay full-mantissa).
- `issue.perCycle`: the instructions the core issues per cycle, from a loop of 64-bit adds to four
  registers alternating with 4-byte NOPs (`nopl`), which take an issue slot and no execution port:
  192 an iteration, and the loop's `dec` and `jnz` as one slot (macro-fusion). On an i5-1035G4, 96
  adds alone ran 3.93 a cycle, the integer units' rate (it has 4), and 96 NOPs, 96 zero idioms
  (`xor` of a register with itself), this mix, and adds with loads each ran 4.95 (the loop's own
  instructions not counted), so the mix measures the issue width, not a port. Three full runs there
  gave 4.99, 4.96 and 5.03.
- `caches[]` and `load`: load-to-use latency is a pointer chase whose buffer spans at most half the
  level, at the largest curve size that does and is above the next smaller level (why: after the
  table below). That size, the bytes the chase reads, is the level's chase size, `chaseBytes` (the
  `--text` column `chase bytes`; files written before it lack it and still read).
  `load.latencyCycles` repeats the first data cache's latency for readers of the file;
  `forge opt --machine` takes it from `caches`. Below 1 MiB the
  chase is one random cycle through every 64-byte line (Sattolo's algorithm; a test walks the
  cycle). From 1 MiB up it is a page-local walk: pages in random order, each page finished before the
  next, one random line from each 128-byte pair in random order (the adjacent-line prefetcher fetches
  the other line of a pair, so none of its fetches is used; the buffer spans twice its footprint, so
  the footprint is at most a quarter of the level: 1482752 bytes for a 6 MiB L3). The
  page-local figures therefore leave out address translation, the full random ones include it (A/B
  below). Read bandwidth is sequential 256-bit (128-bit without AVX2) loads with 8 accumulators over
  the first `chaseBytes` of the chase's buffer.
  `writeBytesPerCycle`, for the first data cache only, is sequential stores of one value at the same
  width, over a buffer of its own of the size the read probe uses (the read probe's buffer holds a
  chase). On the i5-1035G4 five full runs gave 58.8 to 63.4 bytes a cycle, and the level's spread,
  the worst of its three measurements, 11.7 to 85.0%, against 12.5 and 15.6% in two runs without the
  store probe: the minimum holds, the slowest repetition varies. Instruction caches are listed
  without measured fields. Curve buffers are alive together, and from 1 MiB each spans twice its
  footprint, so they take 7 to 8 times the top footprint (computed from the sizes: 872 MiB for a
  128 MiB top, 200 MiB for the i5-1035G4's 24 MiB; a `--quick` run there peaked at 203 MiB of
  private bytes, and at 883 MiB in a temporary build whose cache table had a 480 MiB last level); the
  top footprint is therefore the smaller of 4 times the last level and 128 MiB.
- `memory`: the full random cycle over a buffer 16 times the last level, 256 MiB at most. Under twice
  the last level most loads would hit it, so a last level over 128 MiB (some of GitHub's Linux runners
  report 480 MiB for cpu0) leaves `memory` out: `unmeasured.memory` gives the reason, stderr gives the
  same, every other value is measured and the exit code is 0. Each level's chase size follows the
  rule above (a 480 MiB last level is chased at 90.5 MiB, spanning 181 MiB). It includes 4 KiB page
  walks, and about 6% of the loads can still hit the last level. It is not page-local: the same walk
  gave 63 to 68 ns against 154 to 169 ns for full random, a gap too large to tell address translation
  from a prefetcher or DRAM row hits, so the figure that cannot be a prefetcher hit is kept. Bandwidth
  is one thread.
- `coreToCore`: two threads pinned to logical processors i and j pass one atomic counter in its own
  cache line back and forth; one-way ns is elapsed over twice the round trips. The two directions are
  not told apart, so the matrix is symmetric by construction; the diagonal is 0 (same processor). Only
  the current processor group is measured on Windows.
- `--help` lists the options. Exit 0, 1 on a measurement error, 2 on invalid arguments.

Page-local against full random latency (cycles), i5-1035G4, Windows 11, other builds running, both
patterns interleaved in one run, the minimum of 5 rounds, footprint equal; three runs shown as
run 1 / 2 / 3 (verified, ran it):

| footprint | full random | page-local |
|---|---|---|
| 4 KiB | 5.04 / 4.62 / 4.87 | 4.79 / 4.78 / 4.99 |
| 32 KiB | 5.23 / 4.72 / 5.08 | 5.14 / 5.15 / 5.37 |
| 64 KiB | 14.4 / 13.9 / 14.1 | 12.7 / 13.1 / 14.5 |
| 128 KiB | 16.2 / 14.2 / 15.0 | 14.7 / 15.5 / 17.5 |
| 256 KiB | 16.5 / 16.2 / 15.8 | 18.2 / 18.8 / 25.0 |
| 2 MiB | 200 / 152 / 178 | 125 / 117 / 125 |
| 8 MiB | 223 / 212 / 239 | 125 / 124 / 125 |
| 24 MiB | 253 / 243 / 256 | 130 / 121 / 133 |
| memory (96 MiB), ns | 154 / 161 / 169 | 63 / 68 / 68 |

Up to 128 KiB the two agree within the change from run to run, so a TLB cost at 256 KiB (64 pages, the
size of the L1 data TLB) is not visible; at 256 KiB page-local is higher in all three runs. From
2 MiB page-local is 1.5 to 2 times lower. That the gap is address translation is reasoned (nothing
else differs but the page order), not isolated; the 1 MiB switch is a value from this machine.

Why a chase spans at most half its level. Physical pages land in a physically indexed cache's sets
at random, so a buffer filling a fraction f of a W-way cache puts a roughly Poisson number of lines,
mean fW, in each set (reasoned). A set given more than W lines evicts the walk's own lines every
pass, and under LRU every line in it misses. At f = 1 that is 42.4% of the sets of a 12-way cache
(53.8% of the lines) and 43.4% of a 16-way one (53.3%); at f = 1/2 it is 0.88% and 0.37% (2.0% and
0.82% of the lines), from the Poisson tails (computed). The span, not the footprint, bounds what the
walk can hold: its own lines and the other line of each pair that an adjacent-line prefetcher
fetches. On the i5-1035G4 one pass over one line of each pair in a 64 KiB footprint left the other
lines at 31 to 35 cycles against 124 to 127 cold, so there the walk fills its whole span. Cycles per
load on warm passes of the page-local walk at the L3 size the rule before this one chose (a footprint
of about half the level, spanning about all of it: 94% of the i5-1035G4's L3, 100% of the Ryzen's)
and at half that footprint, each run the minimum of 5 interleaved rounds (the i5-1035G4 rows
verified, ran it; the Ryzen row measured on that machine):

| machine, load | runs | span about the level | span about half |
|---|---|---|---|
| i5-1035G4 (6 MiB L3), below 50% busy | 18 | 127 (median) | 61 (median) |
| i5-1035G4, 90% busy or more | 91 | 132 (median) | 129 (median) |
| Ryzen AI MAX+ PRO 395 (32 MiB L3 a CCD), a GPU training job running | 5 | 241 to 257 | 39 to 83 |

With the other cores busy the i5-1035G4's walk is evicted at either span. On the Ryzen the other
line of a pair was not fetched (two L2-sized probes read slower after the pass than cold), so its
footprint, not its span, filled half the L3 and the Poisson argument does not explain the 241 to
257 (open); half the span still read 3 to 6 times lower there. `forge hardware measure` itself on
the Ryzen, 5 pairs of runs before and after this rule, interleaved, at 1.91 GHz with the training
job running (measured on that machine): the L3 latency fell from a median of 206.7 cycles (190.5 to
259.3) to 60.4 (57.2 to 66.5), inside the 39 to 83 above, and its range from run to run from 68.8 to
9.3 cycles; L1 (4.00 cycles), L2 (15.78), memory (221 to 223 ns) and the clock did not change.

Run on the i5-1035G4 while other builds used 4 of its 8 logical processors (CPU 56 to 85% busy,
so not idle): 10.5 to 11.6 s for the whole run; verified. Latency in cycles against published Ice
Lake figures: `fadd`/`fmul`/`fma` 4.0 to 4.4 (4), `fdiv` 13.8 to 14.9 (13 to 15), `iadd` 1.0 (1),
`imul.scalar` 3.0 (3), `imul.v128/v256` 5.0 (`pmuludq` 5), L1 5.2 (5, AnandTech's Ice Lake preview),
L2 16.5 to 19 (13, same source; spread over 100% at that size), L3 127 cycles page-local over a
buffer spanning 94% of the L3 (the size chosen before the half-span rule above), 180 to 204 full
random (30 to 36, same source; at 90% busy or more other cores evict the walk at either span, as the
table above shows). `fma.v256` reads
4.3 to 5.0 where 4 is published. Hypothesis tested: a lower clock under 256-bit FMA. Probe: run the
`fma.v256` latency kernel (or the scalar one, or nothing) for 3 ms, then time the add chain at once,
20 times each, interleaved. The add step after `fma.v256`, after scalar FMA and after nothing was the
the same to within 0.3 ps in each of three runs (303.9, 304.0, 303.7 ps; 417.7 all three; 501.4, 501.4, 501.3),
while the `fma.v256` step was 4.28, 4.71 and 4.41 cycles at that clock against 4.02, 4.02 and 4.04 for
scalar FMA. Refuted for a frequency drop inside the hysteresis window; the extra latency of the
256-bit FMA chain is real on this machine and its cause is open. Cycle counts are counted at the
clock the add chain measured. The clock read 3.1 GHz in one run and 1.9 GHz in another under the
same load, so absolute ns and cycle counts from a loaded machine are loose. Throughput: 2 per cycle
for `fadd`/`fmul`/`fma` at every width (2 ports), 4 for scalar `iadd` and 3 for vector `iadd`,
`fdiv.v256` 0.12 (one every 8 cycles), `fdiv.v128` 0.24. Core to core: logical processors 2k and 2k+1
(SMT siblings) 27 to 48 ns, all other pairs 95 to 240 ns.

## forge ps (Windows)

Fast Windows process list, inspection, process manager, wait, and interactive terminal view.
Designed for both humans and AI agents: listing, wait, and actions write one compact JSON document
to stdout via `JsonWriter`, with errors and preview notes on stderr.

```
forge ps [list options]
forge ps wait <pid...> [--timeout-ms <ms>] [--create-time <ticks>]
forge ps kill <pid...> | --name <substr> | --port <port>
              [--tree] [--graceful] [--force] [--timeout-ms <ms>]
              [--create-time <ticks>] [--apply]
forge ps suspend|resume <pid...> | --name <substr> | --port <port> [--tree] [--create-time <ticks>] [--apply]
forge ps priority <pid...> | --name <substr> | --port <port> <class> [--tree] [--create-time <ticks>] [--apply]
forge ps top [--interval-ms <ms>] [--sort <field>] [--asc|--desc] [--name <substr>] [--port <port>] [--tree]
             [--once] [--width <cols>] [--height <rows>]
```

Mechanism: one `NtQuerySystemInformation(SystemProcessInformation)` call reads every process's
kernel counters (PID, PPID, name, thread/handle counts, session, base priority, `createTime`,
CPU times, cycle time, working set, private working set, commit, virtual size, page faults, I/O
counters, and per-thread suspended state) without opening handles, so even inaccessible system
processes remain visible (`"accessDenied":true`, handle-only fields `null`). `GetExtendedTcpTable`
and `GetExtendedUdpTable` (IPv4 + IPv6) attach listening TCP and bound UDP ports plus established
TCP counts to every PID. Accessible processes add executable path, command line (via
`ProcessCommandLineInformation`, requiring only `PROCESS_QUERY_LIMITED_INFORMATION`), priority
class, and SID-cached owner/elevation/integrity. `--cwd` opts into `PROCESS_VM_READ` to read
current working directories for native 64-bit processes (WOW64 32-bit processes stay `null`);
`--fast` skips per-process handles completely.

List filters and options: `--pid <id[,id...]>`, `--name <substr>` (name or exe), `--cmd <substr>`,
`--port <1..65535>`, `--listening`, `--user <substr>`, `--parent <pid>`, `--descendants <pid>`,
`--ancestors <pid>`, `--state <running|suspended>`, `--tree` (DFS forest with `treeDepth` and
`children[]`, guarding parent links with `parent.createTime <= child.createTime`), `--sort
<cpu|mem|commit|io|threads|handles|pid|name|start>`, `--asc`/`--desc`, `--top <N>`, and `--sample-ms
<10..60000>` (`cpuPercent = ((deltaKernelNs + deltaUserNs) / (deltaWallNs * logicalProcessors)) *
100`; PID 0 idle ticks are excluded from `cpuPercent` and reported in `summary.systemCpuPercent`).

Action safety: PID 0, PID 4, `forge` itself, and `forge`'s ancestors are always refused
(`"status":"refused"`). `kill`, `suspend`, `resume` and `priority` only preview unless `--apply` is
given, for one PID as for a `--name`/`--port` match: each target is reported with
`"status":"would_act"` (or why it would be refused), `"dryRun":true`, exit 0, and nothing is done.
`--create-time
<ticks>` verifies creation time right before acting and refuses recycled PIDs (`"pid_reused"`).
Default `kill` posts `WM_CLOSE` to top-level windows and waits `--timeout-ms` (default 3000);
headless processes report `"no_window"` unless `--force` is passed. `kill --tree --force` suspends
the subtree root-to-leaves (best effort) before terminating leaves-to-root.

`forge ps top` renders an ANSI VT live view (alternate screen, restored on exit/Ctrl-C) with
`j`/`k`/arrows, `c`/`m`/`i`/`p`/`n` sort, `r` reverse, `t` tree, `/` live filter, `Enter` detail
drawer (with on-demand CWD), `Space` pause, `+`/`-` interval, and confirmed `K`/`S`/`P` actions
sharing the CLI safety rules. `--once` renders one frame and exits 0.

Benchmark (i5-1035G4, Windows 11 26200, unelevated, 243–250 processes, 5 interleaved rounds,
minima, 2026-11-25): `forge ps --fast` 43.0 ms, `forge ps` 52.5 ms, `forge ps --cwd` 55.3 ms,
against Git Bash `ps -W` 59.0 ms, PowerShell `Get-Process` 479.0 ms, `tasklist /fo csv` 517.0 ms,
PowerShell `Get-CimInstance Win32_Process` 676.2 ms, and `tasklist /v /fo csv` 20,682 ms (`wmic` is
absent on Windows 11 26200). On Linux, `forge ps` exits 1 with a named error; its pure logic is
compiled and tested on both platforms (`bash toolkit/build.sh --ps`).

## forge locks

Cross-platform unelevated file and build-directory lock inspector with guarded `--kill`:

```
forge locks <path>... [--kill [--force] [--graceful] [--timeout-ms <ms>] [--apply]] [--text]
```

Mechanism: on Windows, combines `PsSnapshot` (`exe` and `cwd` prefix matching),
`NtQueryInformationFile(FileProcessIdsUsingFileInformation)` (kernel handle-table lookup on files
and directory handles), and batched Windows Restart Manager (`RmStartSession` / `RmRegisterResources`
/ `RmGetList`) so exclusive `dwShareMode = 0` locks, shared handles, memory-mapped DLL/EXE images,
and terminals `cd`'d into a directory are all reported without Administrator elevation. On Linux,
scans `/proc/<pid>/{exe,cwd,fd,maps}` by `(st_dev, st_ino)` and directory prefix.

Holders are deduplicated by `(pid, createTime)` with merged `reasons` (`cwd`, `handle`, `image`,
`mapped`) and `lockedPaths`. `--kill` shares `forge ps kill`'s exact safety invariants: PID 0, PID 4,
`forge` itself, and `forge`'s ancestor chain are always refused (`"status":"refused"`); without
`--apply`, `--kill` only reports the holders it would target (`"would_act"`, exit 0); and `createTime`
is verified right before signaling to prevent PID-reuse kills.

Exit 0 on success (including unlocked paths, which emit `"locked":false`), 1 on missing path or kill
failure, and 2 on invalid arguments. Benchmark (i5-1035G4,
Windows 11 26200, unelevated, 5 cold-spawn rounds, minima, 2026-12-01): single file 142.9 ms;
740-file `toolkit/build` directory 234.8 ms. Test selectors: `bash toolkit/build.sh --locks` and
`--ps`.

## forge json

Fast cross-platform JSON query, structure summary, formatting, validation, semantic diff, and
atomic surgical edits. Reuses Forge's shared RFC 8259 parser (`parseJsonDetailed` with line/column
diagnostics and exact numeric lexeme preservation via `numRaw`), `JsonWriter`, `MappedFile`, and
atomic `replaceFileContents`.

```
forge json shape   [file|-] [--depth N] [--max-keys N] [--pretty]
forge json get     <path> [file|-] [--raw] [--pretty] [--top N] [--count] [--first]
forge json pretty  [file|-] [--indent N] [--sort-keys] [--in-place]
forge json compact [file|-] [--sort-keys] [--in-place]
forge json check   [file...]
forge json diff    <fileA> <fileB> [--top N] [--pretty]
forge json set     <path> <value> [file|-] [--raw] [--pretty] [--in-place]
forge json del     <path> [file|-] [--pretty] [--in-place]
```

Input: pass a file path, `"-"` for stdin, or omit the file when stdin is piped/redirected. Omitting
the file on an interactive terminal fails immediately with exit 2 instead of blocking.

Path grammar (shared by `get`, `set`, `del`): root `.`, field `.foo` or bracket string `.["a.b"]` /
`["a b"]`, positive/negative array index `[0]` / `[-1]`, and `[-]` (append, final segment of `set`
only). Read-only `get` also supports wildcards (`[]`, `.*`), slices (`[start:end]`), and object
array filters (`[?field]` for truthy presence, or `[?field op value]` with `==`, `!=`, `<`, `<=`,
`>`, `>=`, `~=` case-insensitive substring; `field` may be dotted, `value` may be a JSON literal or
bare string token). Duplicate object keys use last-write semantics.

- `shape` summarizes nested objects and arrays (default `--depth 4`, `--max-keys 32`, adding
  `"omittedKeys"` when truncated and merging array element schemas into unions such as `"string|null"`).
- `get` emits one value for concrete paths or a JSON array for multi-match paths (`--top N` wraps
  multi-match JSON output in `{"totalMatches":M,"truncated":bool,"matches":[...]}` so capped lists
  never look complete; `--raw` prints strings unquoted, one per line).
- `pretty` / `compact` preserve exact numeric lexemes (`1.5`, `1.0`, `1e20`, `18446744073709551615`),
  support recursive `--sort-keys`, and write atomically with `--in-place` (real file paths only).
- `check` validates one or more files (or stdin), writing `<source>:<line>:<col>: <error>` to stderr
  and a summary JSON object to stdout; exits 0 if all valid, 1 if any invalid.
- `diff` compares semantics ignoring formatting and object key order (including exact 64-bit integer
  comparison), emits `{"equal":bool,"totalChanges":N,"truncated":bool,"changes":[...]}`, and exits 0
  if equal, 1 if different, 2 on error.
- `set` / `del` reject wildcards/slices/filters by name (exit 2) and write atomically with `--in-place`.

Benchmark (i5-1035G4, Windows 11 26200, 5 interleaved rounds, minima, cold spawn, 2026-11-26) on
live `forge hardware --all` (`hw.json`, 19,471 B) and `forge ps` (`ps.json`, 228,793 B):
`forge json get` nested path 23.5 ms vs PowerShell `ConvertFrom-Json` 438.3 ms (**18.7×**);
`forge json get` filter+project 24.6 ms vs PowerShell 569.3 ms (**23.1×**); `forge json pretty`
37.2 ms vs PowerShell `ConvertTo-Json -Depth 10` 592.3 ms (**15.9×**); `forge json shape` 30.6 ms;
`forge json check` 31.1 ms; `forge json diff` 36.3 ms. Test selector: `bash toolkit/build.sh --json`.

## forge plan

Cross-platform DAG validation, topological waves, critical-path method (CPM), plan diffs, exact
Dinic min s–t cuts, resource-constrained scheduling (RCPSP with live `--pin`), discrete mode and
exact Fulkerson min-cost flow unit-step crashing optimization, and full `--pareto` frontier
enumeration. Emits one compact JSON object on stdout by default (pipe to `forge json pretty` if
indentation is desired), with `--text` tables/ASCII Gantt and `--mermaid` diagram options.

```
forge plan check    [--redundant] [--reduce] [--text] [file|-]
forge plan waves    [--done <id>...] [--reach <id>...] [--group <name>] [--text|--mermaid] [file|-]
forge plan critical [--top N] [--slip <id>:<+delta>...] [--blast-radius] [--reach <id>...] [--group <name>] [--text|--mermaid] [file|-]
forge plan diff     [--schedule] [-j|--jobs N] [--pin <id>:<start>...] [--text] <old-file|-> <new-file|->
forge plan cut      [--vertex|--edge] [--weight unit|duration|cost] [--from <id>...] [--to <id>...] [--include-endpoints] [--text|--mermaid] [file|-]
forge plan schedule [-j|--jobs N] [--deadline T] [--pin <id>:<start>...] [--exact-limit N] [--max-nodes N] [--reach <id>...] [--group <name>] [--width N] [--text|--mermaid] [file|-]
forge plan optimize (--deadline T | --budget B | --pareto [--deadline T] [--budget B] [--max-points N]) [--max-states N] [--max-nodes N] [--reach <id>...] [--emit-plan|--text] [file|-]
forge plan whatif   [-j|--jobs N] [--pin <id>:<start>...] [--trace <file>] [--scale <id>:<pct>...] [--set <id>:<dur>...] [--drop-lock <name>...] [--drop-edge <u->v>...] [--workers-to <N|unbounded>] [--sweep-workers <list>] [--top N] [--reach <id>...] [--text] [file|-]
forge plan run      [-j|--jobs N] [--keep-going] [--apply] [--trace <file>] [--json] [--state-dir <dir>] [--cache <dir>] [--cache-max-bytes N] [--reach <id>...] [file|-]
```

Schema & arithmetic: strict 64-bit integer durations, costs, workers, capacities, and paired
`minDuration`/`crashCostPerUnit` crashing bounds (decimals, exponents, duplicate JSON keys, unknown
keys outside `meta`, lock/uses conflicts, `modes` + crashing on the same task, and zero-duration
tasks holding locks/uses are rejected with exit 2); checked 128-bit intermediates report arithmetic
overflow with exit 1. All task-ID flags (`--done`, `--reach`, `--from`, `--to`, `--slip`, `--pin`)
are repeatable single-value flags. `--reach` restricts to the predecessor closure; `--group` is a
report-only filter on full-graph results.

- `check`: Tarjan SCCs with shortest directed cycle witnesses (`|SCC| <= 256`), bitset transitive
  reduction (auto `V <= 4096`, `--redundant` above), and `--reduce` to emit reduced plan JSON.
- `waves`: canonical lexicographic Kahn order, parallel waves, and `--done` ready frontier
  (enforcing predecessor closure).
- `critical`: exact CPM (`es/ef/ls/lf/slack`), saturating critical-path counts, structural and
  critical DAG dominator choke points, downstream `--blast-radius`, `--slip` sensitivity, and
  per-group rollups.
- `diff`: structural diff (`addedTasks`, `removedTasks`, `modifiedTasks`, `addedEdges`,
  `removedEdges`), CPM impact diff (`makespanDelta`, `costDelta`, `newlyCritical`,
  `noLongerCritical`, `startShifts`, `slackChanges`, `churnCount`), and optional constrained
  `scheduleDiff` (`--schedule`, `-j N`, `--pin` on `<new>`).
- `cut`: exact Dinic min s–t vertex/edge cuts with explicit unlimited arcs (distinct `"cut"`,
  `"disconnected"`, and `"unseparable"` statuses) and original-graph reachability partitions.
- `schedule`: `objectiveScope: "resource-constrained"`, event-based resource profiles (supporting
  `10^9` durations), zero-duration milestones, live `--pin <id>:<start>` task pinning with
  precedence/deadline/resource validation, unconstrained CPM fast path, Serial SGS (`sgs-best`,
  supporting intentional idle and pinned-deadline priority rules), and bounded exact
  active-schedule BnB (`exact-bnb`) with honest `optimal`/`feasible`/`infeasible`/`unknown` statuses.
- `optimize`: `objectiveScope: "precedence-only"`, exact Fulkerson primal-dual residual min-cost
  flow unit-step crashing (`mcf-crash`, supporting backward uncrashing arcs), exact activity-on-node
  Series–Parallel poset DP (`sp-dp`, `--max-states`), bounded exact branch-and-bound (`dtctp-bnb`,
  `--max-nodes`), `--pareto` time-vs-cost frontier (`--max-points` separate from search budgets),
  and `--emit-plan` for piping concrete plans into `forge plan schedule`.
- `whatif`: overlays optional measured task durations (`--trace <file>` JSON or JSONL), reconstructs
  the baseline `limitingChain` (distinguishing DAG `"dependency"`, `"resource"` lock handoffs,
  `"workers"` saturation, and `"pinned"` starts) and `idleWorkerTime`, replays explicit scenarios
  (`--scale`, `--set`, `--drop-lock`, `--drop-edge`, `--workers-to`), ranks tasks by halved/zeroed
  makespan saved while flagging `falseBottleneck: true` tasks whose optimization saves 0 wall time,
  ranks shared locks (`lockLeverage`), and sweeps worker counts (`workerSweep`; 32.2 ms on a 50-task
  locked DAG, i5-1035G4, Windows 11).
- `run`: executes each task's `"run": [argv...]` (no shell) in the plan file's directory (the
  working directory for a plan on stdin): at most `-j N` tasks at once (default `workers`, else the
  logical CPU count), `locks`/`uses`/`capacities` exactly as `schedule` models them, ready tasks
  started by least CPM latest start then id (so the order printed without `--apply` is the exact
  `-j 1` order). The CPM takes the declared durations or, when no task declares one, each task's
  duration in its last successful run (a task with none counts as the longest), so the longest
  compiles start first. A failure blocks its dependants and stops new starts unless `--keep-going`;
  a failed or timed-out task's log follows its status line on stderr. `"timeoutMs": N` kills the
  task's whole process tree (Job Object on Windows, process group on Linux) and reports `timeout`.
  With `"inputs"` and `"outputs"` (paths or globs, both or neither) a task is `skipped` when the
  FNV-1a hash of its argv, patterns, `depfile` and every matched input file's path and bytes equals
  the hash stored after its last successful run, every output pattern matches a file, and every
  file its depfile listed then still has the bytes recorded; an input pattern matching nothing
  fails the task. Each distinct file is read and hashed at most once per run. An input or depfile
  prerequisite modified after the task started, or after forge hashed it, may not be what the
  command read: the task reports `ok` but is not recorded (it runs again next time) and not stored
  in the cache. Modification times are compared on the coarse clock file systems stamp them with
  (`currentFileTimeTicks` in `forge.h`), and a task starts only once that clock is past forge's
  start and the end of every task that ended before it, so a write in the tick a task started in
  counts as a write while it ran. State and
  per-task logs (stdout+stderr) live in `<plan>.run/` (`--state-dir`). `--trace` writes observed ms
  durations as JSONL that `whatif --trace` reads; `--json` prints status, exitCode, durationMs,
  log and reason per task. Exit 3 when any task failed, timed out, was blocked or was not run.
  Killing forge (Task Manager, `forge ps kill`, Ctrl+C, closing the terminal) kills the running
  tasks and their descendants. Windows (verified): each task runs in a Job Object with
  `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` that only forge holds, so the kernel kills the tree when
  forge's handle closes however forge ends, `TerminateProcess` included; it nests inside a job
  forge already runs in (CI, VS Code terminals). Once a task exits on its own the limit is lifted,
  so a daemon it started survives, as before. Linux (verified by CI's test only): each task runs
  under a small supervisor, a forked copy of forge that leads a new process group, asks for
  `prctl(PR_SET_PDEATHSIG, SIGTERM)`, runs the task inside the group and exits with its status.
  When forge dies, even by SIGKILL, the kernel sends the supervisor SIGTERM and its handler SIGKILLs
  the group: the task and every descendant that stayed in it (one that calls `setsid` or `setpgid`
  leaves). `PDEATHSIG` alone would reach only the direct child: it is not inherited. forge's
  SIGTERM, SIGHUP and SIGINT handlers also SIGKILL every task group. `PDEATHSIG` fires when the
  forking thread exits, and forge keeps that thread alive until the task is reaped.
  Tasks without `run` are no-ops; every other subcommand ignores these fields.
  - `"depfile": "path"` (needs inputs and outputs) is the Make-format dependency file the command
    writes, such as clang's `-MD -MF path`. After a successful run forge reads it (escaped spaces
    and `#`, `\` line continuations, `$$`, Windows drive letters, CRLF), records each prerequisite
    with its content hash, relative to the plan's directory when under it, and deletes the file, as
    ninja does. A missing or malformed depfile, or one naming a file that does not exist, fails the
    task. As with make and ninja, a new header that would shadow a recorded one goes unnoticed.
  - `--cache <dir>` shares task outputs between every plan that names the directory. A task with
    inputs and outputs that is not skipped looks its content key up there; the key never holds the
    plan's directory, so two checkouts with the same files share entries. An entry whose recorded
    depfile prerequisites all have their current bytes is copied into place, each file checked
    against its stored hash, and the task reports `restored`: a success, recorded in the state, so
    the next run skips it without the store. After a successful run the outputs are stored in a
    temporary directory renamed into place as `<dir>/<key>/<variant>/` (the outputs and
    `entry.json`), so an interrupted run never leaves a partial entry, and an entry is never changed
    afterwards, so no lost update can cause a wrong hit. Restored files keep their stored
    modification time. While the store holds more than `--cache-max-bytes`, the entries least
    recently stored or restored are deleted. The default, 2 GiB, is about seven of Forge's own
    builds: one build's 94 entries take 307 MB, 304.5 MB of objects with `/Z7` debug information
    and 2.5 MB of `entry.json` (Windows, clang-cl 23.1.1, measured 2026-12-10). Seven is a judgment
    of how many source states a machine's worktrees reuse, not a measurement.
    `"cache": false` keeps a task out, for outputs that record where they were made; so does an
    output outside the plan's directory.

Benchmark (Windows 11, 5 cold-spawn rounds, minima, 2026-11-28): 10,000-task sparse DAG `check`
59.9 ms / `waves` 64.9 ms / `critical` 73.7 ms; 1,000-task dense DAG (10k edges + bitset reduction/
blast-radius) `check` 28.8 ms / `critical` 31.4 ms / `cut --vertex` 31.9 ms; 5,000-task constrained
schedule (`10^9` durations, 8 workers, locks, GPU capacity) 49.7 ms; 500-task 25-stage biclique
SP-DP `optimize` 33.1 ms. Test selector: `bash toolkit/build.sh --plan`.

## forge deps / forge impact

Cross-platform polyglot source-level dependency graph (`forge deps`) and change blast-radius
analyzer (`forge impact`). Distinct from `forge inspect` (which reads compiled PE/ELF binaries),
`deps` and `impact` scan C/C++ `#include` trees (reading `compile_commands.json` include flags and
`-I` paths), JS/TS imports (`import`, `export ... from`, `require`, dynamic `import()`, reading
`tsconfig.json`/`jsconfig.json` `baseUrl` and `paths`), and Python imports (`import`, `from ...
import`, relative package imports, `src/` and `--python-path`). Emits compact JSON on stdout by
default, with `--text`, `--mermaid`, and strict `forge plan`-compatible `--emit-plan`.

```
forge deps   [--root DIR] [--lang cpp|js|ts|python]... [--of PATH]... [--rdeps-of PATH]... [--depth N] [-I DIR]... [--python-path DIR]... [--compile-commands FILE|--no-compile-commands] [--tsconfig FILE] [--exclude GLOB]... [--test-glob GLOB]... [--no-ignore] [--cycles] [--fail-on-cycle] [--locks] [--emit-plan] [--dsm] [--svg FILE] [--group-by file|dir] [--direction bottom-up|top-down] [--lock-shared] [--strict-acyclic] [-j|--jobs N] [--text|--mermaid] [root]
forge impact [--root DIR] [--diff | --base REV | --stdin | PATH...] [--depth N] [--top N] [--lang ...] [-I DIR]... [--python-path DIR]... [--compile-commands FILE|--no-compile-commands] [--tsconfig FILE] [--exclude GLOB]... [--test-glob GLOB]... [--target-glob GLOB]... [--no-ignore] [--emit-plan] [--group-by file|dir] [--direction bottom-up|top-down] [--lock-shared] [--strict-acyclic] [-j|--jobs N] [--text|--mermaid]
```

- Respects nested `.gitignore` files (`.git` always skipped; `--no-ignore` disables `.gitignore`)
  and skips directory symlinks cleanly without looping. Output is thread-count invariant and sorted
  lexicographically by canonical `/`-separated root-relative path.
- Reports `external` imports, `unresolved` local imports (with file + line), and `dynamicImports`
  honestly; never drops unparseable or non-graph changed files (`outsideGraph` in `impact`).
- Iterative Tarjan SCC + exact shortest directed cycle witnesses (`|SCC| <= 256`), `--fail-on-cycle`
  (exit 1), `sharedFiles` fan-in analysis, and file-ownership `lockGroups`.
- `forge impact` defaults to `git status --porcelain=v1 -z -uall` (staged + unstaged + untracked)
  when no paths, `--base`, or `--stdin` are supplied; emits `directlyAffected`,
  `transitivelyAffected` (with `distance` and shortest `via` witness chain), `affectedTests`, and
  `affectedTargets`.
- `--emit-plan` collapses cyclic SCCs into single tasks (unless `--strict-acyclic`) and writes a
  valid `forge plan` JSON document that pipes directly into `forge plan check|waves|critical|schedule`.
- Benchmark (Windows 11, 5 cold-spawn rounds, minima, 2026-11-29, Forge repo 116 files): `forge deps`
  58.6 ms, `forge deps --emit-plan` 60.1 ms, `forge impact toolkit/forge.h` 59.9 ms,
  `forge impact --emit-plan toolkit/forge.h` 70.3 ms. Test selector: `bash toolkit/build.sh --deps`.

### Dependency-structure matrix: `--dsm`, `--svg FILE`

`forge deps --dsm` orders the graph's units (files, or directories with `--group-by dir`) as a
dependency-structure matrix: modules as blocks on the diagonal, dependencies before their
dependents, every wrong-way dependency listed with its cycle. The row depends on the column; a
dependency on a later unit is *upward* and lies above the diagonal. `--svg FILE` also draws the
matrix and implies `--dsm`.

How the order is found, and what is exact:

- **Spectrum.** Units are joined by an undirected edge weighted by the number of dependencies
  between them in either direction (a directory's dependencies on itself are left out). Per
  connected component, the normalized Laplacian L = I - D^-1/2 A D^-1/2 (A the weights, D the
  weighted degrees) has eigenvalues 0 = l_0 <= l_1 <= ... <= 2. Lanczos finds the smallest m = 16
  eigenpairs (`dsmEigenvalueCount`) with full reorthogonalization (modified Gram-Schmidt, run
  twice) against the exact null vector D^1/2 1, the pairs already found and the Lanczos basis;
  the tridiagonal matrix is solved by implicit QL with Wilkinson's shift, and start vectors come
  from SplitMix64 of a hash of each unit's name. A pair is accepted when its explicit residual
  ||L v - l v|| is at most tau = 1e-10 (`dsmResidualTolerance`), so an eigenvalue lies within tau
  of l (for symmetric L and unit v, the residual bounds the distance to the spectrum). Accepted
  pairs are locked and Lanczos restarts orthogonal to them until a run finds nothing below the
  16th value, which recovers each copy of a multiple eigenvalue: in Forge's largest file
  component (47 files) the 13 places after 0, 0.191 and 0.409 are all eigenvalue 1, whose
  multiplicity there is 41, found in 14 runs. That every copy is found rests on a random start
  vector having a component along each missing eigenvector, true with probability 1 and not
  proven; `complete` is true when the runs spanned the whole space, so every eigenvalue is known.
  The Lanczos vectors may take 512 MiB (`dsmLanczosBytes`); a component needing more is an error.
- **Blocks.** The Fiedler order sorts a component's units by y = D^-1/2 v_1 (the relaxed
  normalized-cut indicator of Shi and Malik), its sign chosen so that dependencies get the
  smaller entries, weighted by count; when l_2 - l_1 is within their residuals the Fiedler vector
  is not unique and `fiedlerUnique` is false. k is the number of eigenvalues below the largest
  gap among l_0..l_15, a gap within the four residual bounds of the largest tying with it and the
  smaller k winning (`dsmEigengapBlocks`). The Fiedler order is cut into k contiguous blocks of
  least normalized cut, the sum over blocks B of cut(B) / vol(B), exactly by dynamic programming
  over the end of the last block: O(k n^2) time and O(k n) memory for n units. A range of the
  Fiedler order need not hold the units on a path between two of its units, so these blocks' own
  graph (one depends on another when a unit of it does) can have cycles the units do not; each
  strongly connected set of blocks (`stronglyConnectedComponents`) is merged into one block. So a
  component has at most k blocks, and every cycle lies inside one.
- **Order.** The blocks go in topological order (`topologicalOrder`), dependencies first, and
  among those ready the one holding the earliest unit of the Fiedler order comes first. Inside a
  block the units go in topological order of their strongly connected components, the earliest
  in the Fiedler order first among those ready. Inside a strongly connected component (a cycle)
  the order minimizes the count of upward dependencies, a minimum weighted feedback arc set
  (NP-hard): exactly, by dynamic programming over subsets, when 2^s (s + e) <= 2^26 for s units
  and e dependencies among them (so s <= 20; at the limit, 20 headers with 44 includes, it adds
  0.29 s to the run); otherwise by the greedy of Eades, Lin and Smyth followed by single-unit
  moves to a local minimum, and the cycle says `"order": "heuristic"`. So no dependency between
  two blocks points upward, and inside a block only one within a cycle does. Components come
  largest first; units with no dependency to or from another unit (`isolated`) come last.

JSON: `summary` (units, dependencies, components, isolated, blocks, cycles, upward), `order`,
`components` (`k`, the eigengap's block count before merging; the `gap`, `fiedlerUnique`,
Lanczos `iterations` and `runs`, `complete`, the smallest eigenvalues with their residuals, its
block indices), `blocks` (`label`, `members`, `internal` and `external` dependency counts),
`cycles` (the strongly connected sets of two or more units: `order` exact or heuristic, `members`
in order, and the `upward` dependencies among them with counts; with `--group-by dir` each lists
its file pairs), and `isolated`.

SVG, no script: units in the matrix order on both axes; a red cell holds an upward dependency, a
blue one others, darker with log(1 + count); black boxes are blocks (named beside, counts as
tooltips), orange shading marks cycles.
Above 400 drawn units, runs of ceil(units / 400) consecutive units of one block share a row and a
column, so 2,000 units draw as 400 rows of 3 pixels; isolated units are left out.

Measured (i5-1035G4, 4 cores, Windows 11, clang-cl 23.1.1, 2026-12-09; time is the minimum of 5
interleaved runs while another build compiled on the machine; memory is the peak working set):

| input | units | dependencies | largest component | Lanczos steps / runs | k (gap), blocks | cycles / upward | time: `--dsm`, plain | memory: `--dsm`, plain |
|---|---|---|---|---|---|---|---|---|
| Forge, files | 138 | 117 | 47 | 19 / 14 | 3 (0.591), 3 | 0 / 0 | 185 ms, 184 ms | 11.3 MiB, 9.9 MiB |
| Forge, directories | 15 | 20 | 3 | 2 / 1 | 1 (1.000), 1 | 0 / 0 | 193 ms, 189 ms | 9.6 MiB, 11.5 MiB |
| nektar++ 5.0.3, files | 1,323 | 3,578 | 1,279 | 328 / 2 | 1 (0.034), 1 | 0 / 0 | 756 ms, 356 ms | 10.8 MiB, 9.7 MiB |
| nektar++ 5.0.3, directories | 121 | 2,151 | 116 | 124 / 2 | 1 (0.258), 1 | 4 / 38 | 397 ms, 407 ms | 7.2 MiB, 9.4 MiB |
| synthetic, 2,000 headers | 2,000 | 5,960 | 2,000 | 568 / 2 | 2 (0.134), 1 | 2 / 5 | 1,982 ms, 208 ms | 16.3 MiB, 9.5 MiB |

The synthetic tree has 8 directories of 250 headers, each including 3 headers of its own layer
or the two below, plus 12 includes from a lower layer to a higher one; its picture draws 5 x 5
files per cell. Its two cycles, of 69 and 155 files, are ordered by the heuristic with 2 and 3
upward dependencies; 2 arc-disjoint cycles found in each bound the least possible from below, so
the first order is the best there is and the second at most 1 from it. Both cycles cross the cut
of the Fiedler order into the eigengap's two blocks (38 and 31 files, 1 and 154), so the two
merge into one. On nektar++ files, Lanczos takes 97% of the analysis's CPU samples and its
reorthogonalization 78% of those (`forge cpu --sample-child`). Against numpy's dense `eigh` the
eigenvalues found in the largest component agree to 1.7e-15 on all four inputs.

An independent check in Python, with its own Tarjan and numpy's `eigh`, finds on all five inputs
the same strongly connected sets, each consecutive and inside one block; no dependency between
two blocks, or between two sets, pointing upward; the listed upward dependencies exactly the
upward ones; and the blocks, then each block's sets, in a topological order that always places
the ready one with the smallest entry of numpy's Fiedler vector y, to within 6.1e-16 (either
sign where the balance that chooses it is rounding, at most 4.4e-15; one component of 5 files,
whose Fiedler vector is not unique, left out). Replaying the blocks, numpy's Fiedler order cut
by an independent normalized-cut DP with the tool's k and then merged gives the tool's blocks on
the synthetic tree and in Forge's file components but one. In that one, 20 of 28 files (the keys
fixtures) are fixed by a symmetry that swaps the other 8 in two groups of 4, so their entries of
y are 0 but for rounding (numpy: at most 1.6e-15 against 0.158 for the next), and rounding
orders them: the cuts among them give normalized cut 1.380 with numpy's rounding and 1.758 with
the tool's (k = 5 both).

What the spectrum finds on nektar++, whose libraries are layered LibUtilities < StdRegions <
SpatialDomains < LocalRegions < MultiRegions < SolverUtils < solvers:

- The order recovers the layering: the libraries' median positions come in exactly that order at
  both granularities. That is the topological order's doing; the spectrum only breaks its ties.
  No file dependency points from a lower layer to a higher one, and no upward dependency crosses
  layers: none between files, and the 38 between directories lie in 4 cycles among one library's
  subdirectories (LibUtilities 18, MultiRegions 13, SolverUtils 5, NekMeshUtils 2).
- The eigengap does not find the layers: the largest gap among the 16 smallest eigenvalues is the
  first (files: l_1 = 0.034, later gaps at most 0.013; directories: 0.258, later at most 0.078),
  so k = 1 and each component is one block.

Rejected: two ways to order blocks without merging them. Ordering the Fiedler order's blocks as
they are, a cycle among them broken like a cycle of units, left upward dependencies between
blocks outside every cycle of units: 1 on Forge's acyclic file graph (a test on the file it
tests, in another block), 47 between the synthetic tree's two blocks, and with 7 blocks on
nektar++ (`--blocks 7`, rejected below) 295 between files, which have no cycle, and 196 between
directories, 152 of them joining two different strongly connected sets. Cutting the dependency
order instead (the topological order with Fiedler ties, cut into k contiguous blocks of least
normalized cut) adds no upward dependency, but a cut may fall inside a cycle, and it costs
normalized cut where that order departs from the Fiedler order: 1.457 against 0.661 on Forge's
largest file component (k = 3 both; the test files split, testsClean.inc alone), 12.995 against
9.138 summed over Forge's eight file components (24 blocks against 22). For it: on the
synthetic tree it keeps two blocks, of 1,004 and 996 files with each cycle inside one
(normalized cut 0.246), where merging leaves one; on nektar++ files with 7 blocks it cut 0.914
against the Fiedler order's 1.067 before merging, as neither family of contiguous cuts contains
the other.

Rejected: a mirror order, taken when cheaper, measured with the dependency order cut into blocks
(rejected above), which cutting the Fiedler order made moot. It places each strongly connected
set as late as its dependents allow, the one last in the Fiedler order last, and replaced the
dependency order when its linear-arrangement cost was smaller: the sum over dependencies of
count times the distance between their units, which is the cut weight summed over every place
the order could be cut and does not depend on k. It was meant to move testsClean.inc, a block of
its own in Forge's largest file component, next to tests.cpp, its only dependent. It was cheaper
in no component of the five inputs (costs and cuts summed over components, the mirror forced by
a temporary switch):

| input | arrangement cost: dependency order, mirror | normalized cut: dependency order, mirror |
|---|---|---|
| Forge, files | 1,423, 1,431 | 12.995, 13.110 |
| Forge, directories | 21, 21 (the same order) | 0, 0 |
| nektar++ 5.0.3, files | 713,110, 999,463 | 0, 0 (one block) |
| nektar++ 5.0.3, directories | 69,341, 73,244 | 0, 0 (one block) |
| synthetic, 2,000 headers | 1,258,668, 1,484,899 | 0.246, 0.266 |

On Forge's largest file component the two orders were the same, so the lone block stayed. Its
cause was not which order: testsClean.inc and testsWatch.inc, each included only by tests.cpp,
have the smallest Fiedler entries (-0.489 both, then tests.cpp -0.396, every other file at least
0.017), so both orders put them first, and tests.cpp waits for forge.h, which lands between them
(positions 0, 1 and 3, forge.h 2). Cut into the eigengap's k = 3 blocks, the Fiedler order gives
38 files, these three test files and 6 around libclang.h (the blocks until the tests were split
into one file per source); the dependency order split the test block, and its least normalized
cut into three blocks put testsClean.inc alone.
Replayed against numpy's Fiedler vector, each mirror order was one to within 6.1e-16 (Forge's
files, nektar++ files and directories, the synthetic tree).

Rejected: a block-count option, `--blocks K`. The aim is the dependency structure without trial
and error, and a block count to try is trial and error. On nektar++, the one layered codebase
measured, 7 blocks did not recover its 7 layers: 34.7% of files (67.2% of directories) belonged
to their block's most common library, against 25.3% (35.3%) in one block, and the files' first
block kept 942 of the 1,279. The order recovers the layers without it (above).

Rejected: a co-change mode. A timeboxed spike weighted each pair of graph files changed in the
same commit by 1 / (s - 1) for a commit of s graph files, over Forge's 69 commits of 2026-11-30 to
2026-12-09. Of 1,077 co-changing pairs, 1,026 (95%, 80% of the weight) have no dependency path,
but every one changed together in 2 or more commits is explained by a test file, a shared
directory or stem, or a shared dependency; of the 53 dependencies with both ends changed, 2 never
changed together. Inconclusive: ten days of history, and most of Forge's `.cpp` files include
only `forge.h`, so two of them never have a dependency path and "no path" is the norm, not a
finding. No mode.

## forge sort

Cross-platform line sorter: sort, unique and frequency count over UTF-8 lines of files or stdin,
bytewise (locale-independent) order, rows into memory-mapped input, no per-line allocation.

```
forge sort [-n|-h|-V] [-i] [-r] [-s] [-u] [-t SEP] [-k F[,G][nhVri]]... [--top N] [--json] [-o FILE] [file...]
forge sort --freq [--top N] [--json] [file...]
```

`-n` exact decimal numbers (no floating point), `-h` human sizes (K..Y, 1024), `-V` version order,
`-i` ASCII case-insensitive, `-k` fields (GNU rules for blanks and modifiers), `-u` first line of each
key, `--freq` count identical lines, `--top N` first N results with an explicit `truncated: --top N of M`
note (JSON: `total`, `truncated`), `-o FILE` atomic in-place write (FILE may also be an input).
Unsupported GNU options (`-b -d -f -g -M -z`, `-k` character positions) are rejected with exit 2,
never approximated. No file on an interactive terminal fails with exit 2 instead of blocking. Exit
0 ok, 1 unreadable input/output, 2 bad arguments.

Agrees byte for byte with Git Bash `sort` (`LC_ALL=C`) on 42 of 42 cross-checks. Benchmark
(i5-1035G4, Windows 11, 7 interleaved rounds, minima, cold spawn, 2026-11-28; background load 6-10%):
60,000 paths sorted 84 ms vs Git Bash `sort` 91 ms, `sort.exe` 90 ms, PowerShell 7 `Sort-Object`
4,026 ms; `--freq --top 10` 76 ms vs PowerShell 7 `Group-Object` 2,633 ms. forge is not faster
than Git Bash `sort` for `-n` on 30,000 lines (67 vs 63 ms) and is slower on a 600,000-line file
(531 vs 325 ms; single-threaded). Test selector: `bash toolkit/build.sh --sort`.

## forge table

Streaming query and aggregation over JSONL, CSV (RFC 4180) and TSV records, from files or stdin,
for the log, transcript and dataset slicing otherwise done with inline Python, `jq` or
`ConvertFrom-Json`.

```
forge table [file... | -] [--format jsonl|csv|tsv] [--skip-bad] [--where <pred>]...
            [--select f1,f2] [--group-by f1,f2] [--count]
            [--sum|--min|--max|--mean|--p50|--p95 f1,f2] [--sort f[:desc],...] [--top N]
            [--json | --csv | --text [--width N]]
```

- Format from the extension (`.jsonl .ndjson .csv .tsv .tab`), `--format` to override; stdin is
  JSONL unless told otherwise. BOM and CRLF accepted; blank lines are not records.
- Fields: JSONL takes a `forge json` path without the leading dot (`a.b.c`, `a[0]`, `a[-1]`,
  `["key with spaces"]`, one value per field); CSV/TSV take a header name (a name the header
  lacks is exit 2).
- `--where` (repeatable, ANDed): `f=v` `f!=v` (numeric when both are numbers, else text),
  `f>n` `f>=n` `f<n` `f<=n` (a missing or non-numeric `f` does not match and is counted on
  stderr), `f~re` (`forge grep` regex on any line of the value), `f?` (present, not null or empty).
- Aggregates per `--group-by` group (one group without it), columns `count`, `sum(f)`, ...:
  a number is a JSON number or a string/cell holding one decimal number; anything else is left
  out and counted in `skipped(f)`. `--p50`/`--p95` are exact nearest-rank percentiles (the
  ceil(p/100*n)-th smallest). Groups keep first-seen order.
- `--sort` is stable: numbers by value before strings, strings bytewise, null and missing last
  in both directions. `--top N` without `--sort` stops reading after N rows.
- Output: JSONL by default (a JSONL record without `--select` passes through byte for byte), so
  `forge table` pipes into itself; `--json` one array, `--csv`, `--text` aligned table with cells
  cut at `--width` code points (default 40) with `…`.
- Malformed records (bad JSON, non-object, invalid UTF-8, broken CSV quoting, wrong field count)
  stop with `<file>:<line>: <reason>`, exit 1; `--skip-bad` counts them and reports the first.
- Memory: the longest record plus what is kept (groups and every number of a percentile field;
  2N rows for `--sort --top N`; all output rows for `--sort` or `--text` without `--top`).
  Single-threaded.

Exit 0 ok, 1 malformed input or read error, 2 bad arguments. Test selector:
`bash toolkit/build.sh --table`.

Measured (i5-1035G4, Windows 11, 2026-12-03, other builds running): counting 24,075 Claude Code
transcript records (19 files, 82.9 MB) by `type` gives the same 23 counts as a PowerShell 7.7
`ConvertFrom-Json` script, in 1,974 ms vs 11,500 ms (`forge bench`, 5 interleaved pairs, minima).
Peak working set stays flat with input size: `--group-by group --count --sum v --mean v --max v`
peaks at 9.07 MB on 23.6 MB (200,000 records, 1.10 s) and 9.08 MB on 236 MB (2,000,000 records,
10.7 s) (`forge memory --monitor`), about 5.5 us per 118-byte record. A `forge cpu --sample-child`
profile of that run puts 62% of samples in the shared JSON parser building each line's value,
14% in group-key formatting and 7% in UTF-8 validation.

## forge clean

Cross-platform streaming AI training data auditor and cleaner over memory-mapped or stdin
`jsonl`, `text`, and `csv` inputs.

```
forge clean [options] [file...]
```

Validates UTF-8 (drop or `--fix-utf8` U+FFFD repair), parses JSONL and checks `--require-field`,
normalizes whitespace (`--normalize-ws`), filters by length (`--min-chars`, `--max-chars`,
`--min-words`), symbol ratio (`--max-symbol-ratio`), 4-word/line repetition (`--max-rep-ratio`),
and `--drop-regex`. Scans for PII/secrets (`--pii off|redact|drop` for email, IPv4, `sk-`/`ghp_`/
`gho_`/`AKIA`/`xoxb-`/PEM headers), deduplicates via exact FNV-1a+splitmix64 or 64-hash MinHash LSH
with exact 5-char shingle Jaccard verification (`--dedup minhash` / `--near-dedup <0..1>`), and
checks train/eval contamination against `--eval <path>`. Writes surviving rows to `--out` (`-`
for stdout), dropped rows with reason codes to `--quarantine`, and a compact JSON audit summary
(`inputRecords`, `keptRecords`, `droppedRecords`, `approxTokensKept`, `contaminationHits`,
`reasons`, `lengthStats`). `--format <jsonl|text|csv>` sets the input format (default: auto-detect
or jsonl), `--text-field <name>` the JSONL field or CSV column that holds the text, and
`--eval-threshold <0..1>` the Jaccard threshold for `--eval` (default 0.85). Without `--apply` the
whole pipeline runs but no `--out` file or `--quarantine` is written (`--out -` still streams); `--json` prints the audit
summary and `--quiet` suppresses it. Exit 0 ok, 1 runtime/IO error, 2 bad arguments. Test selector:
`bash toolkit/build.sh --clean`.

## forge pack

Split JSONL records without separating members of the same group, pack by token count, or
do both in one run on Windows or Linux:

```text
forge pack --group document_id --ratios 80:10:10 clean.jsonl
forge pack --ctx 4096 --length-field token_count clean.jsonl
forge pack --group document_id --ctx 4096 --length-field token_count clean.jsonl > windows.jsonl
```

`--group` names a top-level ID field. Nonempty strings and signed 64-bit JSON integer
literals are supported; `1` and `"1"` are distinct. Decoded strings compare bytewise
(no case folding or Unicode normalization). Forge hashes `s:` plus the decoded string,
or `i:` plus the canonical decimal integer, with FNV-1a followed by SplitMix64, then
takes the result modulo 100. Groups stay in the same split when records are reordered
or added, for the same key and ratios.
`--ratios` takes three whole percentages summing to 100 (train:val:test, default
80:10:10). These are hash bucket shares, not guaranteed record counts: large groups can
skew the actual sizes. The guarantee applies to the provided ID, not to duplicates
under different IDs.

`--ctx` uses first-fit decreasing: largest records first, ties in input order, each
record placed in the earliest window with room. `--length-field` defaults to `tokens`.
Supply integer token counts from the target tokenizer, including any per-record separator
or formatting overhead. Sizes must be from 1 to `--ctx`; Forge does not tokenize, truncate,
concatenate, or insert padding. Combined mode packs each split separately.

Split-only output is JSONL `{"split":"train","record":{...}}` in input order. Packed
output is JSONL `{"tokens":3900,"padding":196,"records":[...]}` in window creation order,
with a `split` field and train/val/test order in combined mode. `padding` is unused
capacity. The source record JSON is preserved except for surrounding whitespace.

Input must be UTF-8 JSONL objects (one file or stdin; blank lines and an initial BOM are
accepted). Files are memory-mapped; piped input is held in memory. All records are
validated before output; missing, duplicate, or invalid selected fields produce a
source/line error. Exit 0 complete, 1 invalid/unreadable input,
2 bad arguments. Progress and totals go to stderr. Test selector: `bash toolkit/build.sh --pack`.

## forge watch

Cross-platform long HPC, training, and solver run monitor.

```
forge watch [options] [-- <cmd...>]
```

Monitors an existing PID (`--pid`, optional `--tree`), tails a log file (`--log`, handling
not-yet-created files, partial lines, and log rotation/truncation), or launches and monitors a
child command (`-- <cmd...>`). Polls CPU and RSS/working-set (Win32 `GetProcessTimes`/
`K32GetProcessMemoryInfo` on Windows; `/proc` on Linux), optional NVIDIA GPU stats (`--gpu` via
`nvidia-smi`), and optional Slurm job state (`--slurm` via `squeue`). Extracts built-in
training metrics (`step`, `epoch`, `loss`, `lr`, `grad_norm`, `tok/s`, `val_loss`) and custom
`--metric <name>=<pattern>` values; computes ETA (`--total-steps`); and raises structured alerts
for `NaN`/`Inf` (`nan_inf`), rolling-median metric spikes (`--spike-factor`), log/step stalls
(`--stall-timeout-ms`), RSS linear-regression leak slopes or thresholds (`--mem-leak-window`,
`--mem-warn-mb`), and fatal/OOM log patterns (`--detect-oom`, `--fail-pattern`). Writes JSONL
events to `--out` and/or stdout (`--json`), supports `--once` and `--on-alert <cmd>`, and exits
3 under `--strict` if any critical alert fired (0 ok, 1 runtime/IO error, 2 bad arguments). Test
selector: `bash toolkit/build.sh --watch`.

The final summary keeps the peak of each sampled metric with `atSec`, the seconds since the
watch started (JSON `peak` object, plus `samples`; non-JSON runs print one `forge watch: peak ...`
line, to stderr when a child command owns stdout). Peaks: working set `rssMb`, commit `privateMb`,
`processCount`, `cpuPct` (CPU time over the wall interval between samples, 100 = one core; needs two
samples), and with `--gpu` `gpuUtilizationPct`, `gpuMemoryUsedMb`, `gpuTemperatureC` (max over GPUs) and,
for the watched processes, `gpuDedicatedMb`, `gpuSharedMb`.
Each entry has `source`. `os` is the exact peak the OS keeps for the watched process, so it also
catches spikes between samples: Windows `PeakWorkingSetSize` (`rssMb`) and `PeakPagefileUsage`
(`privateMb`), Linux `VmHWM` (`rssMb`; no `privateMb` peak, it is sampled). `sampled` is the maximum
over samples, so it can miss a spike shorter than `--interval-ms`; `--tree` sums are always sampled.
For `os` peaks `atSec` is the first sample that saw the value, an upper bound on when it happened.
A process that exits before the first sample gives `samples` 0 and a `note` instead of peaks;
`rssMb`, `privateMb`, `cpuSeconds` in the summary remain the last sample (0 once exited).
### `--gpu`

Every sample carries `gpuAvailable`. When true, `gpus` lists each GPU with `index`, `name`, `source`,
`memoryTotalMb` and, when the source can measure them, `utilizationPct`, `memoryUsedMb`,
`sharedUsedMb`, `sharedTotalMb` and `temperatureC`. An unmeasured value is absent, never 0. When
false, `gpuReason` says why (for example `nvidia-smi not found; no hardware WDDM adapter`).

| `source` | GPUs | How |
|---|---|---|
| `nvidia-smi` | NVIDIA, any OS, including TCC-mode GPUs | `nvidia-smi --query-gpu=...`, unchanged apart from the added name column |
| `pdh` | every other hardware adapter DXGI lists (software flag clear, vendor not 0x10DE), Windows only | performance counters `GPU Engine`, `GPU Adapter Memory`, `GPU Process Memory`, matched to DXGI by LUID |

For a `pdh` adapter: `memoryUsedMb` is the counter's dedicated usage and `memoryTotalMb` DXGI's dedicated
video memory; `sharedUsedMb` and `sharedTotalMb` are the same for shared system memory.
`utilizationPct` sums each engine over the processes using it and takes the busiest engine. Each
engine's sum is capped at 100: the counter is the running time of work packets that finished in the
interval over the interval, so a short interval can receive a long packet whole. Measured (reasoned
mechanism, measured excess) on a Radeon 8060S: one engine at 115.1% in PDH alone, samples of 184.6
at `--interval-ms 50` and 40 to 111 at 1000. The cap is the physical bound, as Task Manager applies it.
Below about a second the per-sample value is on/off noise by the same mechanism: on the AMD laptop at
`--interval-ms 50`, 53 of 191 samples read exactly 100.0, about 130 read 0 to 5 and a few 28 to 31 or 84
to 93; at 1000 ms, 4 of 21 read 100 and the rest 34 to 99. The counters conserve the total busy time, so
the summary's `gpuUtilizationMeanPct` is a run's real figure: each engine's uncapped per-interval sum
times the interval's length (forge's own clock at the two collections), accumulated, the busiest
engine's busy time over the elapsed time. `gpuCappedSamples` counts the samples in which an engine was
capped, so a capped 100 can be told from a measured one. Microsoft
describes Task Manager's figure the same way: "Instead we opted to pick the percentage utilization of
the busiest engine as a representative of the overall GPU usage." (DirectX developer blog, "GPUs in the
Task Manager"). It is a rate between two counter collections, so the first sample lacks it (`--once`
never has it); one counter query stays open for the whole watch. An adapter no process uses has no
engine instance and reads 0, a measurement.

`--interval-ms` is a period: sample k is due at k times the interval after the start, a late sample does
not move later ones, and a missed deadline is skipped, never made up with samples back to back (as a
pause between samples the spacing was 60 to 70 ms for 50 ms on the AMD laptop, and 1010 to 1020 ms for
1000).

Every sample has `atSec`, seconds since the watch started (the field the summary's peaks use), and
`--json` records are flushed one by one, so a watch killed from outside leaves every written line whole.

With a watched process (`--pid`, `--tree`, or a child command) every sample also has `gpuDedicatedMb`
and `gpuSharedMb`: that process's (or tree's) `GPU Process Memory` summed over every adapter, with the
peaks in the summary. If the counters fail, `gpuProcessMemoryReason` says why. A process with no counter instance
holds none and reads 0.

`pdh.dll` is loaded at run time, only for `--gpu`. No counter set has a temperature; the kernel-thunk route was probed: `D3DKMTQueryAdapterInfo` with `KMTQAITYPE_ADAPTERPERFDATA`
(`gdi32.dll`) on an Intel Iris Plus returned success with `Temperature` 0 (and `Power`, `FanRPM`,
`MemoryFrequency` 0; Microsoft's software renderer returned `0xC000000D`), so `pdh` adapters report no
temperature (verified on that one machine; an AMD or NVIDIA driver may fill the field, untried).
Linux reads NVIDIA through `nvidia-smi` only: AMD and Intel GPUs are not supported yet (amdgpu's sysfs
files under `/sys/class/drm/card*/device/` are the route).


## forge bench

Compare two non-interactive commands on Windows or Linux, including process startup:

```text
forge bench [--runs N] [--warmup N] [--max-regression PERCENT] -- A [args...] --vs B [args...]
forge bench --runs 20 --max-regression 5 -- git status --short --vs git status --short --untracked-files=no
```

Each measured pair runs both commands, alternating `A B`, `B A` to balance order effects and
reduce sensitivity to gradual drift. `--runs` is measured pairs (default 20, range 2–1000);
`--warmup` is untimed pairs first (default 2, range 0–1000). Commands inherit the current
directory and environment, receive EOF on stdin, and have stdout/stderr discarded. Forge
launches executables directly; pass a shell explicitly for shell syntax. `--vs` is reserved.
Commands must finish on their own; there is no timeout.

Stdout is one JSON report. `a` and `b` contain `argv`, paired `samples_ms` in pair order, and
`min_ms`, `median_ms`, and nearest-rank `p95_ms`. `comparison.median_change_pct` is the
median of `100 * (B - A) / A` across pairs; positive means B is slower.
`comparison.ci95_pct` is the two-sided percentile interval from 2,000 fixed-seed bootstrap
resamples of whole pairs. The resampling is repeatable for the same samples; elapsed times
are not. Few pairs give weak evidence, and interleaving does not remove all machine noise.

With `--max-regression PERCENT` (a finite nonnegative number), exit **3** and set
`comparison.regression` to `true` only if the interval's lower bound exceeds the threshold.
Exit **0** otherwise; a passing gate does not prove equivalence. With no threshold,
`comparison.regression` is `null`. Exit **1** on a launch, wait, or child exit failure.
If any measured commands already succeeded, their samples are reported, including any
unpaired sample. `pairs` counts only complete pairs, `comparison` is `null`, and statistics
for a side without samples are `null`. No report is printed if no samples were collected.
Exit **2** on bad arguments. Progress and diagnostics go to stderr.
Test selector: `bash toolkit/build.sh --bench`.

## forge eval

Paired JSONL evaluation comparison, slice breakdown, cluster bootstrap confidence interval, and
regression gate on Windows or Linux:

```text
forge eval [diff] [--id FIELD] [--score FIELD] [--group FIELD] [--slice FIELD]
                  [--higher-is-better | --lower-is-better] [--tie-eps EPS]
                  [--max-regression DELTA] [--max-drop-pct PERCENT] [--top N] [--text]
                  <baseline.jsonl|-> <candidate.jsonl|->
```

Joins `<baseline>` and `<candidate>` by exact example ID (nonempty string or signed 64-bit integer;
`1` and `"1"` stay distinct, matching `forge pack`). Duplicate, missing, or extra IDs—or mismatched
`--group` / `--slice` labels between runs—fail with exit **1** and no partial stdout. Candidate row
order does not affect output or bootstrap draws.

Reports wins, losses, ties, exact two-sided binomial `signTestPValue`, `baselineMean`,
`candidateMean`, `meanDelta`, optional `--slice` breakdowns, top regressed and improved IDs, and
2,000 fixed-seed paired bootstrap draws (`ci95` and `regressionLossCi95`). With `--group FIELD`,
whole groups (documents, authors, suites) are resampled together as clusters. With
`--max-regression DELTA` or `--max-drop-pct PERCENT`, exits **3** when the lower 95% confidence
bound of regression loss exceeds the threshold, **0** otherwise, **1** on data/IO error, and **2**
on bad arguments. Benchmark (i5-1035G4, Windows 11 26200, 5 cold-spawn rounds, minima, 2026-12-01):
10,000 paired JSONL rows across 1,000 `--group` clusters with 2,000 bootstrap draws in 65.6 ms.
Test selector: `bash toolkit/build.sh --eval`.

## forge shrink

Content-cached Zeller `ddmin` failing-input minimizer over lines, JSONL records, or bytes:

```text
forge shrink [--mode auto|lines|jsonl|bytes] [--out FILE | --in-place]
             [--exit-code N] [--grep SUBSTR] [--out-grep SUBSTR] [--err-grep SUBSTR]
             [--max-runs N] [--text] <input-file> -- <cmd> [args...]
```

Verifies that `<input-file>` fails first, locking onto `--exit-code N` (or the initial run's exact
nonzero exit code) plus all required `--grep` / `--out-grep` / `--err-grep` substrings so syntax
errors in reduced candidates are not mistaken for the target failure. If any argument after `--`
contains `{}`, candidates are written to a temporary file with `<input-file>`'s extension and
substituted for `{}`; otherwise candidate bytes are piped on stdin.

`ddmin` tests empty input, multi-chunk subsets (`n > 2`), and single-chunk complements down to a
1-minimal fixed point—retaining multiple non-adjacent records when they only fail together—while
caching outcomes by 128-bit content hash so identical candidates never rerun. Exit **0** complete,
**1** if initial input did not match the failure predicate or a process/IO error occurred, and **2**
on bad arguments. Test selector: `bash toolkit/build.sh --shrink`.

## forge shake

One-factor-at-a-time nondeterminism detector across isolated temporary worktrees:

```text
forge shake [--in PATH...] [--out RELPATH...] [--factors LIST]
            [--threads-var NAME] [--repeats N] [--allow-nonzero] [--text]
            -- <cmd> [args...]
```

Stages declared relative `--in` paths into disposable worktrees, runs a baseline (`TZ=UTC0`,
`LC_ALL=C`, thread vars `=1`, ascending file creation order), and varies one factor at a time
(`repeat`, nested worktree `path`, reverse file creation/mtime `order`, `tz`, `locale`, and
`threads` `1` vs `4` including `--threads-var`; opt-in `init`, below). Compares child exit code, stdout, and `--out`
(or all created/modified worktree files) byte for byte, emitting the first minimal configuration
pair and byte offset that differed. Requires baseline exit 0 unless `--allow-nonzero` is passed so
broken commands cannot pass as deterministic. Exit **0** byte-identical across all tested factors,
**3** nondeterminism detected, **1** process/IO/baseline error, **2** bad arguments (6 factors in
333.9 ms cold spawn on fast native child, i5-1035G4, Windows 11). Test selector:
`bash toolkit/build.sh --shake`.

`--factors init` (opt-in, not a default) finds reads of uninitialized memory by differential poison runs:
every run of the invocation sets `CCC_OVERRIDE_OPTIONS=+-ftrivial-auto-var-init=zero`, and the `init` run
sets `=pattern`, so a clang, clang++ or clang-cl compile inside the command fills automatic variables with
zero vs `0xAA`; a program that reads one prints different output. On Linux the heap is also varied
(`MALLOC_PERTURB_` 255 vs 85); on Windows it is not (no unelevated mechanism) and the report says so.
Proof: both runs' stderr must contain the driver's `### Adding argument -ftrivial-auto-var-init=<mode>`
line, else exit 1 (MSVC `cl.exe` and GCC are unsupported). The command must build inside its worktree: a
build directory outside it can leave up-to-date objects unpoisoned, and the line proves one compile ran,
not that every object was rebuilt. Stderr is never compared.

## forge grep

Cross-platform fast recursive text search: a linear-time regex engine (no backtracking) or `-F`
literals, `.gitignore` aware (nested files, `!`, `**`, ancestors up to the repository top), binary files
skipped and counted, context lines, `--json`. The directory walk and the search both run on `-j`/`--jobs`
workers; output is sorted by path then line and never depends on the thread count.

```
forge grep [options] PATTERN [PATH...]        command | forge grep [options] PATTERN
```

`-F` literal, `-i` ASCII/Latin-1/Greek/Cyrillic case folding, `-w`, `-v`, `-e PATTERN` (for a pattern
that starts with `-`), `-l`/`--files`, `-c`/`--count`, `-A/-B/-C N` (`--context N`),
`--top N` (default 1000; `total` stays exact and `truncated` says so), `-m N`/`--max-per-file N`,
`--glob`, `--type`, `--no-ignore`, `-a`/`--binary` (search binary files). Backreferences, lookaround, named groups and inline flags are
rejected with exit 2, never approximated. No path on an interactive terminal fails with exit 2 instead
of blocking. Exit 0 a match, 1 none, 2 bad arguments or pattern. `.git/info/exclude` and global excludes
are not read; symlinks and junctions are skipped and counted.

Benchmark (i5-1035G4, Windows 11, warm cache, 7 interleaved rounds, minima, cold spawn, 2026-11-28;
background load 5-15%, so noisy): `include` in 18,597 files (61,269 lines, counts verified equal) 451 ms with
`--no-ignore` (554 ms honouring `.gitignore`) vs `findstr /s` 2,369 ms, Git Bash `grep -rnI` 3,070 ms,
PowerShell `Select-String` 11,431 ms. forge is **not** clearly faster than `git grep` (97 vs 106 ms on a
1,671-file repository, within noise). Test selector: `bash toolkit/build.sh --grep`.

### Search and replace: `--replace`

```
forge grep --replace TEMPLATE [--apply] [--when PAT] [--unless PAT] [--when-file PAT] [--unless-file PAT]
           [--lines A:B] [-F] [-i] [-w] [--glob PAT] [--type NAME] [--json] PATTERN PATH...
```

Replaces every match on the selected lines through the same walker, filters and matcher as the search.
Without `--apply` nothing is written: stdout is a unified diff (`---`/`+++`/`@@`, 3 context lines,
labels `a/PATH` `b/PATH`, so `git apply` takes it for relative paths). In the template `$N` and `${N}`
insert capture group N (numbered by `(` from the left; `(?:..)` does not count), `$0` the whole match,
`$$` a `$`; any other `$`, a group the pattern lacks, or a line break is exit 2. With `-F` the template is
literal. Matching is leftmost-first: an earlier alternative wins, greedy repeats take the most and lazy
ones (`*?`) the least. Matches on a line do not overlap, and an empty match where the previous one ended
is skipped (`x*` on `abc` gives `-a-b-c-`).

`--apply` writes each changed file atomically (temporary file beside it, then `ReplaceFileW` / `rename`)
and keeps a UTF-8 byte-order mark, every line ending (LF, CRLF or mixed) and every byte outside a
replaced match. A file is re-read and compared just before it is replaced, so an edit made since it was
read is reported and not overwritten (a write in the instant between that check and the rename is not
detected). A file that would change but is binary (a NUL in its first 8 KiB), invalid UTF-8 or
unreadable is refused by name, and then `--apply` writes nothing. Guards: `--when`/`--unless` select
lines (repeatable: every `--when` must match, any `--unless` excludes), `--when-file`/`--unless-file`
select files by whether any line matches, `--lines A:B` limits the line range; guard patterns take the
same `-F -i -w`. `--json` prints `applied`, `filesScanned`, `filesChanged`, `replacements`,
`files[] {path, replacements}`, `skipped[] {path, reason}` and the walk's skip counters. Exit 0 something
to replace (or replaced), 1 nothing, 2 bad arguments or any file refused or not written. Not with stdin,
`-v -l -c -a -A -B -C -m --top`. The diff routine (`unifiedDiff` in `format.cpp`) uses the Myers diff
of `forge format`; it compares line endings too, so a CRLF-to-LF change shows as a change.

## forge file

What a file is from its bytes, not its name, with no `libmagic`: Windows ships no `file`.

```
forge file [--text] [--no-ignore] <path>...
```

Magic bytes from the first 4096 bytes: `pe` (machine, `executable`/`library` from `IMAGE_FILE_DLL`,
32/64 bits), `elf` (machine, `e_type`, bits, byte order; `shared` also covers PIE executables), `macho`
(machine, filetype, bits, byte order, or `universal`), `mz`, `zip`, `tar`, `gzip`, `zstd`, `xz`, `bzip2`,
`7z`, `png`, `jpeg`, `gif`, `pdf`, `sqlite`, `wasm`. Anything else is read whole in 1 MiB pieces: `empty`;
`binary` when it holds a NUL byte anywhere and starts with no UTF-16 byte-order mark; otherwise `text`,
with `encoding` (`ascii`, `utf-8`, `utf-16le`/`utf-16be` by byte-order mark only, or `invalid-utf-8` /
`invalid-utf-16` with `invalidOffset`, the first bad byte's 0-based offset), `bom`, `lineEndings` (`lf`,
`crlf`, `cr`, `mixed`, `none`) with each count, and `finalNewline`. UTF-32 is not recognised. The
UTF-8 rules are `validateUtf8`'s and the line-ending counts `forge format`'s (one copy each); the PE,
ELF and Mach-O header reading is shared with `forge inspect --resolve`. A directory is walked like
`forge grep`. Stdout is compact JSON `{"files":[...]}`, or one `<path>: <type>, <details>` line per
file with `--text`. Exit 0 when every path was read, 2 otherwise. Test selector: `bash toolkit/build.sh --file`.

## forge lines

Line slicing and counting for files and stdin, the same on Windows and Linux: `sed -n`, `head`, `tail`
and `wc` without PowerShell startup or Git Bash quoting.

```
forge lines [--head N | --tail N] [--json] [<file>[:<range>] | -]...
forge lines --count [--json] [--no-ignore] [<path> | -]...
forge lines --diff [-U N] <old> <new>
```

`file:10-40`, `file:10-`, `file:-40` and `file:25` print those lines (1-based, inclusive); the text after
the last `:` is a range only in one of these forms, so `C:\x.txt` stays a path. Output is the bytes as
they are: lines end at LF and a CR stays in its line, so CRLF files print unchanged, and a final line
without LF is printed without one. `--head N` reads forward only as far as line N; `--tail N` maps the
file and reads backwards from its end, never the whole file (except `--tail --json`, which numbers the
lines). Stdin (no path, or `-`) is read to its end before output. A range that reaches past the end
prints what exists and exits 1 with the input's line count on stderr. `--json` gives
`{"files":[{"path":...,"lines":[{"line":N,"text":...}]}]}`, text without its LF or CRLF.

`--count` prints lines, words, bytes and blank lines per file and a total, as a right-aligned table or
`--json`. Lines are LF bytes plus one for a final line without LF (`wc -l` counts only the LFs;
PowerShell's `(Get-Content f).Count` counts like forge); words are runs of bytes other than ASCII
space, `\t`, `\n`, `\v`, `\f`, `\r`, so a byte above 0x7F never splits a word (Git Bash's `wc -w` also
splits at byte 0xA0, inside UTF-8 `à`: 2 more words than forge on `toolkit`); blank lines hold only those bytes other than
`\n`. Directories are walked like `forge grep` (`.gitignore` aware, `--no-ignore` off) and their files
counted on up to 16 threads; a walked file with a NUL in its first 8192 bytes is skipped as binary and
counted in `skippedBinary`, a file named directly is always counted. Exit 0 ok, 1 range past the end, 2
bad arguments or unreadable input.

`--diff [-U N] <old> <new>` prints the unified diff that turns `<old>` into `<new>` (either may be `-`
for stdin), with `-U` unchanged context lines (default 3). It is the routine `forge grep --replace`
previews with: lines compare byte for byte with their endings, so CRLF against LF is a change, and a last
line without LF carries `\ No newline at end of file`. Exit 0 when equal (nothing printed), 1 when
they differ, 2 on bad arguments or unreadable input; no ranges, `--json`, `--head`, `--tail` or
`--count` with it. Test selector: `bash toolkit/build.sh --lines`.

Measured (i5-1035G4, Windows 11, warm cache, `forge bench` interleaved pairs, min/median, 2026-12-03,
other builds running, so noisy): `--count` over `toolkit` (123 files, 409,016 lines, 7.7 MB) 47/64 ms vs
Git Bash `wc -l` on the same files 65/72 ms and a PowerShell 7.7 `(Get-Content f).Count` loop 3,949/4,031
ms; `forge --version` alone is 35/39 ms. `--tail 20` equals `tail -n 20` byte for byte and is as fast
(not faster): 36 vs 34 ms on a 242 MB JSONL file, 44 vs 42 ms on a 2.2 GB zip.

## forge du (Windows)

Fast parallel disk-usage and space-hog analyzer. Directories are listed with
`GetFileInformationByHandleEx(FileIdExtdDirectoryInfo)`, which returns size, allocation, times and
the file ID in one call per batch, on a few threads; no per-file open. The aggregation core is
cross-platform and runs on a synthetic `DuSource` in the tests; only the scanner is Windows-only.

```
forge du [path...] [--depth N] [--top N] [--largest-files N] [--by-ext] [--ext a,b]
         [--older-than 30d|12h|2024-01-31] [--sort logical|allocated] [-j|--jobs N] [--text|--pretty]
```

- stdout is one compact JSON document: per-root tree (logical and allocated bytes, files, `newestModified`,
  directories; `--depth` default 1, `--top` default 20 children per directory with the cut part counted
  in `omittedChildren`), `totals`, `hardlinks`, `reparsePoints`, `accessDenied`, `errors`, `complete`,
  `truncated`. Totals stay exact when a list is cut.
- `newestModified` (every directory node; `--text` shows its date in a NEWEST column) is the last-write time of
  the newest counted file anywhere beneath the directory, ISO-8601 UTC to the second, so stale folders stand
  out. Files only: a created or renamed subfolder does not count. It is `null` (`-` in text) when the
  directory holds no counted file, and `--ext`/`--older-than` apply as they do to sizes. It comes from the
  last-write time the directory listing already returns: no extra system call per file. No `--sort newest`
  (not added: sorting by size is the question `du` answers; `newestModified` is read from the JSON).
- Hardlinks are counted once (by volume and file ID; the link in the first directory by name order is
  kept, so output does not depend on thread timing). Symlinks and junctions are reported, never followed.
- A directory that cannot be read is named and makes `complete` false, with a summary on stderr; the
  exit code stays 0 (the scan ran), so check `complete`. Exit 1: a path cannot be opened; 2: bad arguments.
- Overlapping paths are rejected (a shared file would be attributed to one root only).

Benchmark (4-core/8-thread laptop, Windows 11, Forge repo: 33,199 files, 8.2 GB, 5 interleaved rounds, minima,
cold spawn, 2026-11-28): `forge du --depth 0` 130 ms vs `dir /s /a` 1316 ms (**10.1×**), PowerShell 7
`Get-ChildItem -Recurse -Force -File | Measure-Object Length -Sum` 2501 ms (**19.2×**), Git Bash
`du -sb` 4374 ms (**33.6×**); all agree on file count and bytes. Test selector: `bash toolkit/build.sh --du`.

## forge memory (Windows)

Memory profiling is part of the same `forge.exe`, not a second tool. From the Forge root:

```powershell
$target = (Resolve-Path .\bin\program.exe).Path
.\toolkit\build\forge.exe memory --help
.\toolkit\build\forge.exe memory --monitor .\toolkit\build\monitor-user.json --interval-ms 50 -- $target 'input with spaces.dat'
.\toolkit\build\forge.exe memory --window .\toolkit\build\window-user.etl --duration-ms 100 -- $target 'input with spaces.dat' > .\toolkit\build\window-user.json
```

Use an absolute local target path and new output names. Monitor launches one owned child without
debugger, ETW or PDB; it samples private commit and working set. Its JSON file is created exclusively
and is byte-identical to stdout. **Never redirect monitor stdout to the JSON file it owns.**
Progress/errors go to stderr; target output goes to a new target log.

Window is intrusive: heap ETW and stacks cover a startup prefix, synchronous STOP/flush can extend
it, and a debugger remains attached through target exit. Duration is 10..1,000 ms, counted from the
target's entry point, where a one-time breakpoint stops it (`window.entryQpc`); the loader's work
before it, DLL initialization and TLS callbacks included, is not counted. On Windows 11 26300 that
work ran after resume, in the trace, and `window.resumeToEntryMs` measured it. On GitHub's Windows
Server 2025 runner, starting the heap trace ran it on a thread of its own before resume, and the
entry point came 0.3 ms after resume; whether the trace holds that work's allocations there is
unchecked. Native x64 and x86 targets; a .NET assembly (it has a CLR header) is refused. Interval
is 10..10,000 ms (default 50), and window target deadline 60 seconds from resume. Monitor timeout
is 100..3,600,000 ms (default 60,000). Detailed capture is bounded at 500,000 heap/stack records
and fails on event loss or accounting gaps. The heap logs a reallocation that moves its block as
three events: an Alloc of the new block, a Free of the old one and the ReAlloc naming both. Forge
folds the Alloc and Free into the ReAlloc, so `counts.alloc` and `counts.free` leave them out and
`counts.movedRealloc` counts the folded reallocations. Window needs the target's matching adjacent
local PDB; Forge's own PDB is only for development fixture verification, not monitor/window
runtime. Heap ETW needs Performance Log Users membership or an elevated Administrators token;
without either, forge stops with `StartTraceW: Windows error 5 (access denied)` and names them.
These are process counters and observed allocation stacks, not CPU function times, whole-process
heap coverage or leak proof. Linux memory runtime is unsupported.

Cancellation/timeout cleans up only the launched PID and this run's ETW session, not descendants.
`--cancel-stdin` opts monitor/window into cooperative pipe byte/EOF cancellation; callers must
drain output and await Forge exit. Setup/waits/STOP can delay it; forced termination is outside
that contract. One executable uses only Windows system DLLs, with no symbol download, registry
change or automatic elevation. `forge memory --help` lists the launch, ablation, fixture, capture,
inspection and self-test modes.

## forge cpu

CPU sampling supports two explicit workflows in the same executable:

```powershell
.\toolkit\build\forge.exe cpu --help
.\toolkit\build\forge.exe cpu --sample-child --text -- .\program.exe arg1
.\toolkit\build\forge.exe cpu --sample-child --interval-ms 2 --duration-ms 10000 --out profile.json --text -- .\program.exe
.\toolkit\build\forge.exe cpu --sample-child --counter llc-misses --text -- .\program.exe
.\toolkit\build\forge.exe cpu --capture C:\Profiles\new-cpu-run --duration-ms 10000 --elevate-recorder -- C:\Work\program.exe "input with spaces.dat"
.\toolkit\build\forge.exe cpu --self-test
```

### Unelevated child sampling (`--sample-child`, Windows & Linux)

`--sample-child` launches an owned child process and periodically samples its threads
from user mode without requiring Administrator privileges, WPR, `xperf`, or an adjacent
PDB:

- **Windows (x64):** Enumerates the child's threads via `ntdll!NtGetNextThread`
  (falling back to `CreateToolhelp32Snapshot`), filters idle/waiting threads via
  `QueryThreadCycleTime` before suspending, holds each sampled thread with `SuspendThread`
  only to read its registers (`GetThreadContext`) and copy its stack, then resumes it and
  unwinds the copy with `StackWalk64` (deferring PDB reads until sampling stops so ticks
  stay fast), and resolves local PDB symbols, source locations, and PE export names
  offline via `dbghelp` (never contacting a symbol server). Sampling starts once the
  child's module list can be read, a few milliseconds in; a walk that meets a module
  loaded since the list was last read reads it again and walks again, as without that
  module's unwind tables it would stop there. A stack ends at the thread's
  bottom frame (`LdrInitializeThunk` or `RtlUserThreadStart`) and before any frame
  outside every loaded module; a leaf outside every module (JIT code, for example) is
  reported alone, since the walk above it cannot be trusted.
- **Linux (x86_64):** Enumerates `/proc/<pid>/task`, filters idle threads using
  `/proc/<pid>/task/<tid>/stat`, captures frames via `ptrace(PTRACE_SEIZE/PTRACE_INTERRUPT)`
  + `process_vm_readv` frame-pointer unwinding, and resolves `/proc/<pid>/maps` ELF64
  `.symtab`/`.dynsym` symbols with C++ demangling.

Options: `--interval-ms N` (1..1000, default 2), `--duration-ms N` (10..600000,
default 10000), `--text` (concise hotspot/call-path/thread table), `--top N`
(1..1000, default 25), `--max-depth N` (4..256, default 64), `--wall` (include
sleeping/blocked threads), `--keep-running` (leave the child alive after
`--duration-ms` or cancellation instead of terminating it), `--out PATH` (save
schemaVersion 3 JSON, compatible with Forge Process Metrics, even alongside `--text`),
`--child-log PATH` (redirect child stdout/stderr instead of discarding),
`--symbols DIR` (repeatable local offline symbol directory), `--cancel-stdin`, and
`--counter NAME` (sample a hardware counter instead of stacks: see
[Hardware counters](#hardware-counters---sample-child---counter-windows--linux)).

Stack sampling cannot observe kernel stacks or other processes, and `SuspendThread` /
`ptrace` sampling perturbs tight multi-threaded timing more than ETW.

#### Target slowdown (Windows)

Each sample holds the thread for `SuspendThread`, `GetThreadContext` and one copy of
its in-use stack, then walks the copy after resuming it; unwind tables and code are
read from the target once per page per walk. The hold is 60 to 110 us mean on
1-thread targets with 1 to 7 KB stacks (a probe making the same calls), and the
60-frame test child sees a median stall of 40 us. Until 2026-12-04 the walk ran
while the thread was held, and `StackWalk64` reading target memory directly made 30
to 60 `ReadProcessMemory` calls per frame, 100 to 200 us per frame: a 6-frame stack
held the thread 0.6 ms per 2 ms sample and a 60-frame stack 12.6 ms. The sampler also
fell behind (12 to 20 ms between samples instead of 2).

Target run time alone, under the old sampler, and under the current one, default
options (`--interval-ms 2`, `--max-depth 64`). Verified: i5-1035G4 laptop, 8 logical
CPUs, Windows 11, other agents' builds running; minimum of 5 rounds, each round runs
alone, old, new in turn. Times are the target's own (`forge spell`: resume to exit).

| Target | Alone ms | Old | New |
|---|---:|---:|---:|
| 1 thread, 60-frame recursion | 505 | 2108 (4.17x) | 514 (1.02x) |
| 4 threads, 60 frames, shared mutex | 283 | 342 (1.21x, 30 samples) | 298 (1.05x, 226 samples) |
| 1 thread, 6 frames | 656 | 945 (1.44x) | 716 (1.09x) |
| 8 threads, 6 frames | 494 | 665 (1.35x) | 548 (1.11x) |
| `forge spell` on 3 files (forge.exe, 86 MB PDB) | 278 | 629 (2.26x) | 297 (1.07x) |

A second set, with the committed binary, shows the run-to-run spread: 60-frame
recursion 5.54x old, 0.93x new; `forge spell` 1.98x old, 1.09x new.

What remains is what sampling must cost: about 0.1 ms held per thread per sample at
an achieved 2.5 to 5.5 ms between samples, the sampler's own CPU time (0.4 to 0.6 ms
per 60-frame walk) competing with a target that uses every CPU, and disturbed caches.
The profile is the same: walking the copy after resume and walking the held thread
returned identical frame lists on all 473 samples of four targets (verified, both
walks on each sample), and top functions agree within sampling noise.

Rejected, with the measurement: raising the sampler's thread priority (highest or
time-critical) did not shorten holds on an 8-thread target (mean hold 142 to 231 us
at normal priority, 123 to 345 us at time-critical, 3 runs each), because
`GetThreadContext` waits for a preempted target thread to be scheduled and stop.
Looking up unwind tables from a cached `.pdata` instead of `SymFunctionTableAccess64`
cut the walk from 0.46 to 0.26 ms per 60-frame sample, but that is sampler time,
not target time. Linux sampling (stopped thread, frame-pointer walk) is unchanged and
unmeasured.

### Hardware counters (`--sample-child --counter`, Windows & Linux)

`--counter NAME` samples one hardware counter of the child instead of its stacks,
without elevation, and gives the samples to functions and source lines:

| `--counter` | Counts | Windows profile source | Linux `perf` event |
|---|---|---|---|
| `llc-misses` | last-level cache misses | `LLCMisses` (Intel; none on AMD, below) | `cache-misses` (Intel only, below) |
| `branch-mispredictions` | mispredicted branches | `BranchMispredictions` | `branch-misses` |
| `cycles` | core clock cycles | `UnhaltedCoreCycles`, else `TotalCycles` | `cycles` |
| `instructions` | instructions retired | `InstructionRetired` | `instructions` |

A sample is taken every 65,536 events (the interval), at the user-mode instruction the
counter's overflow interrupt lands on, so a function's events are about its samples
times 65,536, and a run with fewer events has no sample. The interrupt lands a few
instructions after the event (skid): a load's misses show on the instructions after it.
No sample is kept in kernel mode, so system calls' events are not seen, and only the
target process is sampled, not processes it starts. The other `--sample-child` options
apply; `--interval-ms`, `--max-depth`, `--wall` and `--symbols` are refused.

`--text` prints the run, the estimate, and the functions and lines with most samples
(`--top`). The JSON (`"mode":"counter"`) gives `counter`, `source`, `interval`,
`bucketBytes`, `samples`, `estimatedEvents`, `bias` (how far the counts may be from the
target's own events, below; null where no gap is known), `outsideModules` (samples in code no
module's profile covered: JIT code, or a DLL before its profile started), `lost`, the
modules with samples and why their symbols could not be read, `functions` (`name`,
`address`, `selfHits`, `sourcePath`, `sourceLine`: the function's first line) and
`lines` (`sourcePath`, `sourceLine`, `function`, `hits`). A function is the code a
sample landed in, so code inlined into it counts as its own, as in stack sampling; a
line names the inlined function. `forge opt --profile` reads the functions as it reads
a stack profile's.

A counter the machine has no source for is refused before the child starts, naming the
`--counter` and those the machine has: `this machine has no profile source for --counter
llc-misses; use --counter branch-mispredictions, cycles or instructions`. The table maps
only sources seen to deliver samples, so a listed one that gave none (the AMD's
`CacheMisses`, below) is never taken. On Linux, `llc-misses` is refused the same way on
every processor whose CPUID vendor is not `GenuineIntel`, where `cache-misses` counts
something else (below): `this AuthenticAMD machine has no perf event for --counter
llc-misses: perf's cache-misses event counts them on GenuineIntel processors; use
--counter branch-mispredictions, cycles or instructions`.

**No samples.** A run without samples states its facts beside the counter, interval and
elapsed time above: the target's user CPU time (JSON `userCpuMs`, from its process times;
on Linux from `wait4`, which also counts children the target reaped: reasoned); on Windows
the clock tick those times count in (`userCpuTickMs`); for `cycles`, the samples that time
expects at the nominal clock (`expectedSamples`, at `nominalClockHz`: the largest `MaxMhz`
`CallNtPowerInformation` gives a processor, the `maxMhz` of `forge hardware`; Linux runs
do not read one); and on Windows whether virtualization-based security runs, and memory
integrity with it (`virtualizationBasedSecurity`, `memoryIntegrity`; null where unknown).
The JSON has these for every run. The report names a cause only where the facts show it:
the source delivered none when even a tick less user CPU time at a tenth of the nominal
clock expects at least 10 samples, and then the run fails (exit 1) saying so. Otherwise
it says the run does not show whether the target made fewer events than one interval or
the source delivered none. It never shows too few events: only `cycles` is bounded by
time, and one tick of user CPU time is 357 samples at 1.498 GHz. The constants:

- **A tick less.** Windows charges a thread a whole clock tick at each clock interrupt
  that finds it running. Verified on the machine below: every process time read was a
  whole number of 15.625 ms ticks (`GetSystemTimeAdjustment`'s interval), at the default
  timer resolution and with it raised to 1 ms, and children spinning 10 ms read 0 ms of
  user time in 2 of 3 runs while `QueryProcessCycleTime` gave them 30 to 40 ms of CPU. So
  a thread that runs once without pause reads at most a tick high (reasoned).
- **A tenth of the nominal clock.** `cycles` samples per sample expected at Windows'
  nominal clock (`MaxMhz`): 0.435 to 1.645 in 9 runs sampling `forge spell --all` on the
  i5-1035G4 (1.498 GHz) while other builds ran. On the AMD (3.0 GHz) the clock ran 0.64
  to 1.70 of nominal (1.917 GHz under GPU load, 5.106 GHz idle) and sampling cost 21% of
  the events (below), so about 0.51 to 1.34 (reasoned): half the nominal clock would sit
  at the edge there. A tenth is far below both and costs nothing at 15.625 ms ticks: two
  ticks still expect 36 samples at 1.5 GHz, so runs are judged from two ticks, as they
  would be at half.
- **10 samples.** A working source gives none of 10 with probability at most e^-10,
  4.5e-5 (reasoned: c cycles run on one processor meet an overflow of its counter with
  probability min(1, c / interval), whatever else runs there setting the counter's phase,
  so none in all the target's runs has probability at most e^-(their cycles / interval)).

Virtualization-based security is read unelevated from `NtQuerySystemInformation`'s
`SystemIsolatedUserModeInformation`: bit 0 of its first byte is `SecureKernelRunning`, bit
1 `HvciEnabled` (the layout System Informer's headers give; Windows' do not declare it).
Verified on the machine below with memory integrity on: a first byte of 0x37, which
`Win32_DeviceGuard` there agreed with (`VirtualizationBasedSecurityStatus` 2, running;
`SecurityServicesRunning` 2, memory integrity). A machine with it off has not been read.
It is a fact beside the result, not a cause: the machine below has it on and its sources
deliver.

Cycles and instructions are not exact. On the machine below, a chain of 3 billion
dependent adds, one cycle and one instruction each (1.002 instructions an add with the
loop), read 1.003 to 1.127 cycles an add in 12 runs. A dot product whose compiled loop is
one chain of dependent float adds, which forge opt's [accuracy table](#accuracy) times at
3.85 to 3.86 cycles an element (5th percentiles) and 3.97 to 4.04 (medians), read 3.42 to
4.47 in 15 runs: up to about 15% low or high. Both read high on a busy machine: 1.107 to
1.127 and 4.34 to 4.47 in the 21 runs at 67 to 100% CPU where load was recorded, or
counting at most 1.45 billion cycles a second of the target's run where it was not; 1.003
to 1.072 and 3.42 to 3.99 in the 6 at 36 to 39%, counting 1.55 to 2.48 billion.
Instructions read 0.1 to 1.2% high in 19 runs of the two (0.75 to 0.94% on the chain).
The code's instruction count is fixed, so the extra instructions are the sampling's
(reasoned: the counter also counts the kernel's handling of its interrupt, which always
follows an overflow, so it lands in the next sample); why cycles read low, and vary with
load, is not known. For cycles and instructions on Windows the report says so, in `bias`
and as a `--text` note; it does not correct the counts. Rare events show no such excess:
the mispredictions check below is within 0.4%. Each sample also costs the target
about 15.5 us: a dot product took 2,319 ms alone, 3,184 ms while sampling cycles (55,800
samples) and 3,053 ms while sampling instructions (47,470 samples), minimum of 5
interleaved runs each; sampling mispredictions or LLC misses, under 20 samples a run
there, changed nothing measurable.

One counter per run: two counters sampled together count each other's interrupt
handling. On the machine below, sampling cycles at the same time as instructions gave a
pointer chase that stalls on memory about 2,900 instruction samples instead of the 370
its instructions make.

**Windows (x64).** The kernel's profile objects, the interface kernrate used
(`NtCreateProfileEx`, `NtStartProfile`, `NtStopProfile`, `NtQueryIntervalProfile` in
ntdll), on the child's own handle and created before it runs: one over its image (found
from its PEB), one over each DLL as it loads (the module list is read every 10 ms), each
counting samples in 16-byte buckets, and one over all of user space, which counts every
sample. A bucket's samples go to the line of its first byte (dbghelp, from the PDB
beside the module), so a line with under 16 bytes of code can show a neighbour's
samples; a DLL without a PDB is one row. Sources are found by name
(`TraceQueryInformation`, which needs no elevation), and the interval is the one Windows
sets, 65,536 for these sources: changing it needs a privilege (`NtSetIntervalProfile`
returned `STATUS_PRIVILEGE_NOT_HELD`). A range reaching kernel addresses is refused
(`STATUS_ACCESS_DENIED`), so samples in kernel mode are lost. A DLL unloaded and another
loaded at its address count as the first.

**Linux (x86_64).** `perf_event_open` with `PERF_TYPE_HARDWARE`, counting in user mode
only (`exclude_kernel`, which `kernel.perf_event_paranoid` up to 2 allows, and which
should keep the interrupt's handling out of the count: reasoned): forge opens one
event per processor on itself before starting the child, which inherits them and counts
from its `exec`, at the same 65,536 interval. Addresses are exact; functions come from
the ELF symbols, which have no lines. A processor or virtual machine without the
counter, or a kernel setting that refuses it, is a named error. Unverified: it has not
run on Linux; CI's Linux build compiles it. The `wait4` user CPU time was compiled
against glibc 2.31 headers and run only under WSL1, whose times are Windows' ticks.

The kernel maps each generic event to one of the vendor's own (`arch/x86/events`, with
perf's event lists for what each counts, read at the kernel's master branch on
2026-12-10). `cycles`, `instructions` and `branch-misses` count what they name on both
vendors: Intel's `0x003c`, `0x00c0` and `0x00c5` are unhalted cycles, retired
instructions and retired mispredicted branches in perf's Ice Lake list, and AMD's
`0x0076`, `0x00c0` and `0x00c3` the same in its Zen 5 list. But `cache-misses` is Intel's
`0x412e`, `LONGEST_LAT_CACHE.MISS`, requests that missed L3, and on every AMD Zen
`0x0964`, `l2_cache_req_stat.ic_dc_miss_in_l2`, requests from the instruction and data
caches that missed L2. Kim Phillips' January 2020 patch, "Add missing L2 misses event
spec to AMD Family 17h's event map", gave it to Zen
([LKML](https://lkml.iu.edu/hypermail/linux/kernel/2001.1/00910.html)); Sandipan Das'
March 2024 patch kept it for Zen 2 and later
([LKML](https://lkml.rescloud.iu.edu/2403.3/04211.html)), and the Zen 4 map, which
families 1Ah and later also take, has it too. So `llc-misses` is refused there (above),
and not mapped to a raw AMD event instead: none has been checked against a known count
of last-level misses on an AMD. The vendor is CPUID's, the one `forge hardware` reports,
which matched Windows' record of it on the i5. The refusal itself has not run on Linux:
the self-tests give it each vendor.

Checks (verified: i5-1035G4, 4 cores and 8 threads, Windows 11 26300, memory integrity
on; other agents' builds kept the machine at 50 to 100% CPU):

- **Mispredictions against a known count.** A loop over 16 MiB of random bytes, 20
  rounds, with a branch taken when a byte is below 128: 335.5M branches no predictor can
  learn, so about 167.77M mispredictions. Five runs: 2,554 to 2,570 samples, 167.4M to
  168.4M (0.998 to 1.004 of that), 99.9 to 100% in the loop's function: half on the
  branch's line, half on its first arm's, 2 to 3% on its second's.
- **LLC misses against `forge cache`.** C = A x B for 512 x 512 doubles, in ijk and ikj
  loop order, ten runs of each, interleaved. `forge cache` simulated 98,308 and 98,309
  last-level misses: the three 2 MiB matrices fit its 6 MiB 12-way LRU level, so only
  their first touches miss, 32,768 lines each. The counter: ijk 137 to 276 samples a run
  (9.0M to 18.1M misses), ikj 20 to 90 (1.3M to 5.9M), 4.2 times as many for ijk
  (simulated: 1.0; for L1 misses 8.0). 99% of ijk's were on its inner loop's line and
  97% of ikj's on its loop's two lines; `main`'s initialization, a third of the
  simulated misses, had under one sample a run. Not in the simulation (reasoned): it
  models a last level of its own with LRU replacement, while this L3 is shared with the
  other cores, the GPU and the other agents' compilers; the kernel zeroed the matrices'
  pages first, in kernel mode, which is not counted; reading B from memory once per row
  of A is 512 x 32,768 = 16.8M misses, which ijk's runs approach, while ikj reads B in
  order, which the hardware prefetches.
- **Cycles and instructions per element against `forge opt --machine`.** Each kernel of
  [forge opt's accuracy table](#accuracy), alone in its own process on that table's
  data, about 2 s a run, with the machine at 67 to 97% CPU, as busy as the runs above that
  read high; cycles the minimum of 3 interleaved rounds, instructions the median. The
  bound is the one `forge opt --loops --machine` gives the kernel's hot loop version, per
  element:

  | Kernel | Bound | Cycles | Instructions | Instructions a cycle at the bound |
  |---|---:|---:|---:|---:|
  | saxpy, 2048 | 0.145 | 0.460 | 1.64 | 11.3 |
  | dot, 2048 | 4.22 | 4.344 | 3.79 | 0.90 |
  | dot, 48 | 4.22 | 2.486 | 4.23 | 1.00 |
  | matmul ijk, 48 | 4.22 | 4.264 | 9.41 | 2.23 |
  | matmul ikj, 48 | 0.145 | 0.958 | 2.72 | 18.7 |
  | stencil, 64 | 0.498 | 3.449 | 8.31 | 16.7 |
  | pointer chase, 512 | 5.12 | 6.197 | 4.03 | 0.79 |
  | dot, reassociated | 0.504 | 0.597 | 1.40 | 2.77 |
  | dot, trip count a multiple of 4 | 4.22 | 4.437 | 3.79 | 0.90 |

  Where the bound is a latency (the 2048-element dots, reassociated or not, matmul ijk,
  the chase) the cycles are 1.01 to 1.21 times it, a gap about the size of the counter's
  error at that load (above). Where it is a unit's throughput (saxpy, matmul ikj, stencil)
  they are 3.2 to 6.9 times it, and meeting it would take 11 to 19 instructions a cycle,
  where the most measured here is 3.6 (saxpy): the bound counts no issue width. The
  48-element dot runs at 0.59 of its bound (reasoned: consecutive calls' independent
  chains overlap). The accuracy table times the same kernels in cycles another way; these
  cycles are 0.96 to 1.27 times its `busy` column, the 5th percentile with the other
  hyperthread busy, as it mostly was here.
- **No samples.** `cmd.exe /c exit`: `branch-mispredictions` gave 0 samples, and the
  report gave its facts (user CPU time 0 ms, virtualization-based security running with
  memory integrity) and exit 0; `cycles` gave 348 to 388 samples in 3 runs, each with one
  tick of user CPU time, which expects 357. Every source here delivered, so the error for
  a source that delivers none was seen only in the self-tests.

**An AMD Ryzen AI MAX+ PRO 395** (16 cores, 32 threads, Windows 11 Pro 26300, memory
integrity on, unelevated; verified there). It lists these profile sources: Timer,
TotalIssues, BranchInstructions, DcacheMisses, IcacheMisses, BranchMispredictions,
IcacheIssues, DcacheAccesses, TotalCycles, CacheMisses, InstructionRetired, ICFetch,
ICMiss, FRRetiredx86Instructions, FRRetiredBranches, FRRetiredBranchesMispredicted and
DCAccess: no `UnhaltedCoreCycles` and no `LLCMisses`.

- **`cycles` counts `TotalCycles` there.** `cycles` takes `UnhaltedCoreCycles` where the
  machine lists it and `TotalCycles` where it does not; the report's `source` and `--text`
  counter line name the one used. Against the clock the core ran at, on a pointer chase
  over 256 MiB (20M steps) then 335.5M random branches, sampled events over the
  interrupt-free run time were 0.987 to 1.004 of 5.106 GHz in three runs on an idle
  machine, and 1.000 to 1.016 of 1.917 GHz in three runs while the GPU trained a model
  (that clock is Windows' `% Processor Performance` of the busy core, 64% of its 3,000 MHz
  base), so the source counts user-mode core cycles at the clock of the moment.
  `forge hardware measure` gave 5.04 GHz in the second state: its clock is the fastest of
  interleaved bursts, not the clock sustained under load. Each sample cost the target about
  17,000 cycles (3.3 us at 5.1 GHz, 8.7 to 8.9 us at 1.92 GHz), so at one per 65,536 cycles
  the events fell about 21% short of the sampled run time times the clock. The bias note
  above is Intel's and has not been measured on this machine.
- **`llc-misses` is refused there, by name**, the error naming the counters it has
  (above). It is not mapped to `CacheMisses` or `DcacheMisses`, the two sources it lists
  for data-cache misses: both create and start with `STATUS_SUCCESS` but gave zero
  samples in three runs over a workload that makes about 20M last-level misses, so a
  mapping would give a silent 0.
- `branch-mispredictions` gave 167.8M events on the loop above, 100% in its function: half
  of its 335.5M random branches is 167.77M. `instructions` gave 2.68G events on it.

### WPR/xperf system ETW capture (`--capture`, Windows)

Run from an unelevated terminal. WPR and Windows Performance Toolkit `xperf.exe`
must already be installed; only `--capture` requires them. `--elevate-recorder`
explicitly permits UAC for an isolated recorder helper, never for the target.
Without that flag no UAC is requested. A matching adjacent local target PDB is
required. Directory parents and the target must be canonical local Windows paths;
the output directory must not exist. Nothing is installed, no registry setting is
changed, no symbol server is configured, and unrelated WPR instances are not stopped.

The duration (100..60,000 ms, default 10,000) ends recording, **not the application**.
Ctrl+C or cooperative `--cancel-stdin` pipe byte/EOF similarly leaves a resumed
target running. Only a child never resumed during failed setup is terminated.
The command returns new `profile.json` (also byte-identical stdout), `cpu.etl`,
target output and tool logs. Do not redirect stdout into its owned `profile.json`.
The JSON distinguishes capture/analysis quality, target outcome at trace stop,
recording stop reason, measured period, verified transport loss and per-function
self/inclusive sampled-stack hits. Target completion and workload correctness
are not inferred from valid capture. Errors go to stderr and preserve evidence;
failed prerequisites cannot produce a completed capture.

WPR records the system; xperf analysis is limited to the launched PID, not descendants.
Raw ETL is potentially sensitive. A sampled 256 MiB recording evidence-size guard
is not a disk quota, and a continuing target can keep growing `target.log`.
The Process Metrics extension opens the saved report (from either `--sample-child --out`
or `--capture`) as native hotspot rankings;
see its [CPU quick start](../vscode/metrics/README.md#quick-start-find-cpu-hotspots-on-windows).
CPU self-tests also run in normal builds on both platforms. The WPR parser rejects
unrecognized WPT report layouts instead of inventing empty or zero-loss results.

## forge seek (Windows)

`seek` finds filenames and paths in a private local index, with case-insensitive ranked fuzzy
subsequence matching. It does not search file contents or correct typos. It needs no administrator,
service, scheduled task or watcher: the first query builds the index, and every later query brings
it up to date from the NTFS change journal before searching.

```powershell
.\toolkit\build\forge.exe seek "frgcpp"
.\toolkit\build\forge.exe seek "toolkit/forge.cpp" --top 10
.\toolkit\build\forge.exe seek --index          # build or rebuild the snapshot on request
```

### Building the snapshot

`--index` lists every directory as the ordinary user and writes one immutable snapshot. A query
does the same, saying so on stderr, when it finds no snapshot, one it cannot read, or one the NTFS
journal no longer reaches, and then answers. On the development machine that took 172 s for
1,083,190 names on C: (2026-11-19); it happens on first use and after the snapshot has gone unused
for longer than the journal's history.

With no drive operands, indexing selects fixed local NTFS drives with drive letters; a query that
rebuilds keeps the drives its snapshot covered. Explicit operands are drive letters (`C:` or
`C:\`), not arbitrary directories. Network drives, non-NTFS filesystems, and USN record versions
other than V2 are unsupported. A drive without an existing USN journal fails explicitly rather than
changing its configuration.

- Names are what the ordinary user can list. From an administrator terminal the desktop shell's
  unelevated token is used, which must belong to the same account; with no unelevated desktop shell
  (user account control off, or a headless host) nothing is listed or brought up to date, since it
  would be with administrative visibility, and the query exits 2 naming `--as-indexed`.
- Inaccessible or vanished directories and what is below a reparse point are excluded and counted.
  Reparse entries themselves can appear in results; their targets are not traversed.
- Hard-link names and ordinary Unicode names are included. NTFS names containing unpaired UTF-16
  surrogates or ASCII control characters cannot be represented as UTF-8 output lines; those entries
  (and subtrees below such directory names) are excluded and counted, not silently substituted.
- The default snapshot is `%LOCALAPPDATA%\Forge\seek\index.bin`, with a protected ACL granting
  access to that user and SYSTEM. An exclusive sibling lock prevents simultaneous builds, and atomic
  replacement lets a search finish against the previous snapshot. The snapshot, its overlay, the
  lock and their temporary files are never names. No file contents are read or cloud placeholders
  hydrated.

### Queries bring the snapshot up to date

Every snapshot records, for each volume, the journal position it is complete up to. A query reads
the journal from there as an ordinary user (`FSCTL_READ_UNPRIVILEGED_USN_JOURNAL`, which reports file
IDs and no names), asks Windows what each touched ID is called now, and applies the difference:
created, renamed and deleted names, every hard-link name, and everything below a directory that
moved. A directory whose permissions changed is listed again. It then searches the snapshot and
those changes as one list. The snapshot file is never rewritten by a query; the changes are saved
beside it as `index.bin.overlay`, and the next query reads the journal only from where the last one
stopped.

- A name counts only when every directory above it can be listed by the user, as in a fresh
  snapshot: a file inside a directory the user cannot list still opens by ID, and is left out.
- The journal keeps a limited history (2.2 days on the development machine, measured 2026-11-17).
  A snapshot whose position the journal no longer holds is rebuilt by listing, as above. A query
  never answers from stale names unasked.
- `--as-indexed` searches the snapshot exactly as it was indexed, without reading the journal, and
  says so on stderr. It never builds: with no snapshot, or one it cannot read, it exits 2.
- Snapshots written by v0.5.8 and earlier (format 1) carry no file IDs and cannot be read, so the
  first query with this version replaces one by listing.
- Those versions also had `--watch` and an `--index` that read the MFT from an administrator
  terminal. Both are gone: a query reading the journal itself made the watcher unnecessary, and
  listing as the ordinary user made the administrator unnecessary.

### Search and options

Quote a query containing spaces. Ranking prefers exact basenames, prefixes, substrings, then fuzzy
subsequences; only then does it fall back to the full path. A query with `/` or `\` searches the
full path directly. Fuzzy matches preserve character order: `frgcpp` can match `frameGraph.cpp`.
Ties use skipped characters, match position, candidate length, then the original path.
Matching uses invariant Unicode lowercase, not accent removal or Unicode normalization.

| Option | Meaning |
| --- | --- |
| `--database PATH` | Override the snapshot file for either indexing or queries. Its parent must already exist; index writes reject reparse-point parents. |
| `--top N` | Return at most 1..10,000 results; default 20. Search only. |
| `-j N`, `--jobs N` | Use at most 1..64 workers; default up to four logical processors. Volumes are independent jobs. Searches use at least 25,000 entries per worker, keeping small indexes serial. |
| `--as-indexed` | Search only: use the snapshot as it was indexed, without bringing it up to date from the journal. |
| `--` | End option parsing, for a query starting with `-` or named `--help`. |
| `--help`, `-h` | Print the full command contract and examples. |

stdout contains paths, one per line. stderr contains snapshot timestamp/age, entry count, whether
it was brought up to date and how many file IDs had changed, progress, exclusions, and errors.
Exit 0 means matches, successful
indexing, or clean cancellation; 1 means no matches; 2 means an error or unsupported platform.
Failed publication preserves the previous snapshot.

### Development and measurements

```powershell
bash toolkit\build.sh --seek
.\toolkit\build\tests.exe --seek
.\toolkit\build\tests.exe --seek-benchmark
```

The benchmark builds synthetic absolute paths and measures the complete in-memory validation,
ranking, and top-20 selection; it excludes CLI startup, mapping/page faults, and initial indexing.
It interleaves five runs at each worker limit and reports the minimum. Output ordering must agree
with the serial reference in every run. These are not `find` traversal benchmarks.

On this Windows development machine (Intel Core i5-1035G4, 4 cores/8 logical processors, optimized
clang-cl 23.1.1 build), the 100,000-name/12,355,812-byte fixture measured:

| Query | 1 worker | Up to 4 workers |
| --- | ---: | ---: |
| `frgcpp` | 47.222 ms | 17.717 ms |
| `not-present-xyz` | 42.168 ms | 13.308 ms |

An earlier run starting workers for a 10,000-name index regressed `frgcpp` from 3.421 ms serial
to 4.883 ms with two workers. The conservative 25,000-entry worker grain avoids that small-index
overhead. These observations describe this dataset and machine, not guaranteed latency or
performance versus Everything or `find`. Earlier runs of the parallel-validation implementation
measured 27.975/10.633 ms for `frgcpp`; the spread illustrates shared-machine variability.

The final build was also exercised against a real C: snapshot on Windows 11 Home, build 26200:
1,085,733 names, 296,474,018 bytes. Three interleaved runs, without an active watcher, measured
the following minimum complete process times (startup, mapping/validation, search and output):

| Invocation | Minimum |
| --- | ---: |
| `forge seek seek.cpp --jobs 1 --top 10000` | 1,046.226 ms |
| `forge seek seek.cpp --jobs 4 --top 10000` | 426.200 ms |
| GNU findutils 4.7.0: `find -P 'C:\' -xdev -iname seek.cpp` | 41,669.664 ms |

This is **warm indexed lookup versus a directory traversal**, not a comparison of initial scans.
Seek's capped fuzzy results and find's exact-basename results are different contracts: filtering
seek's output to the exact basename produced the same single path as find, and seek's complete
ranked output was byte-identical with one and four workers. Find exited 1 with 373 filesystem
errors; matching target paths agreed, not necessarily complete filesystem coverage.
No performance claim against Everything has been established.

With queries bringing the snapshot up to date first (2026-11-19, same machine, a snapshot of C:
built by `forge seek --index` from an ordinary terminal: 1,083,190 names, 299,860,460 bytes, 172 s),
three interleaved rounds of one query, minimum complete process times:

| Invocation | Minimum |
| --- | ---: |
| `forge seek restriction.cpp` (brought up to date) | 507 ms |
| `forge seek --as-indexed restriction.cpp` | 453 ms |
| `where /r C:\Users\<user>\Devel restriction.cpp` (136,476 files) | 2,529 ms |
| Git Bash `find <same tree> -iname restriction.cpp` | 3,630 ms |

Seek searched the whole drive, the other two one tree of it. Bringing the snapshot up to date
costs about 50 ms here when few files changed. Before entries were selected by file ID and by
bisection, the same step read and validated every path twice and cost about 1,240 ms (1,706 ms for
the query). On that drive the query then found a file created seconds earlier, a file inside a
directory renamed after the file was made, neither once they were deleted, and
`toolkit\retro.cpp` first for `toolkit/retro.cpp`, the file a 35-day-old snapshot had missed.

## Build

```
bash toolkit/build.sh
```

On Windows (Git Bash) it finds clang-cl 23 or newer (the major version of the LLVM forge formats with,
`clangFormatVersion` in `forge.h`) in `%LOCALAPPDATA%\toolchains\llvm-23.1.1\bin`, on `PATH`, in
`C:\Program Files\LLVM`, or in the newest Visual Studio or Build Tools install; on Linux it finds clang++
23 or newer in `${XDG_CACHE_HOME:-~/.cache}/toolchains/llvm-23.1.1/bin` or on `PATH`. Nobody sets a path.
The Windows link uses that LLVM's lld-link, and the build passes `/winsysroot` when
`%LOCALAPPDATA%\toolchains\msvc-<msvcToolsVersion>` exists: the MSVC and Windows SDK headers and libraries
`bash toolkit/fetchMsvc.sh` offers to fetch on a machine with no Visual Studio; with `--force` it fetches
there too, so the build uses the pinned standard library and a header it does not include itself fails
everywhere (CI does this). The build prints which standard library it uses. `forge` itself sets `INCLUDE`
and `LIB` to that directory for its own process when `INCLUDE` is unset, so the commands that parse or
compile C/C++ find the standard headers there too.
On a new machine, `bash toolkit/fetchLlvm.sh` puts the pinned LLVM in the first of those: it checks free
disk space and the archive's sha256, and unpacks the tools and runtimes Forge uses, plus
`clang-query`, `llvm-cov` and `llvm-profdata` so other C/C++ builds on the machine use the same set (on Windows
also the OpenMP runtime, `libomp.dll` and `libomp.lib`, which `clang-cl /openmp` links against). An existing
install that lacks any of these is fetched again.

Forge builds itself with `forge plan run` (see "forge plan"). `build.sh` writes `build/plan.json`: one
compile task per object, with its depfile, and one link task per binary. Each compile's inputs are its
source and `build/toolchain.key`, which holds what else steers the compiler: its path, file identity and
version, and the environment variables it reads (`PATH`, `INCLUDE`, `LIB`, `CL` and the rest); the
depfile adds the headers. The plan runs with `-j N` (default: the available CPUs) and `--cache` set to
`%LOCALAPPDATA%\forge\buildCache` (`${XDG_CACHE_HOME:-~/.cache}/forge/buildCache` on Linux), which every
worktree on the machine shares. Objects do not depend on the checkout's path: their argv paths are
relative, `/Brepro` zeroes the COFF timestamp, and `/clang:-ffile-compilation-dir=.`
(`-ffile-compilation-dir=.` on Linux) records `.` as the compilation directory. `-fdebug-compilation-dir`
alone is not enough: clang 23.1.1's driver still passes `-fcoverage-compilation-dir=<cwd>`, which the
CodeView build-info record keeps. So a second worktree at the same commit, built with the same
toolchain key (the same compiler and environment, `PATH` included), restores every object and
compiles nothing. `compile_commands.json` lists the commands without these flags, which serve only
the cache. Links stay out of the cache (`"cache": false`): lld-link makes the PDB's source paths
absolute with the directory it links in, so a linked binary belongs to its worktree. The test
sources (`tests.cpp` and a `<name>Tests.cpp` per source) compile once, with `FORGE_TESTS` defined,
into `tests` only; every other source compiles once into both binaries, and a second time with
`FORGE_TESTS` when the macro reaches it.

The plan's driver is the previous build's `build/forge.exe` (`build/forge` on Linux), else the main
working tree's (the first entry of `git worktree list --porcelain`), the first whose `forge plan run
--help` offers `--cache`. It is copied to `build/driver/` so that linking `forge.exe` never replaces the
running binary. When neither is usable (a fresh clone, CI, a main working tree built before the plan),
or with `--bootstrap` (for a driver whose own `plan run` is broken), a plain job loop with no freshness
check compiles forge's sources into `build/bootstrap/` and links a driver from them. The plan then
runs as usual: the bootstrap's objects are not its outputs, so forge's sources compile a second time
unless the cache holds them. Delete `build/plan` (`build/san/plan` for `--san`) to run every task
again, restoring what the cache holds; delete the cache too to compile everything.

Measured 2026-12-10 (i5-1035G4 laptop, 4 cores, 7.6 GB, Windows 11, clang-cl 23.1.1, `-j 4`, one
build at a time; times from the start of `build.sh`; edit and no-op rows are the minimum of 3 runs
interleaved with the previous `build.sh`, which compared each object's dependency times in bash):

| Build | First compile | Compiles | Links | Tests start | Previous: first compile, tests |
|---|---|---|---|---|---|
| Fresh worktree, empty cache | 270.7 s (bootstrap 268.2 s) | 94 in 485.9 s | 2 | 759.2 s | |
| Second worktree, same commit | | 0, 94 restored | 2 | 10.4 s | |
| One test source edited | 1.3 s | 1 in 3.5 s | 1 | 6.4 s | 17.0 s, 23.7 s |
| Nothing changed | | 0 | 0 | 1.6 s | none, 21.1 s |

The previous script also linked both binaries every time. With nothing changed the plan run takes
0.5 s: it reads and hashes 336 MB, mostly the 94 objects (304.5 MB) the two links take as inputs.
Run alone, it took 537 ms where ninja, comparing modification times over the same tasks and
headers, took 39 ms (`forge bench`, minimum of 10 interleaved pairs).

`build.sh` builds Forge and its tests
(C++23; `/O2 /MT /W4 /WX` with clang-cl, `-O2 -Wall -Wextra -Werror -static-libstdc++ -static-libgcc` with clang++), and runs the
tests; a compile error, a warning or a failed test fails the build. The Windows `forge.exe` needs no DLL
beyond Windows' own; the Linux `forge` needs only glibc, one that has every symbol version it references (`forge inspect
build/forge` lists them; CI's package-check fails unless the highest is the glibc the package's
README names): forge keys loads libclang, which cannot be loaded into a fully static binary.
On Windows `forge.exe` loads only `kernel32.dll` and `ntdll.dll` (which every process has) at
startup and delay-loads the rest: ADVAPI32, dbghelp, USER32, SHELL32, IPHLPAPI, WS2_32, CFGMGR32,
POWRPROF and RstrtMgr each load at a command's first call into them (`build.sh`'s `delayLoaded`).
Measured 2026-12-04 (i5-1035G4 laptop, other agents' builds running, `forge bench --runs 40`, old and
new binary interleaved, min/median ms): `--version` 38.6/55.7 before, 28.9/43.2 after; `format --help`
53.4/60.9 → 37.3/43.1; `json shape` on a 27-byte file 55.5/63.5 → 37.2/43.2; `ps`, which still loads
the DLLs it calls, 55.1/77.3 → 47.3/65.7. `forge --version` now loads 5 DLLs, as a static-CRT hello
world does, instead of 29, and runs within 2 ms of one. If a delay-loaded DLL fails to load or lacks
the function called, forge prints `forge: cannot load <dll> for <function>: Windows error <n>` (or
`<dll> has no <function>`) and exits 1. The `--inspect` tests fail if any other DLL becomes a startup
import again.
`bash toolkit/build.sh --help` lists the test selectors. Pass one, such as `--tidy` or `--opt`, to
build the same binaries but run just that suite and skip the Windows memory self-tests. Without a
selector, the full suite runs.

### Sanitizer builds

```bash
bash toolkit/build.sh --san          # run all native tests with ASan and UBSan
bash toolkit/build.sh --san --json   # run just the JSON tests with both sanitizers
```

`--san` enables AddressSanitizer and UndefinedBehaviorSanitizer on Windows x64 (Git Bash,
`clang-cl`) and Linux (`clang++`). Sanitizer findings fail the run. The instrumented binaries
and their build files go in `toolkit/build/san/`; your normal executable, `PATH`, and
`compile_commands.json` are unchanged. On Windows the script copies the needed ASan DLL next
to the binaries so they can be run directly. Windows disables ASan's stack-use-after-return
check because the pinned compiler can crash during C++ exception unwinding with it enabled;
other ASan and UBSan checks remain enabled. Sanitized binaries are for debugging, not for timing
benchmarks or deployment.

The build generates `version.h` in the selected output directory from Git metadata
(`git describe --tags --always --dirty`). Native CI checks out full history. Windows builds also
emit development PDBs and run `forge.exe memory --self-test` before the full suite.
[memory.cpp](memory.cpp) is compiled on both platforms, with an
unsupported-platform stub on Linux. The Windows public archive still contains only `forge.exe`.

## forge format

```
forge format                    the lines that differ from HEAD (staged and unstaged); untracked C/C++ files whole
forge format --all              every tracked C/C++ file in the repository
forge format <path>...          the named files, whole
forge format --changed <path>...  only lines differing from HEAD within the named files (untracked files whole)
```

It formats `.c .h .cc .cpp .hpp .cu` files: clang-format with the `.clang-format` at the top of the
file's git repository, or with forge's built-in style when there is none or the file is in no
repository, then comment paragraphs reflowed to the style's `ColumnLimit`, repeated until a pass changes nothing (at
most 3 passes). The bare form and `--all` run inside a git repository; on a clean tree the bare form
changes nothing and says so. Each file keeps its line endings and any UTF-8 byte-order mark, and is written only if its bytes
change, through a temporary file, so an interrupted run never leaves a truncated file.

- stdout: the path of each file whose bytes changed, one per line.
- stderr: the file and worker counts, each error, and `<C> changed, <U> unchanged, <E> errors`.
- Exit 0 on success, 1 on any error. An error names the file and the cause and leaves the file
  untouched.
- Add `--check` to any form to list the files that would change without writing them. Exit 1
  if any file would change or an error occurs, 0 otherwise.

The comment width is the effective `ColumnLimit` that `clang-format --dump-config` reports for the file
(so `BasedOnStyle`, nested files and per-language sections count; one run per style and file extension,
cached). `ColumnLimit: 0` (no limit, forge's built-in style) reflows comments to 100, since comments need
some width; the built-in style runs no extra process. `ReflowComments: false` (`Never`) turns forge's
reflow off as well as clang-format's; `IndentOnly` (the built-in style's) and `Always` keep it on.

The reflow fills only prose. A paragraph (comment lines between blank ones) is left as written when
any line holds aligned columns (`|`, `+--`, an arrow, box drawing, or a gap of two or more spaces
between words that does not follow `.` `?` `!` or `:`), when it is an indented block (its first line
starts two or more columns right of the comment's body text, as commands and formulas set off from
prose do; such a paragraph is neither filled nor broken, even past the limit), when a later line
starts two or more columns right of its first, or when a line is a ruler, code, a numbered or
bulleted item, a Doxygen tag, a list intro, a `TODO`-style label or a URL; a tool directive
(`clang-format off`, `NOLINT`) leaves the whole comment alone. clang-format's own
`ReflowComments: Always` (LLVM's default) still breaks any comment line over the limit, indented or
not, and joins the rest into the next line; `IndentOnly` leaves that to forge.

It needs `git` on `PATH`, and clang-format 23.1.1: on Windows in `%LOCALAPPDATA%\toolchains\llvm-23.1.1\bin`,
on `PATH`, in `C:\Program Files\LLVM\bin`, or under Visual Studio; on Linux in
`${XDG_CACHE_HOME:-~/.cache}/toolchains/llvm-23.1.1/bin` or on `PATH`. Any other version is refused with a
list of every clang-format found.

## forge spell

```
forge spell                     comment words on the lines that differ from HEAD; untracked C/C++ files whole
forge spell --all               every tracked C/C++ file in the repository
forge spell <path>...           the named files, whole
forge spell --changed <path>... only comment words on lines differing from HEAD within the named files
```

It checks the words in the comments of the files `forge format` would take, and writes no file.

- A word is known when `english.txt` lists it (SCOWL's English Speller Database: size 85, US, GB,
  Canadian and Australian spellings, variant level 8; its header holds the licence), when
  `words.txt` lists it, or when it is an identifier in the checked files' code, matched ignoring case,
  whole or by its camelCase and snake_case parts.
- English rules add the possessive and `'d` of a known word (`widget's`, `users'`, `calloc'd`), and
  the regular forms of a `words.txt` word or identifier that `english.txt` does not list: -s, -es,
  -ies, -ed, -er, -est, -ing, -ers, -ings and -ly, spelled by the rules for a final e, y, ie and o and
  for doubling the last consonant. A word `english.txt` lists keeps only the forms it lists, so
  `commit` never gives `commited`. There is no prefix rule; `spell.cpp` records the measurement.
- A chunk between spaces is skipped as code when, after its surrounding punctuation, it starts or ends
  with a hyphen or holds anything but letters, apostrophes and hyphens (`e.g.`, `foo_bar()`, `x86`,
  URLs, `@param`, `--all`). Words under 3
  letters are not checked. A camelCase word not known whole is checked by part; an all-capitals word
  may take a plural s (`GPUs`).
- stdout: `<path>:<line>:<column>: <word>` for each unknown word, the column in code points.
- stderr: each error and `<F> files, <W> words checked, <S> skipped as code, <U> unknown, <E> errors`.
- Exit 0 when every word is known, 1 on any unknown word or error.

## forge claims

```powershell
forge claims .\toolkit\spell.cpp
forge claims --text "The function does not modify the buffer unless validation succeeds."
'Q only if P.' | forge claims --stdin
```

An offline, deterministic **conditional-claim inspector**, not a general grammar checker.
It writes no files, calls no model or service, and does not verify comments against code.
Pass one or more C/C++ file paths (`.c .h .cc .cpp .hpp .cu`) to inspect their comments,
`--text` with exactly one plain-text argument, or `--stdin` to read plain text through EOF.
The modes cannot be combined. Unlike `spell`, it has no changed-lines or `--all` mode.
Input must be UTF-8; a BOM and CRLF endings are accepted.

The parser recognizes these bounded patterns, ignoring capitalization:

| Pattern | Interpretation |
| --- | --- |
| `If P, Q` / `If P, then Q` / `Q if P` | `P => Q` |
| `Q only if P` | `Q => P` |
| `Q if and only if P` / `If and only if P, Q` | Both directions |
| `Unless P, Q` / `Q unless P` | `NOT P => Q` (inclusive "unless") |

`A => B` means A is sufficient for B, and B is necessary for A; it does not generally
mean B is sufficient for A.

Clauses are **opaque propositions**: recognizing a connective does not establish that its
clauses are grammatical, true, equivalent to other wording, or correct descriptions of code.
For example, `P` and `Q` above can be literal symbolic names. Natural-language conditionals
can have temporal, causal or counterfactual readings that this material-implication model
does not capture. In particular, "unless" does not assert that the exception guarantees an
opposite outcome.

One explicit negation per clause is supported: `not` immediately after `am/is/are/was/were`,
`do/does/did`, `has/have/had`, `can` or `will`, plus their ordinary `n't` contractions,
`can't`, `won't`, and `cannot`. For example, `does not modify` becomes the negation of
`does modify`; lexical opposites such as `empty` and `nonempty` are not inferred.
Nested conditions, additional clauses, coordination, quantifiers (`all`, `any`, `never`,
etc.), relative clauses and unsupported negation scope are reported as **ambiguous**.
Unrecognized sentences, complex punctuation, code/quoted forms and non-ASCII clauses are
**unsupported**. This deliberately conservative vocabulary is not a full English parser.

Sentences end at `.`, `?` or `!` followed by whitespace or EOF; a blank line also ends a
fragment. Wrapped lines are joined. Period abbreviations and embedded code are not fully
understood, so inspect the displayed sentence before trusting its interpretation. Consecutive
`//` comments separated only by one newline and indentation are joined; block comments may
use a leading `*` on continuation lines. Code and string literals are not inspected.

stdout gives `<input>:<line>:<column>: <status>: <sentence>`, followed by an explanation.
Locations are 1-based, with code-point columns in the decoded input. Recognized claims show
their implication, equivalent contrapositive, and (except for biconditionals) converse and
inverse not implied **by that conditional alone**. `NOT [clause]` is logical negation, not
a suggested English rewrite. Identical propositions are noted instead of claiming their
converse is not implied. Ambiguous/unsupported results explain why no interpretation
was produced. stderr gives input errors and counts for all three statuses.
Exit 0 means analysis completed, including ambiguous/unsupported results; exit 1 means a
usage, reading, encoding or comment-lexing error. It never silently classifies uncertainty
as a proof or a grammar error.

For development, `bash toolkit/build.sh --claims` builds Forge and runs the focused claim
tests; the normal build also includes them.

### Experimental local grammar foundation

```powershell
forge claims --grammar --text "The list of entries are empty."
forge claims --grammar .\toolkit\spell.cpp
'The buffer is not empty.' | forge claims --grammar --stdin
```

`--grammar` must be the first option after `claims`. It selects a small grammar-analysis
stub **instead of** the conditional interpretation; the default claims mode is unchanged.
It reuses the same UTF-8 input handling, sentence/comment extraction, locations and exit
codes. Findings are suggestions, not build failures: exit 0 means the analysis completed,
not that the text is grammatical.

The local parser exposes structured C++ results (`GrammarAnalysis`, `GrammarParse` and
`GrammarDiagnostic`) and explains the subject head, noun number, finite verb, predicate
adjective and explicit `not` scope. For example:

```text
subject head: list (singular)
of-phrase head: entries (plural; not the subject)
finite verb: are (plural)
finding [subject-verb-number]: Possible subject-verb disagreement ...
```

The supported skeleton is a noun phrase, optionally `of` another noun phrase for a
`list/lists` subject, followed by `is/are/was/were`, optional `not`, and one adjective.
Determiners are `the/a/an/this/that/these/those`; singular count nouns require one,
while plural nouns may stand alone. The fixed noun pairs are buffer/buffers, list/lists,
entry/entries, item/items, value/values, result/results, function/functions,
operation/operations, element/elements, pointer/pointers, child/children and index/indices.
Adjectives are empty, valid, ready, available, unchanged, null, full, safe, known, complete,
enabled and disabled. Matching ignores case.

Unknown words or constructions are **unsupported**, not spelling or grammar errors.
No plural is inferred merely from a final `s`. Context-dependent nouns such as `data`,
coordination, conditions, relative clauses, quantifiers, conflicting determiner/noun
number and multiple negations are **ambiguous**, with no agreement diagnostic emitted.
Other `of` constructions are deliberately deferred because partitives can have different
agreement rules. Punctuation other than an optional final period, contractions and non-ASCII
words are not yet supported.

This is a foundation for extending explicit grammar rules, not a general English parser:
it does not check articles (`a` versus `an`), every grammatical constraint, sentence meaning
or code behavior. No findings means only that the supported subject-verb number check
found no mismatch. There are no LLM hooks, model downloads, network calls or automatic edits.
Grammar regressions are included in the focused `--claims` tests.

To accept a word, add it to `toolkit/words.txt` and rebuild: both lists are compiled into forge.exe.
It needs `git` for the bare form and `--all`.

## forge inspect

```
forge inspect <path>...   read PE files, or directories of them, and print JSON
```

It reads PE32+ and little-endian ELF64 files (x86-64 and AArch64), on Windows and Linux alike: each
`<path>` is inspected as a file whatever its name, or, if it names a directory, every regular file below
it (recursively, including links to files, not into linked directories) is inspected in sorted
report-path order, skipping any that is neither PE nor ELF. A PE report's `needed` entry resolves to
another file this run also read when one sits beside the importer (case-insensitive), never elsewhere;
an API set (`api-ms-` or `ext-ms-`) never resolves, since Windows maps those names itself. An ELF
report's `needed` entry resolves through its `DT_RUNPATH`, or its `DT_RPATH` when there is no
`DT_RUNPATH` (the loader ignores `DT_RPATH` once `DT_RUNPATH` exists), each directory's `$ORIGIN` and
`${ORIGIN}` expanded to the importer's own directory and matched against another file this run also
read; a needed name holding `/` is never searched. Neither ever searches `PATH`, `LD_LIBRARY_PATH` or a
system directory, so the answer never depends on the machine. Report paths always use `/`, even on
Windows.

- stdout: one compact JSON document, `{"files":[...]}`.
- stderr: each error as it is met, then `<R> read, <S> skipped, <E> errors`.
- Exit 0 when every path was read, 2 when any could not be or is not supported; there is no exit 1,
  since inspect checks nothing.

Live machine diagnostics (`--resolve` and `--path`, explicitly opt-in so bare `forge inspect` stays
machine-independent):

```
forge inspect --resolve [--search-dir <dir>...] [--follow-system] [--text] <binary>...
forge inspect --path [--text] [<name>...]
```

- `--resolve` walks the live PE/ELF loader search order (`appDir`, `--search-dir`, Windows
  `System32`/`Windows` + `PATH`, or ELF `DT_RPATH` / `LD_LIBRARY_PATH` / `DT_RUNPATH` + system lib
  dirs) to diagnose missing transitive libraries (`STATUS_DLL_NOT_FOUND` `0xC0000135`, separating
  advisory `missingDelayLoads`), 32-vs-64-bit collisions (`STATUS_INVALID_IMAGE_FORMAT` `0xC000007B`,
  noting any valid copy shadowed later in `PATH`), missing imported symbols or PE ordinals
  (`STATUS_ENTRYPOINT_NOT_FOUND` `0xC0000139`), missing ELF `.gnu.version_r` versions, and shadowed
  libraries (147.9 ms on `forge.exe`, i5-1035G4, Windows 11). System libraries are verified as leaf
  providers unless `--follow-system` is passed. Exit 0 clean, 1 findings, 2 bad args/unreadable root.
- `--path` audits `PATH` directories (`missing`, `not_directory`, `duplicateOf`, and Windows `setx`
  1,024-char truncation warning) and locates named tools/DLLs or scans all `PATH` directories for
  shadowed executables with PE/ELF architecture tags (138.7 ms single query, 196.0 ms full 40-dir
  `PATH` audit, i5-1035G4, Windows 11). Exit 0 ok, 1 named target not found, 2 bad args. Test
  selector: `bash toolkit/build.sh --inspect`.

## forge similar

```
forge similar <file>:<first>-<last> ...              groups that cover each range
forge similar --changed                              the same, for lines changed since HEAD and untracked C/C++ files
forge similar --base <rev>                           branch-added/modified lines versus existing code
forge similar --all                                  audit: every group in the repository
forge similar --source <any of the four forms above> copies on the parser's trees, nothing compiled
forge similar --changed --cross-file --min-bits 50 --top 10 --text
forge similar --like <file>:<first>-<last> ...       function-level IDF-weighted IR shingle similarity
forge similar --explain <left>:<a>-<b> <right>:<a>-<b>  align one clone pair for review
forge similar --find <query> [--top N] [--lang L] [--exclude PAT ...] [--text]  existing helpers by name, misspelling, intent or types
```

It finds code that does the same work under other names (a helper written twice, a loop copied and
edited) and lets agents search existing helpers *before* writing new code. For IR modes, each
translation unit in `compile_commands.json` (found at the repository root, the working directory or
`build/`, or named as a file or directory by `--compile-commands P`; both `"arguments"` arrays and
quote-aware `"command"` strings) is compiled to LLVM IR with the pinned clang (`-O2 -gline-tables-only -emit-llvm`) in
the database entry's `directory` (so relative `-I` flags resolve). Its front end runs once, with
the entry's flags less its output and dependency-file options (as forge opt, cache gaps and
buildtime compile it; an `@response` file is an error, so expand it in the database), to bitcode
(`-Xclang -disable-llvm-passes`); the optimiser then runs on that
bitcode twice, as built and with every function marked `noinline` (`-mllvm
-force-attribute=noinline`, which gives the IR of `-fno-inline`). Those are the two passes.
Vectorisation and unrolling are off (`-fno-vectorize -fno-slp-vectorize
-fno-unroll-loops`). Every entry of a source the database lists more than once (built with
different `-D`, say) is compiled, so code only one configuration builds is compared too; a place
several entries compile is one occurrence, as any two occurrences with the same file and lines are.
Each entry's cache files are named by its arguments as well as its source, so entries compiled at
once never write the same file. `--explain` compiles a source's first entry.
The IR is read as canonical tokens: names, integer/float/hex constants, and
block order are gone, a foreign library call inlined into the code is one token, unwind-only
cleanup pads are skipped, and only the unit's own functions are read. Parsed canonical tokens are
cached in compact binary form under `build/similar/*.tok` (intermediate `.ll` files are removed).
Successful exact scans also cache clone groups in `build/similar/groups.index`, keyed by the
canonical token corpus, and `--like` caches its shingle corpus in `build/similar/shingles.index`.
If the corpus is unchanged, the scan skips suffix-array matching and IR-BPE training. A run that
compiles nothing validates one manifest, `build/similar/manifest.bin` (drivers, unit arguments,
dependency hashes and directory listings), instead of every unit's cache; warm `--all` on Forge's
24 units takes 0.053 s by the summary's clock against 0.481 s without it (`docs/similar.md`). An
invalid manifest or index is ignored and rewritten; one over the size cap is never written.
Corpus-wide deterministic **IR-BPE** idiom compression (`minFreq = 8`, `maxMerges = 1024`) collapses
ubiquitous boilerplate (such as fluent `JsonWriter` chains or repeated error-return idioms) into
low-weight idiom tokens while keeping rare 2–7 copy clones at full weight. Dominant line-cluster
attribution prevents own-file inlining from creating multi-hundred-line bounding boxes. Workflow
and limits: [`docs/similar.md`](../docs/similar.md).

- `<file>:<first>-<last>` / `--changed` / `--all`: exact left-maximal IR repeats ($\ge 4$ tokens)
  scored in bits. `--all` suppresses groups subsumed by a stronger group (strict containment or
  $\ge 50\%$ line-span overlap).
- `--base <rev>`: review committed changes from the single local merge base of `<rev>` and
  `HEAD`, not from the base branch's tip. The JSON includes the resolved `base`, `head` and
  `mergeBase` commit IDs, followed by `groups` with `bits`, `tokens`, `here` (branch occurrences
  with matching IR on an added or modified line), and `occurrences` (unchanged counterparts on
  `HEAD`). Branch-only and existing-only groups are omitted, as are pure renames and deletions
  on the `here` side. Use a clean, full tracked checkout and regenerate the compile database for
  `HEAD`; generated build inputs may still affect compilation but are not reported as committed
  occurrences. No Git fetch or checkout is performed. In CI, a successful query exits 0 even if
  it finds clones; check `groups` separately and treat exit 2 as an incomplete scan.
- On exact queries (source ranges, `--changed`, `--base`, `--all`), `--min-bits N` keeps scores
  at least N (decimals allowed), `--cross-file` excludes single-file groups, `--no-tests` excludes
  groups that lie entirely in test code, and `--top N` caps rows across the entire report (`0` for
  counts only). With triage options, the report includes `total` after filters, `returned`, and
  `truncated` to show whether the cap hid rows. Use `--text` for a compact ranked report.
  - `--no-tests` tells test code by path, the convention `--find` ranks by (`isTestPath`: a
    `test`/`tests` directory, `test_*`, `*_test.*`, `*.test.*` and the like). A group with one
    place outside test code stays whole, and its `--text` row shows that place.
  - Why it exists (this repository's 44 units, one test file, 2026-12-09): 8,824 of the 54,938
    groups lie entirely in `toolkit/tests.cpp`, among them 25 of the 40 highest-scoring and 540
    of the 1,123 at 100 bits or more. With `--no-tests` the 40 highest-scoring are all outside
    test code. `--cross-file` drops the same groups here, since they are in one file (36,921
    groups with or without `--no-tests`); a repository with several test files is not measured.
    The filter adds 10 to 19 ms to a cached `--all` of 161 to 167 ms (i5-1035G4, minima of 9
    interleaved runs).
- `--source` with a range, `--changed`, `--base <rev>` or `--all`, and `[--top N] [--jobs N]
  [--no-tests] [--text] [--candidates]`: duplicated code on the parser's trees (`forge tokens
  --resolved`). Nothing is compiled; as `forge tokens` does, forge may run a gcc outside the
  repository with `-E -v` on empty input to ask its include directories, never one inside it. The engine is
  `match.cpp`; `forge similar --help` gives its rules (units, alphabets, search, refinement, groups,
  lanes, ranking, what is left out).
  - Forms: `--all` lists every entry (a group, with the groups between the same files, or with a
    copy on one of its copies, listed under it). A range, `--changed` (lines changed since HEAD,
    untracked files whole, as `forge format --changed` selects them) and `--base <rev>` (lines
    `<rev>...HEAD` added or modified; a clean tracked checkout and one merge base) list the entries
    with a copy, or a group under them with a copy, on those lines, each with all its copies. The
    whole repository is still parsed and matched; with no selected lines nothing is parsed and the
    summary is `total` 0. The forms that select lines need git; `--all` also runs on a directory
    outside a repository.
  - Files: every C and C++ file of the repository, headers too, as `forge tokens --all` lists
    them, each a unit read with the files it includes: with its entry's include directories,
    macros and language when a `compile_commands.json` at the top lists it. A function two units
    read is taken once; one in a file outside the repository (a system header, a project beside
    it) is left out, its body unread ("Each unit read alone"). Each unit is read again for the arms of
    its own file's conditionals the configuration does not take, so copies in them are found
    (same section; `FORGE_CONFIGURED_ARMS` set reads the configuration's arms only).
  - Units: functions, lambdas and long enough blocks from the parser's trees, and, read from each
    file's text as written (nothing expanded, both sides of every `#if`), macro definitions, `#if`
    and `#elif` conditions and file-scope declarations with an initialiser, each of 12 tokens or
    more (the search window: a shorter unit shares no fingerprint). A declaration of more than 512
    tokens is an initialiser table (a byte array, a lookup table) and no unit, the bound a statement
    has for pairing.
  - Output: JSON on stdout, `{"groups","summary"}`; each group has `lane`, `kind`, `share`,
    `tokens`, `saving`, `acknowledged`, `declarationsDiffer` (the copies shown from their
    declarations do not have one declaration; the share counts the bodies), `members` (`file`, `first`, `last`, `keep`, `test`, and for
    a copy against the first its `kind`, `anchored`, `written`, `exact`, `literals`, `calls`) and
    `related`. The summary has the seconds of each stage, the counts of each (`macroUnits`,
    `declarationUnits` and `conditionUnits` for the units read from text), `groups` (entries
    found), `total` (entries after the selection and `--no-tests`) and `returned` (after `--top`).
    `--text` prints the entries numbered for a reader. Status on stderr.
  - `--top N` (default 20, `0` for all) caps both outputs; `--jobs N` (1 to 256, default one per
    hardware thread) never changes the output; `--no-tests` leaves out entries whose copies are all
    in test files; `--candidates` adds, to the JSON, every pair of whole bodies the search proposed.
  - Refused with a named error: `--min-tokens` (the bar is the engine's: anchors of 30 tokens, or
    half of the smaller unit), and the IR modes' `--like`, `--find`, `--explain`,
    `--compile-commands`, `--min-bits`, `--cross-file`, `--lang` and `--exclude`.
  - History: until 2026-12-16 `--source` was a token-run matcher (runs of 30 or more equal tokens
    of the scanner, with every name and literal one token) and `forge match` was this engine. The
    engine replaced the matcher under the one name; its scanner and lexer measurements are in git
    history.
- `--like <file>:<first>-<last> ... [--top N]`: compares functions via IDF-weighted 4-token
  shingles over IR-BPE-compressed tokens across both passes, catching edited/reordered clones and
  shared loop skeletons even when exact contiguous runs break.
- `--explain <left-range> <right-range>`: aligns the selected source lines and no-inline canonical
  IR. Use it on two reported occurrence spans to see equal, varying, and unmatched material.
  Simple literal, type, and callee substitutions are advisory helper-parameter candidates; the
  reported savings are duplicated lines and pair-local information bits before any helper or
  call overhead. It only compiles the selected units. Ranges are capped at 512 lines and 2,048
  line-attributed tokens each; no files are rewritten.
- `--find <query> [--top N] [--lang cpp|js|py] [--text]`: searches the functions of the
  repository (C/C++ sources **and headers**, JS/TS, Python) for an existing helper. Respects
  `.gitignore`, needs no `compile_commands.json` or LLVM. Repeat `--exclude PAT` to skip files or
  whole directories, e.g. `--exclude "vendor/" --exclude "deps/**"`. Patterns use `.gitignore`
  syntax, without negation, relative to the search root. JSON by default; `--text` prints one
  `<file>:<line>: <signature>  [<match> <coverage> missing <words>]` line per hit
  (`[bm25 0.52 missing send]`; no `missing` part when every concept matched).

  Ranking, lexicographic, with no weight blending its parts:
  1. Functions whose name the query matches, case-insensitively, with whitespace removed
     (`parse unsigned` is `parseunsigned`), by `forge seek`'s scorer (one shared copy, `scoreText`):
     exact, prefix, substring, then in-order subsequence (`prsUInt64` for `parseUnsignedInt64`),
     each by fewest skipped characters, earliest start, shortest name. A subsequence needs a query of
     at least 3 characters: one or two letters occur in order in most names. It also needs a query of
     one word: the letters of several words occur in order in long names (`slurp a file` matched
     `spellCommandReportsUnknownWordsAndPassesCleanFiles` here), so a description matches a name
     only by spelling it out. `forge seek` itself has neither rule.
  2. Then misspelled names (`match` `typo`, with `distance`): the optimal-string-alignment edit
     distance (insert, delete, substitute, swap two neighbours; one edit each) within the bound,
     fewest edits first, then shortest name. A dropped letter is already a subsequence; this tier
     catches a wrong or swapped letter (`parseUnsignde`).
  3. Then the rest by BM25 over camelCase/snake_case-split names (weight 3), adjacent doc comments
     (2), signatures (1.5: parameter and return types find a function whose name and comment share
     no word with the query) and body calls (1), with a half-weight prefix fallback for a query word
     of 4 or more letters. A query word that no function has, that begins no word, and that the
     thesaurus does not list, is scored as the vocabulary words at the fewest edits within the
     bound (`unsinged` as `unsigned`); every such replacement is listed in `corrected` and on
     stderr. A word some function has is never replaced, nor is a thesaurus word (`slurp` is not
     read as `slurm`). Functions outside test code come first, then those a query word matched
     before those only its synonyms matched, each by score.

  **Requests.** A plain-English request (`I need a routine to read a whole file`) is searched as
  its intent:
  - Filler words, the `filler:` line of `toolkit/synonyms.txt` (`need`, `routine`, `function`,
    `to`, `into`, `with`, `the`, ...; 68 words), are left out of BM25 while another word remains,
    and listed in `dropped`. The name tiers still see the whole query, so `format into` names
    `formatInto`. `get`, `set`, `is`, `new` and `all` are not filler: they are parts of names.
    Words of one letter (`a`, `I`) were never BM25 terms.
  - A query word and the other words of every thesaurus group holding it are one concept, one
    BM25 term: its document frequency counts the functions having any member, and a function
    scores by its best member (the one it has most, by field weight), not their sum. A function
    holding two members, or a query listing
    two (`read load`), counts once; a rare spelling (`del`) weighs no more than the common word
    (`delete`). Synonyms match whole words only (no prefix fallback). `expanded` lists, for each
    query word, its synonyms that some function has (`{}` when none); stderr says it too.
  - A function in test code ranks after every other BM25 hit (a name match keeps its place) and
    has `"test": true`. Test code is a path convention, `isTestPath`, shared with `forge deps`
    and `forge impact`: a directory named `test`, `tests`, `__tests__`, `spec` or `specs`, or a
    file named `test_*`, `*.test.*`, `*.spec.*`, `test.*`, `tests.*`, `*_test.*`, `*_tests.*` or
    `*_spec.*`. A test calls the helper it tests and repeats its words, but is not the code to
    reuse.

  **Thesaurus.** `toolkit/synonyms.txt`: one group of interchangeable words per line, lowercase,
  `#` comments, and the `filler:` line; a word may be in several groups (`make` builds and
  creates). It is compiled into forge by `build.sh`, the same loop that compiles `english.txt`
  and `words.txt` into `embedded.cpp`, so nothing is read at run time. 54 groups: build terms
  (`build make compile cmake ninja link`), verbs (`read load fetch slurp`, `write save store
  emit`, `remove delete erase unlink drop del`, `parse decode convert`, `run execute exec spawn
  launch`, `find search lookup locate`, `format print render`, ...), and abbreviations (`dir`,
  `tmp`, `str`, `int`, `cfg`, `arg`, `cmd`, `buf`, `src`, `idx`, ...). It is a programming
  thesaurus, checked against this repository's identifiers: `new` is not with `create`
  (`newSize`, `newPath`, `newVal` mean the newer value), `rm` is not with `remove` (`RmGetList` is
  Windows Restart Manager), `err` is not with `error` (the `Sink err` parameter of most commands),
  and `help usage` is not a group (`TokenUsage`, `subagentUsage`: resource use). A word is two or
  more lowercase ASCII letters, the form a part of an identifier takes; `similarTests.cpp`
  rejects any other, a one-word group, and a word both filler and in a group. To add a group,
  for this repository or another, edit the file and rebuild. That mirrors `forge spell`, whose
  only added words are `toolkit/words.txt` (edited and rebuilt) and the checked files' own
  identifiers; neither command reads a word list from the repository it searches.

  The bound: no edit below 4 characters, 1 edit for 4 to 7, 2 for 8 or more, of the query (names)
  or the query word (BM25). This is a convention (about one edit per four characters, the "auto"
  fuzziness of common text search engines), not a derived constant; it lives in `typoBound` as a
  knob to re-measure. Whether another bound gives fewer false matches here is not measured. The
  distance skips pairs whose lengths differ by more than the bound and computes only the cells
  within the bound of the diagonal.

  Each JSON result has `match`: `exact`, `prefix`, `substring`, `subsequence`, `typo` (with
  `distance`) or `bm25`, `coverage`, `matched`, `missing` and `test`, and a C/C++ definition with
  an attached declaration has `declared` (below; its comment is searched too); the document has
  `corrected` and `expanded` (`{}` when empty), `dropped` and `unmatched` (`[]` when empty).

  **Signal.** Every query returns a full list, so each result says how much of the query it
  answers, as facts with no judgment in them. `matched` and `missing` are the query's concepts BM25
  did and did not find in the function, by the scorer's own test (a member in the name, comment,
  declared comment, signature or calls, or a literal word's prefix); each is named by its query
  word, a misspelled word by the word it was scored as (`unsigned` for `unsinged`), and two words
  of one concept joined by `/` (`load/read`). Filler words are not concepts. `coverage` is the
  matched concepts' share of the query's weight, each concept weighing its BM25 inverse document
  frequency $\log((N - n + 0.5)/(n + 0.5) + 1)$ ($N$ functions, $n$ of them having a member), so
  missing a rare word costs more than missing a common one: 1 when every concept matched, 0 when
  none did or the query has no concept (a one-letter query). `unmatched` lists the concepts no
  function has, which stderr also says. A camelCase word is also scored whole
  (`parseUnsignedNumber` as `parseunsignednumber` beside `parse`, `unsigned`, `number`), so a name
  no function has is `unmatched`, or `corrected` when a name is within the bound. Name and typo results carry the same facts, but their
  evidence is the name the query spells, so read them by `match`: `prsUInt64` names `parseUint64`
  as a subsequence at coverage 0.53, missing `prs`. No result is labelled weak: no rule without a
  tuned cutoff tells a right answer from the best guess for a request with no answer
  ("Measured: weak results" below). For an agent: if the best result misses a word the request
  turns on (`send` in `send an email`, answered by e-mail address scanners), the helper is
  probably not here.

  **Definitions.** A body is read at file scope, one brace down (a function inside a JS
  function), and at any depth where a declaration could stand: in a namespace inside a namespace,
  in a class body inside both (`declarationScope` classes every `{`, as for declarations below).
  What a function body holds further down is not read: a local class's method, a lambda two
  braces in.

  A C/C++ header is the statement before the body's `{`: the cleaned text since the last `;`,
  `{` or `}`, however many lines (`cppHeader`). A brace inside parentheses ends no statement (a
  `= {}` default argument, a lambda passed as one), and the lines of a preprocessor directive,
  continuation lines included, are part of none and define nothing. Left out of the header,
  being not the function's: the text before the last blank or comment line outside parentheses
  (a macro on a line of its own; `declarationScope` drops the same, so a macro call above
  `namespace x {` does not make the namespace a body), access labels, function-like macros in
  front (`DEPRECATED("x")`), a requires-clause in parentheses, and the member initializer list.
  The name is the word before the first `(` outside `<...>`. A name with nothing before it is a
  macro call unless it is a destructor, the name of the class whose body it stands in, or
  followed by a member initializer list. JS/TS keeps a header of one to four lines ending at the
  `{`.

  Measured 2026-12-08 on a library written as `namespace A { namespace B {` (881 C/C++ files; one
  codebase, not a sample of codebases): reading only the first brace level gave 622 functions,
  nested scopes 5,853. Declarations attached to a definition went from 183 to 3,231, those
  without one from 4,155 to 946. Three method names with 28, 7 and 19 qualified definitions in
  its source files (counted by a regular expression, not by a parser) gave no result before and
  21, 7 and 14 after; the 12 still missed have a header longer than four lines. On this
  repository's toolkit (106 files): 2,421 functions before, 2,803 after, the added ones member
  functions defined in classes inside `namespace {`. The development queries gave 28/36/39 of 41
  (first, top three, top ten) before and 28/35/39 after: `tmp dir` fell from third to fifth
  behind two destructors of test classes that are now indexed, and `find the root of the git
  repo` from sixth to seventh. The held-out requests gave 6/10/13 of 14 before and after.

  Until 2026-12-09 a header was at most four lines ending at the `{`. Measured that day
  (i5-1035G4) against a separate script that lists out-of-class definitions (`Class::name(...)`
  followed by a `{`; a regular expression, not a parser):

  | Source | Files | Listed | Found, four lines | Under another name | Missed | Found, statement |
  | --- | ---: | ---: | ---: | ---: | ---: | ---: |
  | The library above | 881 | 4,233 | 3,241 | 170 | 822 | 4,233 |
  | Three other trees, one holding a copy of a test framework | 274 | 412 | 352 | 13 | 47 | 412 |

  "Under another name" is a constructor named after a base class or a member. The whole index,
  before and after: the library 5,853 and 7,238 definitions, 4,471 and 5,120 declarations (3,231
  and 3,913 attached); the three trees 2,799 and 3,997, 1,163 and 1,593 (858 of the new
  definitions from the macro call above `namespace testing {`, which had left 31 files unread);
  this repository 3,439 and 3,488, 462 and 507 (329 and 337 attached). Definitions no longer
  indexed: 2, 23 and 5, each read: macro bodies in `#define` continuation lines, statements in
  a body (`fs::path dir = fs::temp_directory_path() / (...`), and one constructor now indexed
  with its real body. Of 30 new definitions and 30 new declarations drawn at random from the
  three trees, 30 and 28 are functions; the 2 were typedefs, since refused. The query sets ask
  about this repository only and did not move: 28/35/39 of 41 and 6/10/13 of 14; 4 of 43 result
  lists differ (`tmp dir` fourth, was fifth). Cold index, the minimum of five interleaved runs:
  the library 492 ms and 683 ms, this repository 240 ms and 258 ms.

  Not handled, each seen in those sources: a definition written `Class:: name`, with a space or
  line break after the `::`, gets no class (20 in the library); a name a macro builds (`void
  F77NAME(dgemv) (...)` is named `F77NAME`); a macro call directly above `namespace x {` with no
  blank line between (1 of 34 scopes with a macro above them); a function whose parentheses do
  not balance (one opened in each branch of an `#if`) is skipped, and the scan resumes after its
  body. Raw string literals: the cleaning reads `R"(...)"` as an ordinary string, so a quote or
  brace inside one unbalances the scan; in this repository's `tests.cpp`, before the tests were
  split into one file per source, nothing between lines 6,692 and 7,062 was indexed, before and
  after. Not measured: JS/TS headers over four lines.

  **Declarations.** In C and C++ a shared helper's doc comment is usually on its declaration in a
  header, and its definition in a source file has none. So for C/C++ files `extractFileFunctions`
  also reads each declaration (a prototype ending in `;`) with the comment above it, by the same
  header, name and comment rules as definitions. A declaration counts only where one can stand: at
  file scope or in a namespace, `extern "C"` block or class body. Every `{` is classed by the
  statement before it (`declarationScope`), so `std::string s(path);` in a function body or lambda
  is an object, not a declaration. Also refused: an object initialised by a call (`int n =
  count(x)`), with literals (`Widget w(1, 2)`, `std::string s("x")`) or with a braced value
  (`Widget w(Options{})`), a call with no type before the name, a `typedef` of a function type,
  and an `=` after the parameter list other than `= 0`, `= default` or `= delete`. Not
  initializers: the `=` of a template parameter's default (`template <typename T = int>`) and
  the brace of a default argument (`Options options = {}`). Each
  declaration and definition carries `memberOf`: the class body a declaration is in (none for a
  `friend`), or the `X` of a definition written `X::name` (else the class body it is in).

  After the index is loaded, `attachDeclarations` joins them by identity: name, `memberOf` and
  parameter types (`parameterTypes`: each parameter without its default argument and name, a lone
  `void` none, then a member's `const`, `volatile`, `&`, `&&`). A definition gets a declaration
  when it is the only definition with that identity and the declaration is the only one of them
  with a comment, or, none having one, the only one. Anything else is refused: two definitions of
  one identity (an `#if` twin, a fixture's copy, an unrelated function in another file), two
  commented declarations, types that differ (an overload defined elsewhere, or `const _GUID&`
  against `const GUID&`) or cannot be read (a signature cut at 200 characters). A declaration
  with no definition of its name and class (an external API, a fixture) is never a result. Class
  members match exactly: `void put(int)` in `struct Writer` attaches to `void Writer::put(int v)`,
  not to a free `put(int)`. A namespace-qualified definition (`void ns::f()`) is matched as a member
  of class `ns` and so is refused; the three definitions here written `ns::name` are statements the
  definition extractor misreads (`std::find(...)` on a line holding a `{`), not functions, and
  declare nothing. The result carries `"declared": {"file",
  "line", "comment"}`, the header to include and its comment; its own `comment` is unchanged. The
  stderr summary counts declarations, attached, refused and without a definition.

  Measured on this repository (2026-12-08, 136 source files): 461 declarations, 236 with a comment;
  by name and class, 328 declared names have one definition, 10 several (6 overloads that the types
  tell apart: `JsonWriter::number`, `joinPath`, `isTestPath`, `environmentVariable`, two `hash*`
  helpers; 4 with two definitions of one identity: three `#if` twins and `scoreText`'s fixture
  copy) and 101 none (108 of the 114 declarations in `toolkit/fixtures`); 6 definitions have
  several declarations (3 a
  `friend` and the free declaration, `trim` in forge.h and a fixture, `depFunction` in three
  fixtures, `forgeDbgHelpMutex` in two sources). Outcome: 328 attached, 19 refused (4 two
  definitions, 5 several declarations, 4 a second, uncommented declaration of an attached one, 3
  types differing, 3 types unreadable), 114 without a definition. No commented declaration with one
  definition by name differed from it in types. With headers read from the statement
  (2026-12-09): 507 declarations, 337 attached, 40 refused, 130 without a definition. 37 of the
  45 new declarations are constructors and destructors declared in a class body, 32 of them
  `= default` or `= delete`; the breakdown above was not redone.

  The declaration's comment is searched as comment text (weight 2, as the definition's own; not
  again when it is the same text) and counts in document frequency, but is left out of the
  function's length, the weighted word count BM25's length normalisation divides by. Counted in
  the length, a function that gains text ranks lower for words it already matched: `lowered` fell
  from 1 to 9 for `make a string lowercase` on gaining "text with its ASCII capitals in lower
  case", and the change lost more answers than it found. A test
  (`findAttachesADeclarationToTheOneDefinitionItDeclares`) holds both: a function found only
  through its declaration's comment, and two otherwise identical functions scoring the same for a
  word both have when only one has a declaration. Ranks of the
  first right answer, `>10` when not in the top 10, for the queries that moved (shown: the comment
  in `declared` only, the same ranks as before declarations were read; counted in length;
  shipped):

  | Query | Shown | Counted in length | Shipped |
  | --- | ---: | ---: | ---: |
  | `I need a routine to read a whole file into memory` | >10 | 2 | 1 |
  | `I need a routine to slurp a file` | 2 | 4 | 3 |
  | `parse an unsigned integer from text` | 1 | 2 | 1 |
  | `compare two strings ignoring case` | 3 | 3 | 4 |
  | `save bytes to disk without leaving a half-written file` | 4 | 4 | 2 |
  | `quote an argument for the windows command line` | 2 | 3 | 2 |
  | `trim whitespace from a string` | 6 | 2 | 1 |
  | `split text into lines` | 1 | 3 | 1 |
  | `lowercase a string` | 1 | 2 | 1 |
  | `pretty print json` | 2 | 6 | 2 |
  | `parse a json document` | 3 | 1 | 1 |
  | `unified diff of two texts` | 1 | 2 | 1 |
  | `run a program and wait for its exit code` | 2 | 1 | 1 |
  | `find the root of the git repo` | 10 | 6 | 6 |
  | `replace invalid utf-8 sequences` | >10 | 1 | 1 |
  | `format a byte count as a human readable size` | 2 | 4 | 5 |
  | `str to int` | 1 | 1 | 3 |
  | `load a whole file` | 2 | 1 | 1 |
  | `break text into rows` (second set) | 8 | >10 | 8 |
  | `check the bytes are valid unicode` | 10 | >10 | 7 |
  | `launch a child program and wait for it` | 3 | 3 | 2 |
  | `make a string lowercase` | 1 | 9 | 1 |
  | `escape a string for json output` | >10 | 8 | 4 |
  | `compare version numbers` | 5 | 5 | 3 |
  | `load the whole contents of a file` | 9 | 1 | 1 |
  | `is standard input a terminal` | 2 | 4 | 4 |

  | Search | 41 queries: top 1 / 3 / 10 | 14 requests: top 1 / 3 / 10 |
  | --- | ---: | ---: |
  | shown (rejected) | 25 / 34 / 37 | 5 / 8 / 12 |
  | counted in length (rejected) | 25 / 34 / 39 | 5 / 7 / 11 |
  | **shipped** | **30 / 36 / 39** | **6 / 9 / 13** |

  Shown only changes no rank. Counted in length pushed five answers out of the top 3 (`slurp`,
  `pretty print json`, `format a byte count`, `make a string lowercase`, `is standard input a
  terminal`). Shipped pushes three out, each still in the top 5: `compare two strings ignoring
  case` (3 to 4), `format a byte count as a human readable size` (2 to 5), `is standard input a
  terminal` (2 to 4); `str to int` falls from 1 to 3. `forge nudge` on a new
  `parseUnsignedNumber` ("Parses an unsigned decimal integer.") now names `parseUnsignedInt64`
  first. Still out of the top 3: those three, `find the root of the git repo` (6), `turn a string
  into a number` and `delete a directory tree` (>10), and of the second set `break text into rows`
  (8), `check the bytes are valid unicode` (7), `escape a string for json output` (4) and
  `convert wide characters to utf8` (>10). The last is missed by all three variants:
  `utf16ToUtf8`'s comment says "Converts" and "UTF-8", which split into words no query word
  matches. Neither set is held out: the failures that prompted this change were found in them.

  Cost (i5-1035G4, Windows 11, three queries, interleaved, minimum of 9 runs): warm 105 to 114 ms
  before, 117 to 126 ms after; cold (index deleted) 234 to 243 ms before, 252 to 263 ms after. The
  index grew from 700,806 to 822,364 bytes.

  **Index.** Inside a git repository the extracted functions and declarations are kept per file in
  `build/similar/functions.index` (tag, write time, then per file its path, size, modification
  time and functions, then a checksum; written atomically). Declarations are joined to definitions
  after loading, on every run, so an edited header is the only file re-read. A run lists the tree as before, takes
  a file's functions from the index when its size and modification time are unchanged, re-reads
  new and changed files, drops files that are gone, and rewrites the index only when it read or
  dropped something. Size and time are the identity git's own index trusts, with the same hole: a
  file rewritten within the timestamp's resolution of the index write, at the same size, looks
  unchanged. As git does, such a file is not trusted: one whose time is not older than the
  writing run's start by more than 2 s (the existing similar caches' racy window, which covers
  FAT's 2 s timestamps) is re-read on every run until a run sees it older. A truncated, altered or
  other-version index is ignored and rebuilt; the tag changes whenever the layout or what
  `extractFileFunctions` emits does. `--lang` and `--exclude` runs keep the index entries of
  files they do not list. Outside a repository nothing is written. The summary on stderr says how
  many files were re-read and how many came from the index. `build/similar/` holds a `.gitignore`
  of `*`, written by every similar cache, so none of them shows in `git status` of a repository
  that does not ignore `build/`.

  Measured 2026-12-08 on this repository (i5-1035G4, Windows 11; 136 source files, 3,000
  functions, an index of 689,321 bytes), `--find "parse unsigned integer"`, wall time from
  Python `subprocess` and, in parentheses, the stderr summary's clock, minimum of 9 interleaved
  runs: before the index 188 ms (175 ms); cold index 261 ms (249 ms); warm index 113 ms (102 ms);
  warm after touching one file 152 ms (141 ms). `forge bench --runs 20`, before against warm:
  median 214.7 ms to 140.9 ms, -35% (95% interval -38% to -29%). A cold run, and a run after an
  edit, costs more than no index did: in one sampled profile about 35 ms of it is writing the
  index (`FlushFileBuffers` and `ReplaceFileW` in the atomic write all similar caches share).
  Warm, the largest remaining costs are `git rev-parse` finding the repository root (about
  40 ms, a process start) and building the per-query BM25 tables (about 30 ms, of which
  splitting the words is about 11 ms, the most that storing split words in the index could
  save); measured with timers in one temporary build. Scoring with the name tiers, misspellings
  and corrections took 3.7 to 4.1 ms for a query that needs no correction and 5.1 to 10.3 ms for
  one that does (3 runs each).

  On the same queries the warm index's stdout is byte-identical to a cold run's, and four
  multi-word queries that match no name (`parse unsigned integer`, `escape windows command line
  argv`, `read file contents`, `hash bytes checksum`) give the same results in the same order as
  before the change, apart from the added keys. Examples (top hits, `--text`):

  | Query | Top hits |
  | --- | --- |
  | `prsUInt64` (abbreviation) | `parseUint64`, `parseUint64Arg`, `parseUnsignedInt64` (subsequence) |
  | `parseUnsignde` (swapped letters) | `parseUnsignedInt64` first, via `unsignde` corrected to `unsigned` |
  | `unsinged integer` (misspelled word) | `parseUnsignedInt64`, `decodeHeap`, `readUnsigned` (bm25, `unsinged` corrected, `integer` expanded) |
  | `std::optional<std::uint64_t> std::string_view` (types only) | `parseUint64`, `parseUint64Arg`, `parseUnsignedInt64` (bm25, by signature) |
  | `parseUnsignedInt64` | itself (exact), `parseSignedInt64` (typo 2), then `parseUint64` (bm25) |

  A name typo needs the whole name within the bound, so `parseUnsinged` against
  `parseUnsignedInt64` (5 characters longer) is found through the corrected word, not the name
  tier. One or two letters rank every name containing them first (`io`, `ab`).

  **Measured: requests.** 43 plain-English queries against this repository (2026-12-08, the
  commit before this change plus its working tree: 136 source files, about 3,020 functions),
  `--top 10`, each scored by the rank of its first right answer. The right answers were chosen by
  reading the code before the ranking changed; after the first run, 17 queries' lists were
  extended with answers the results showed had been missed (four wide-to-UTF-8 converters, number
  parsers, `writeAtomicIndexFile`, process starters), and both columns are scored with the final
  lists. Two queries have no answer in the repository; their best results are e-mail address
  scanners and `readImage` ("Measured: weak results" asks whether that can be told). The thesaurus
  was written with these queries in view, so this is a development measure, not a held-out one.

  | Query | Before | After |
  | --- | ---: | ---: |
  | `I need a routine to turn a string into a number` | >10 | >10 |
  | `I need a routine to read a whole file into memory` | >10 | >10 |
  | `I need a routine to slurp a file` | >10 | 2 |
  | `I need a routine to print a number with thousands separators` | 7 | 1 |
  | `parse an unsigned integer from text` | 2 | 1 |
  | `make a temporary directory` | 9 | 1 |
  | `check whether a path is ignored by git` | 1 | 1 |
  | `compare two strings ignoring case` | 3 | 3 |
  | `I need a function that writes a file atomically` | 2 | 1 |
  | `save bytes to disk without leaving a half-written file` | >10 | 4 |
  | `convert utf16 to utf8` | 1 | 1 |
  | `turn a wide string into UTF-8` | 1 | 1 |
  | `quote an argument for the windows command line` | 1 | 2 |
  | `split a shell command into words` | 1 | 1 |
  | `trim whitespace from a string` | 10 | 6 |
  | `strip leading and trailing spaces` | 1 | 1 |
  | `split text into lines` | 3 | 1 |
  | `lowercase a string` | >10 | 2 |
  | `pretty print json` | >10 | 2 |
  | `parse a json document` | 3 | 3 |
  | `escape a string for json` | 1 | 1 |
  | `unified diff of two texts` | 2 | 1 |
  | `run a program and wait for its exit code` | 6 | 2 |
  | `spawn a child process` | 2 | 1 |
  | `find the root of the git repo` | 4 | 10 |
  | `check that bytes are valid utf8` | 4 | 2 |
  | `replace invalid utf-8 sequences` | >10 | >10 |
  | `join a directory and a file name` | 1 | 1 |
  | `format a byte count as a human readable size` | 9 | 2 |
  | `edit distance between two strings` | 1 | 1 |
  | `list files changed since HEAD` | 1 | 1 |
  | `hash a string` | 4 | 1 |
  | `tmp dir` | 9 | 1 |
  | `str to int` | >10 | 1 |
  | `repo root` | 1 | 1 |
  | `atomicaly write a file` | 1 | 1 |
  | `valdiate utf8` | 1 | 1 |
  | `sanitise utf8` | 1 | 1 |
  | `delete a directory tree` | 3 | >10 |
  | `compare version strings` | 1 | 1 |
  | `load a whole file` | 3 | 2 |
  | `I need a routine to send an email` | none | none |
  | `resize an image` | none | none |

  Of the 41 queries with an answer, in the top 1 / 3 / 10, each part alone and all together (the
  last three rows are rejected variants, all parts on):

  | Search | Top 1 | Top 3 | Top 10 |
  | --- | ---: | ---: | ---: |
  | before | 15 | 24 | 33 |
  | synonyms alone | 20 | 26 | 33 |
  | filler alone | 16 | 29 | 33 |
  | test order alone | 17 | 25 | 32 |
  | all but synonyms | 18 | 29 | 32 |
  | all but filler | 23 | 30 | 35 |
  | all but test order | 22 | 31 | 36 |
  | **all (shipped)** | **24** | **34** | **37** |
  | no literal-first order | 23 | 34 | 37 |
  | each synonym its own document frequency | 25 | 30 | 39 |
  | the same, with literal-first order | 25 | 30 | 39 |

  With every part off the ranks are those of the binary before the change, query for query. The
  concept's shared document frequency was chosen over each member's own by top 3, the three
  results `forge nudge` shows; top 1 and top 10 favour each member's own by one and two queries.
  With its own frequency a rare synonym outranks the query's word: `delete` reaches `jsonDel`
  through `del`. Literal-first order moves one query (`str to int`, 3 to 1). One answer in the
  top 3 before is lost: `delete a directory tree`, whose only answer, `removeAll`, is a test
  helper in `tests.cpp`; test order puts it after every other hit, and the synonyms (`dir`,
  `remove`) bring more hits above it (it is out of the top 10 with either part alone). `find the
  root of the git repo` falls from 4 to 10: `repo` and `repository` share one, lower, document
  frequency, and `runGitInRoot`, which mentions git, root and the repository, leads. Still
  failing: `turn a string into a number` (no query word names parsing, and `string` and `number`
  are in hundreds of signatures), `read a whole file into memory` (`memory` matches `forge
  memory`'s functions), `replace invalid utf-8 sequences`. In the last two the right answer's
  description (`readFile`: "The whole contents of the file at path"; `sanitizeUtf8`: "replaced by
  U+FFFD") is on its declaration in `forge.h`; with declarations searched both are found first
  ("Declarations" above).
  A plural fold (`separators` to `separator` when no function has the plural) was not built: no
  query word in the set is missing as a plural (every `corrected` entry is a misspelling), so it
  would move nothing.

  A second set of 14 requests, written without sight of the thesaurus and worded away from the
  function names (`break text into rows` for `splitLines`, `launch a child program and wait for
  it` for `runProcess`), was run afterwards (top 1 / top 3 / top 10 of 14): 3 / 3 / 6 before the
  thesaurus, 3 / 5 / 8 with the 50 groups measured above. Its misses named words the list lacked,
  so four groups were added (`replace overwrite substitute`, `terminal tty console`, `percent
  percentage pct`, `escape quote`) and three extended (`break` with split, `combine` with join,
  `lowered` with lower): 5 / 8 / 12, and on the 41 queries above 25 / 34 / 37 (`lowercase a
  string`, 2 to 1; no other rank changed). The 14 are no longer a held-out set. Still missing
  there: `escape a string for json output` and `convert wide characters to utf8`, which fell out
  of the top 10 when `convert` joined `parse` and `decode`.

  Cost (i5-1035G4, Windows 11, warm index, interleaved, minimum of 9): 114, 116 and 119 ms for
  three queries (a request, a name, a phrase) against 112, 112 and 116 ms before; `forge.exe` grew
  from 14,169,088 to 14,200,320 bytes (31,232: the thesaurus and its code).

  **Measured: weak results.** Whether a rule can tell a weak best result, measured before adding
  any label (2026-12-08, this repository at the commit before the change: 136 files, 3,025
  functions; `--top 10`). Right answers: the first right answer of each query of the two sets
  above that has one in its top 10, 52 (39 of the 41 queries, 13 of the 14). No answer: the best
  result of 31 requests for things this repository does not do, the two above and 29 written for
  this: `open a database connection`, `render a 3D mesh`, `play a sound`, `I need a function to
  encrypt a file with a password`, `draw a button on the screen`, `send an http post request`,
  `parse an xml document`, `I need a routine to invert a matrix`, `train a neural network`,
  `connect to a websocket server`, `generate a random password`, `validate a credit card number`,
  `translate text to french`, `I need a routine to play a video file`, `distance between two gps
  coordinates`, `authenticate a user with oauth`, `upload a file to s3`, `I need a routine to
  rotate a pdf page`, `post a message to slack`, `detect faces in a photo`, `solve a sudoku
  puzzle`, `decode a qr code`, `geocode a street address`, `compute a fast fourier transform`,
  `img resize`, `db conn`, `smtp send mail`, `mix two audio tracks`, `I need a routine to merge
  two pdf files`. Each one's top 10 was read: none holds an answer. A thirtieth, `convert a color
  from rgb to hsv`, was dropped: the bundled d3 in `memoryProfile.js` converts to HSL, a near
  answer. Every no-answer best result is a BM25 hit; 3 right answers are name or typo hits.

  | Rule: weak when the result ... | Right answers called weak (of 52) | No-answer best results called fine (of 31) |
  | --- | ---: | ---: |
  | misses any concept (`coverage` below 1) | 31 | 0 |
  | misses the query's rarest concept | 13 | 7 |
  | misses a concept some function has | 31 | 8 |
  | is for a query with an `unmatched` concept | 1 | 13 |
  | is for a query with an `unmatched` or `corrected` word | 5 | 6 |
  | has `coverage` below 0.5 (a cutoff, not a rule) | 9 | 7 |

  `coverage` of right answers: minimum 0.18, quartiles 0.62, 0.80, 1.00, 21 of 52 at 1; of
  no-answer best results: minimum 0.10, quartiles 0.25, 0.31, 0.46, maximum 0.63. They overlap
  from 0.18 to 0.63. A cutoff $t$ (weak below $t$) trades one error for the other: 0.31 calls 1
  right answer weak and 16 no-answer results fine, 0.45 5 and 9, 0.50 9 and 7, 0.59 10 and 2 (the
  fewest errors, 12), 0.66 16 and 0. Each value is read off these 83 results, so it is tuned to
  them, not a rule; no label is shipped on it. Useful would have meant at most about 1 right
  answer in 10 called weak while catching most no-answer results (a criterion set after seeing
  these numbers). Of the threshold-free rules, "misses any concept" catches every no-answer result
  but calls 31 of 52 right answers weak: requests carry words no right answer has (`check` and
  `git` in `check whether a path is ignored by git`, `two` in `edit distance between two
  strings`). The query-level rule, a word in `unmatched` or `corrected`, meets the criterion here
  (5 and 6) but was found by reading these results, and fails by construction elsewhere: a
  correctly fixed misspelling (`atomicaly`, `valdiate`, `sanitise` are 3 of its 5 errors) reads
  as weak, a camelCase word no function names (every new name `forge nudge` asks about) is
  `unmatched` or `corrected`, and a request made of common words (`send an http post request`, `parse an xml
  document`) is never caught. The facts are shipped instead, and the agent judges which missing
  word matters.

Measured on the development machine (8 threads, 7.6 GB, about 1.0 to 1.6 GB free), 2026-10-21, this
repository's 13 units (the toolkit and its tests, 26 compiles): 143,661 tokens as built, 86,075 with
`-fno-inline`, 15,018 groups, 7,343 of them listed by `--all`; 48.6 s with an empty cache (3 workers,
the minimum of 2 interleaved runs; the other took 55.5 s with 2) and 2.0 s with a full one (the
minimum of 2); the output was identical in all four runs.

Matching alone, as after an edit that changes one unit's tokens (every compile cached, the clone
index deleted; this repository's 44 units, 657,131 tokens as built and 413,695 with `-fno-inline`,
54,938 groups; i5-1035G4, 8 threads, 2026-12-08, three runs each, back to back): 6.48 to 6.57 s
before, 2.77 to 2.82 s after the changes below, with the JSON of `--all`, of a range query and of
`--like` and the `--text` triage byte-identical. What changed:

- A repeat's tokens are the same at every occurrence, so it is compressed with IR-BPE once and not
  once per occurrence (the as-built pass scores 2,791,432 occurrences of 82,516 repeats); only
  which symbols carry a source line is read per occurrence.
- Repeats are scored on every hardware thread, each group written to its repeat's own slot; the
  two passes run side by side, and in each the idiom model is trained while the suffix array is
  built. The groups do not depend on the thread count (`theGroupsDoNotDependOnTheWorkerCount`: a
  mutant that shares one bigram counter between the scoring threads fails it; a mutant that
  writes groups in completion order does not, because the merge and the sort make the output
  independent of that order).
- Dropping nested groups and merging the two passes compare a file's number, not its name: name
  comparisons were half of the 1.2 s the first took and text keys 0.5 s of the second
  (`forge cpu --sample-child`).

What is left, by the same sampler: the comparison sort of the suffix arrays is the largest single
function (330 of 2,596 samples, both passes); a linear-time construction is not built.

One front end per unit (2026-12-08). Before, each pass was a whole compile of the unit, the second
with `-fno-inline`, so every front end ran twice. Same machine and 44 units, every unit recompiled,
five pairs of runs taken back to back: 105.8 to 144.7 s with one front end against 167.3 to 203.0 s
with two, 63% to 78% of the time within a pair (the spread between pairs is the laptop's, so one
run of each is no measurement). `--all` was byte-identical and all 88 token files were identical.
An edit to one source (`similar.cpp`: its two passes and the matching), six pairs with a cache
directory for each route: 17.5 to 18.2 s against 17.6 to 18.4 s, no difference. That forcing
`noinline` in the optimiser gives the IR of `-fno-inline` in the front end is LLVM's behaviour,
checked on the pinned clang 23.1.1; `theTokensAreThoseOfAWholeCompile` compares the tokens of every
fixture with a whole compile of each pass and is the test to watch at an upgrade (a mutant that
does not force `noinline` fails it).

The optimiser runs take none of a unit's flags, so a pass that a flag adds to the pipeline (a
sanitizer, profile counters, the unit's own `-mllvm` options) does not run and its code is not
read. Measured on the ten test fixtures only, which give 618 and 658 tokens and 27 groups as plain
builds: with `-fsanitize=address` in every command, whole compiles read 1,642 and 1,793 tokens and
reported 55 groups, 12 of them at the places of the plain build's 27; now it is 620 and 658 tokens
and 26 groups, 25 of them at those places. With `-fprofile-generate`: 992 and 1,059 tokens and 60
groups before, the plain build's 618, 658 and 27 now. With `-flto` or `-flto=thin` the whole
compiles wrote no IR (exit 2); now the result is the plain build's. A build that uses a profile
(`-fprofile-use`) inlines by it and these runs do not: not measured. A gcc-style database has been
run on those fixtures only (`clang++ -std=c++23 -O2 -g -c` on Windows, and CI's Linux build).

Limits: the inline functions of headers are not read, only each unit's own; code that does not
compile, templates nobody instantiates and branches of an inactive `#if` are invisible. The constant 4
and the information weighting are the probe's choices, not tuned. Two loops with the same skeleton and
different work in the body share only the skeleton, so they are found as a group of that skeleton and
not as one function (design, "Open problems").

## forge tidy

```bash
forge tidy [--changed|--base <rev>|--all|<path>...] [--checks <list>] [--only-targets] [--system-headers] [--fix] [-j|--jobs <N>] [--text]
forge tidy --changed --only-targets --text
forge tidy src/main.cpp --checks 'modernize-use-nullptr' --fix
```

Runs pinned `clang-tidy` 23.1.1 without editing files unless you pass `--fix`. It honors
each source file's `.clang-tidy` configuration (including inherited options). If none is
found, it enables `performance-*`, `bugprone-*`, and `clang-analyzer-*`, excluding
`bugprone-easily-swappable-parameters`. `--checks` replaces the enabled checks with a
comma-separated list of globs; it leaves other settings, such as `WarningsAsErrors`, intact.
`--only-targets` scopes findings to selected source files and included headers changed in the
applicable Git diff. Compilation errors still surface even when outside that scope.
System header findings are hidden unless you pass `--system-headers` and are still subject
to `--only-targets` if both are set. With `--only-targets --fix`, a unit's fixes are skipped if
any proposed replacement would write outside the selected scope.
`clang-tidy` reads a copy of the compile database forge read, written to a temporary directory,
in which clang-cl's `-openmp`, `-openmp-` and `-openmp:experimental` are spelled with a slash:
`clang-tidy` 23.1.1 drops the dash spelling as `-o penmp` and parsed the unit without `_OPENMP`.
It runs one `clang-tidy` per available hardware thread (never more than the selected units);
`-j`/`--jobs <N>` sets the number instead. `--fix` runs one unit at a time, since fixes from two units
can edit the same header, so `--fix` with `--jobs` above 1 is an error.

Stdout is compact JSON (`checked`: units clang-tidy checked, `diagnostics`: unique findings, `counts`:
warning/error totals) or diagnostic lines and per-check counts with `--text`. Progress and failure
details go to stderr.
Exit 0 means no findings, 1 means findings (even if `--fix` applied a change), and 2 means invalid
input, a tool failure, a compile error, or a skipped unit. An incomplete check can still report
diagnostics. `clang-tidy` 23.1.1 prints `Skipping <path>. Compile command not found.` and exits 0
when no database entry matches the file; Forge names such a unit on stderr and does not count it
as checked.

## forge opt

```bash
forge opt [--changed|--base <rev>|--all|<path>...] [--missed-only|--all-remarks] [--pass <name>] [--loops] [--machine <file>] [--what-if <file>:<line>] [--profile <file>] [--text]
forge opt src/main.cpp --pass loop-vectorize --text
forge opt --base main --all-remarks
forge opt src/kernels.c --machine machine.json --text
forge opt --what-if src/kernels.c:13 --text
forge opt --all --profile cpu.json --machine machine.json --text
```

Recompiles each selected unit with pinned Clang 23.1.1 and reads its optimization record. Objects
and records go in a temporary directory, not the normal build output. Explicit optimization levels
are kept (including `/Od` and `-O0`); otherwise Forge uses `-O2` (`/O2` for `clang-cl`). Use an optimized
compile database to investigate release performance. Entries using `@response` files must be expanded
in the database first.

Stdout is compact JSON (`units`, `remarks`, `summary`) or a text report with `--text`. Only missed
remarks are listed by default, but summary counts cover all kinds. `--all-remarks` also lists
successful and analysis remarks. `--pass` filters both the list and the counts by exact pass name,
ignoring case. Some passes do not report a source location. Exit 0 means the scan completed,
including when it reports missed optimizations; exit 2 means invalid input or a tool/compile failure.

### Loops

`--loops` adds `loops`: each loop of the selected units as the optimizer left it. A unit is compiled
in three runs of the pinned Clang with its command's flags: the front end alone
(`-Xclang -disable-llvm-passes`, with line tables and the source's value names), the optimizer on
that IR, and the back end on the optimizer's output; the last two write the remarks. The front end
runs at the command's level, not `-O0`, which would leave out the type-based aliasing metadata the
optimizer uses. On five C kernels (saxpy, a dot product, two loop orders of a matrix product, a
5-point stencil, a pointer chase) the optimized IR is the same as one whole `-O2` compile's, local
names aside (809 lines each), and the same with and without the value names. The optimizer writes
each value's use-list order into its IR (`-Xclang -emit-llvm-uselists`), which IR text otherwise
drops and the back end's choices depend on: without it the back end's assembly differed from a whole
`-O2 -S` compile's for both matrix products and the stencil (303 lines of diff over 542
instructions); with it, it is the same for every kernel, with clang and with clang-cl. A flag that
adds passes the IR does not record (`-fsanitize`, profile use, `-flto`) is an error.

A loop is a natural loop of the optimized IR: a back edge to a block that dominates its source, found
through `immediateDominators`. Its versions (vector body, remainder, unrolled copies) share its source
position: a version's is the first location of its `!llvm.loop` node, as LLVM's `Loop::getStartLoc`
takes it, else the location of its latch's branch, the loop's test. The loops the optimizer makes
keep no location in their `!llvm.loop` (pinned clang 23.1.1), and `Loop::getStartLoc` then takes
the preheader's branch, which can be a line of the body: a sum `*s += x[i]` vectorized behind a
runtime alias check had its vector preheader at the `x[i]`, so its vector body was a loop of its
own on the line after the `for`, and `--what-if` read reassociation, which vectorizes that sum, as
leaving it scalar. In 18 such loops of C kernels the latch's branch was at the `for`; over the 73
loops of `toolkit/sort.cpp` that keep a location (clang-cl, `-O2`), it is on that location's line
for 64, the preheader's branch for 21 of the 30 with a preheader, and the header's for 14 of the
other 43 (verified).

Each loop gives `file`, `line`, `column`, `versions`, `findings`, and `remarks`: those of
`loop-vectorize`, `loop-unroll` and the register allocator's spill counts. LLVM reports a remark
about a whole loop at the loop's start, so a remark at a loop's line and column is on that loop;
any other (at an instruction, or at the preheader of a loop the optimizer made) is on the innermost
loop, by nesting depth, whose lines hold it. The lines a loop's own
code spans are no guide to nesting: in the ikj matrix product the outer loop's code reaches only a
value hoisted from the k loop inside it, and the k loop's reaches the runtime checks of the j loop,
so the outer span is the shorter (verified: when the shorter span decided, the k loop's spill
remark went to the outer loop, and the stencil's vectorizer remark, on two spans of equal length,
to its outer loop). Each version gives:

- `function` (the linkage name), `qualifiedName`, `depth` (1 for an outermost loop), `blocks`,
  `instructions` (in its own blocks, inner loops excluded), `vectorWidth` (lanes of its widest vector
  type), `elementsPerIteration` (its induction's step), `operations` (counts by opcode or intrinsic),
  `properties` (of its `!llvm.loop` node).
- `qualifiedName` is the function's name in its debug information behind the namespaces and classes
  of its scope there (`ns::Box::sum`), as `forge cache gaps` names functions; `--text` prints it in
  place of the linkage name, and each listed remark gives its function's too. The names come from
  the front end's IR, which still defines the functions the optimizer later inlines everywhere and
  drops; remarks name those too, and line tables give a DISubprogram no linkage name to find it by
  in the optimized IR. CodeView (Windows) records the scopes; DWARF line tables (Linux) do not, so
  there it is the bare name (`sum`; forge cache gaps' test checks both). A function without
  debug information has none. Remark messages keep LLVM's text, which names callees by linkage name.
- `tripCount`: a `constant`, or the `bound` its exit compare tests and the `parameter` that comes from
  through casts and arithmetic with literals (none when a phi, such as an outer loop's counter, is on
  the way).
- `cycles`: its loop-carried dependences, the strongly connected components of the def-use graph that
  pass through a phi of the header. `kind`: `induction`, `reduction` (one associative operation family
  chained through one value), `memory` (it loads: a pointer chase) or `recurrence`; `operations`;
  `line`, its first source line. A call's operand bundles are not read: a value used only in one is
  in no cycle.

`findings` name a pattern that keeps the optimizer from widening or simplifying the loop, with the
`line` it is on (0 when the IR has no location for it), a `detail` and the `fix`. A pattern that
several versions hold (a vector body and its remainder) is listed once: a division names its
divisor by the value the source divides by (`d`), the vector body's broadcast of it
(`%broadcast.splat`, or `splat (double 3.0)` for a constant) included.

| Pattern | Fires on | Fix |
| --- | --- | --- |
| `invariantDivision` | `fdiv` by a value the loop does not change, without `arcp` | multiply by the reciprocal, or `-freciprocal-math`; results can differ in the last bit |
| `errnoCall` | a call that may write errno (`memory(errnomem: write)`, which the optimizer infers for math library functions under `-fmath-errno`) | `-fno-math-errno`, which `--what-if` tries as `noMathErrno` |
| `indirectCall` | a call through a pointer | make the target known so it can be inlined |
| `invoke` | a call that may throw, so it keeps a landing pad | `noexcept`, or no exceptions |
| `spills` | the register allocator's `LoopSpillReloadCopies` remark | keep fewer values live across the body |

Spills come from the register allocator's remark, not from the unit's assembly: the allocator counts
what it inserted in each loop, folded spills and reloads included, where reading assembly would have
to map instructions back to loops and tell spill slots from other stack traffic.

### Bounds (--machine)

`--machine <file>` reads a `forge-machine-1` file (`forge hardware measure`, which writes the model
this reads: a file it wrote reads back equal). It uses the operations' `latency` and `perCycle`, the
issue width `issue.perCycle`, and the level 1 data cache's `latencyCycles`, `readBytesPerCycle` and
`writeBytesPerCycle`; a value of the wrong kind, a negative number, or an operation without a
positive `latency` and `perCycle` is an error. It adds `bounds` to each version, in cycles per
iteration, and each cycle's `latency`:

- `recurrence`: the slowest loop-carried cycle, the longest path of operation latencies from the
  header phi back to it. An `fmuladd` without FMA hardware is a multiply and an add; a chain through
  its addend waits only for the add.
- `resource`: the busiest resource, its use per iteration over its rate; `resourceClass` names it.
  `uses` gives each class's use: operations `fadd`, `fmul`, `fdiv`, `fma`, `iadd` and `imul` at
  `scalar`, `v128` or `v256` width (a vector wider than the target's registers counts once per
  register) over their `perCycle`; `load` and `store`, bytes over the L1 data cache's
  `readBytesPerCycle` and `writeBytesPerCycle`; and `issue`, the issue slots of one iteration of
  the version's machine loop over `issue.perCycle`.
- `predicted`, the larger; `binds`, which one; `cyclesPerElement`, predicted over elements per
  iteration. `--text` prints both, and lists a loop's versions the main version (the most elements
  per iteration) first.
- `unmeasured`: classes the file has no rate for or that have no count (compares, calls; `issue`
  when the file has no issue width or the slots cannot be counted). Both bounds leave them out.
  `slotsUnknown` says why a version has no slot count.
- `accumulators`, for a reduction that binds: `needed` = ceil(latency x perCycle) of its class, the
  independent chains that keep that unit busy (Little's law), against `chosen`, the chains the
  version has: the reduction's phis, each `vectorWidth` lanes wide. The vectorizer makes one chain
  per copy of the body it interleaves; `loop-unroll`'s copies extend the chains there are, so
  the scalar dot product of the accuracy table below, unrolled 4 times, has 1 (`--what-if` counts
  copies as `unrolled`).

Issue slots come from the back end's assembly: with `--machine` the last stage writes assembly
(`-S`; `/clang:-S` and `/Fa` with clang-cl) in place of an object, the same machine code. clang
names each machine block's IR block in a comment (`.LBB0_6: # %vector.body`), and the back end's
loops in others (`# =>This Inner Loop Header: Depth=1` on a header, `#   in Loop: Header=BB0_6
Depth=1` on its other blocks). A version's machine loop is the innermost one holding a block of its
IR header; when no such block is in a loop, the innermost one holding blocks of the version's other
own blocks, since the back end copies a header that only compares and branches into its
predecessors and its name is then gone. Its slots per iteration are those of the lightest path
from its header back to it through its blocks, an inner loop's included. Each instruction takes one
slot, and a compare, test, add, sub, and, inc or dec directly followed by a conditional jump takes
one for the pair (macro-fusion: Intel cores since Sandy Bridge fuse all of these, AMD's compare and
test). A block without a name comment (one the back end made, or an IR block without a name) is
counted where a path takes it. A jump through a register or memory may go to any block of the
function's jump tables or whose address it takes (a computed goto's target). No such machine loop,
or more than one, leaves the version without a slot count. The count is a lower bound: an
instruction the core splits (an indexed memory operand that Intel cores un-laminate) or a pair
counted as fused that the core does not fuse still counts one. An outer loop's lightest path goes
through an inner loop at most once and never around it. On `toolkit/sort.cpp` (clang-cl) all 103
versions got a count. Natural loops computed from the jumps instead gave 98, the same counts for
those, and 91 without the fallback: two of the five left were in a function with two jump tables,
where letting each jump through a register reach both tables' blocks leaves the header not
dominating its loop (reasoned), and three had their IR header inside a machine loop that a block of
another IR block heads.

The bound is for an iteration inside a run of the loop: it leaves out the work before and after
each run (runtime checks, the remainder loop), cache misses beyond L1, instruction fetch and decode
limits, branch mispredictions, dependences through memory, ports shared between classes, and the
overlap of one run of a short loop with the next.

### Counterfactuals (--what-if)

`--what-if <file>:<line>` compiles the unit again once for each promise below, added alone to the
front end's IR of the function that holds the loop at that line, and adds `whatIf` to that loop.
`changed` lists the promises that change the machine code of the functions that hold the loop, the
cheapest first, each with its `spelling` in the source, its `promise`, `changesResults`, and the
new shape; `base` is the shape without one; `sameCode` names the promises whose machine code for
those functions is the same as the base's, each instruction as written with the unit-wide numbers
taken out of its labels; `notTried` says why a promise does not apply. A shape is the loop's
`versions`, `vectorWidth`, `unrolled` (the copies of the body that the version with the most
elements per iteration, its main version, runs each iteration: its elements per iteration over its
vector width, whether the vectorizer interleaved them or `loop-unroll` made them; its chains are
`accumulators` above), `instructionsPerElement` (the main version's instructions over its elements
per iteration), `machineInstructions` (the instructions of the functions that hold the loop, in the
back end's code) and, with `--machine`, `cyclesPerElement`: the main version's predicted cycles per
element, the `bounds.cyclesPerElement` that `--loops` gives it. The cheapest shape has the fewest
cycles per element, or without `--machine` the fewest instructions per element. A promise can
change the code and not the loop's shape: `__restrict` on the test's `saxpy` takes away its runtime
check that `x` and `y` do not overlap, which leaves its shape as it was and its function 39 machine
instructions long against 62 (pinned clang, x86-64 Windows, verified). Each variant's back end runs,
for its code and its machine loops' issue slots. Without `--machine` that took `--what-if` on the
loop of `compareVersion` in `toolkit/sort.cpp` from 9.0 s to 10.8 s, and on two loops of a C file
of small kernels from 1.5 and 1.4 s to 2.5 and 2.4 s; with it, from 10.1 s to 11.2 s and from
1.7 s to 2.1 and 2.3 s (minimum of 3 and 5 interleaved runs each, `forge bench`, on an i5-1035G4
laptop whose other work spread the runs by up to 40%). The edit goes in before the optimizer,
where the source change would put it: every pass sees it. An edit of the optimized IR would come
after the passes that decide vectorizing and unrolling.

| Name | IR edit | Source change | Promise |
| --- | --- | --- | --- |
| `noalias` | `noalias` on each pointer parameter | `__restrict` | no two of the pointers, nor any other, reach the same memory while the function runs |
| `reassociate` | `reassoc` on the loop's `fadd`, `fsub`, `fmul`, `fdiv`, `fmuladd` and `fma` | `#pragma clang fp reassociate(on)` | the operations may run in any order; results change |
| `aligned` | an `llvm.assume` with an `align` bundle for each pointer parameter | `__builtin_assume_aligned(p, 64)` | each pointer is 64-byte aligned |
| `tripMultiple` | an `llvm.assume` that the trip count's parameter is a multiple of the main body's elements per iteration | `__builtin_assume(n % k == 0)` | no remainder is left |
| `noMathErrno` | `memory(readwrite, errnomem: none)` on each call, in the function, to a function the loop calls that may set errno (`errnoCall`) | `-fno-math-errno` | no code reads errno to learn whether a math function failed; results change only with a vector math library (`-fveclib=`) |
| `const` | `memory(none) nounwind willreturn` on each callee the unit only declares and whose memory effects the optimizer does not know | `[[gnu::const]]` | the callee reads and writes no memory, always returns and never throws |

`noMathErrno` is `-fno-math-errno` for the one function. The optimizer infers `memory(errnomem:
write)` for a math library function's declaration (the front end's has no `memory`), the call's
attribute meets it in `memory(none)`, and the vectorizer may then widen the call as the function's
intrinsic. For loops calling `sqrt`, `exp` and `sinf`, compiled with the pinned clang for x86-64,
the variant's machine code was the same as a whole compile's with `-fno-math-errno` (verified).
`--loops` names the same fix for the same calls (`errnoCall`). `const` leaves out a function whose
memory effects the optimizer knows, as it knows a library function's: `[[gnu::const]]` on `sqrt`
would promise that it writes no memory, which is false while it may set errno, and `notTried` says
so.

When two or more promises apply, one more compile makes them all at once. It is listed in
`changed`, named by its promises joined with `+`, when its shape is cheaper than the base's and
than each promise's alone. Promises can help only together: alignment changes nothing in a scalar
sum through a pointer (`*s += x[i]`), but once reassociation vectorizes it, SSE's vector add reads
an aligned operand in place, 2 instructions fewer per iteration (`addpd (%rdx,%r10), %xmm0` for a
`movupd` and an `addpd`). With the test's machine file, which leaves vector adds unmeasured so that
issue slots bind, every promise at once predicts 0.25 cycles per element against 0.30 for
reassociation alone (verified). With a `forge hardware measure` file of an i5-1035G4 (vector add
latency 4.24 cycles) the vector body is bound by its 2 chains of vector adds, 1.06 cycles per
element with or without alignment, and the compile with every promise is not listed (verified).
Without `--machine` the ranking counts the optimized IR's instructions, and in these loops
alignment changed none of them: a gain of this kind shows only with `--machine`. It costs one
compile more: with `--machine`, `--what-if` on the loop of `compareVersion` in `toolkit/sort.cpp`
took 12.8 s against 10.1 s, and on the two loops of the C file 2.9 s against 2.2 and 2.5 s
(measured as above).

### Profiles (--profile)

`--profile <file>` reads a `forge cpu --out` profile and keeps the loops of functions with self samples,
most first; each loop gives `samples`. A function matches by its name without module, scopes and
parameters, and by source file, the nearest first line deciding between overloads. The samples are
the functions', not the loop's: two loops of one function show the same count, and a loop inlined
into several functions (a header's) sums theirs. The remark list then holds only the remarks of
sampled functions, and `summary.leftOut` counts those it leaves out (the summary's `missed`,
`passed` and `analysis` still count every remark). Without `--profile` there is no `leftOut` and
every remark is listed. On `toolkit/similar.cpp` and `toolkit/forge.cpp` with a profile of
`forge similar --find`, `--text` fell from 91.7 MB, 91.0 MB of it 193,203 missed remarks, to 2.1 MB:
2,167 remarks listed and 191,036 left out, the loop report the same 0.66 MB (verified).

### Accuracy

Measured on an i5-1035G4 (4 cores, 2 threads each, Windows 11) with that machine's `forge hardware
measure` file (`fadd` latency 4.05 cycles, issue width 4.99, L1 reads 59.2 and writes 61.1 bytes a
cycle), for C kernels compiled at `-O2` for the default x86-64 target (SSE2), in cycles per element
of the main version. Each timing, about 10^5 cycles after one untimed call, sits between two chains
of 10^5 dependent adds (one cycle each) and counts when the two agree within 1%; a run takes 6,001
rounds of one timing per kernel. `Idle` is the least 5th percentile over four runs on a machine
otherwise idle (CPU 2 to 11% before and after each, no compiler running; every run's median was
within 2% of it). `Busy` is from earlier runs of the same kernels while other builds ran, the 5th
percentile of a run in which almost no timing had its core's other hyperthread idle. `Without
issue` is the bound before it had issue slots and stores, from the same machine file.

| Kernel | Main version | Binds | Without issue | Predicted | Idle | Busy |
| --- | --- | --- | --- | --- | --- | --- |
| dot, n = 2048 | scalar, unrolled 4, one sum | `fadd` chain | 4.05 | 4.05 | 3.90 | 3.86 |
| pointer chase, 512 nodes in L1 | scalar | load latency | 5.03 | 5.03 | 5.04 | 5.26 |
| matrix product ijk, n = 48 | k loop: scalar, unrolled 2, one sum | `fadd` chain | 4.05 | 4.05 | 2.67 | 3.66 |
| dot, n = 48 | scalar, unrolled 4, one sum | `fadd` chain | 4.05 | 4.05 | 1.79 | 2.58 |
| saxpy, n = 2048 | 4 lanes, 8 elements | issue, 12 slots | 0.135 | 0.300 | 0.333 | 0.444 |
| matrix product ikj, n = 48 | j loop: 4 lanes, 8 elements | issue, 15 slots | 0.135 | 0.375 | 0.514 | 0.753 |
| 5-point stencil, 64 x 64 | j loop: 4 lanes, 4 elements | issue, 24 slots | 0.505 | 1.20 | 1.83 | 2.86 |
| dot, n = 2048, `reassociate` | 4 lanes, 8 elements, two sums | `fadd.v128` chains | 0.518 | 0.518 | 0.479 | 0.515 |
| dot, n = 2048, `tripMultiple` | scalar, unrolled 4, one sum, no remainder | `fadd` chain | 4.05 | 4.05 | 3.90 | 3.85 |

The last two rows are the dot product with the two changes `--what-if` names for it: reassociation
runs 8 times faster, and a trip count that is a multiple of 4 removes the remainder loop and no
time, both as the bounds predict. Long recurrences land within 4% of their bound: the dot product's
timings are 3.90 against the file's `fadd` latency of 4.05, 4% under, which the file's clock and
this harness's differing by that much would explain (reasoned, not measured). A short recurrence
runs faster than its bound, as out-of-order execution overlaps the next run's independent chain
(the dot product over 48 elements, 1.79; the ijk product's 48-element k loop, 2.67), and slower
when the other hyperthread takes the units that overlap needs.

The vector loops are bound by issue. Saxpy's 12 slots over 4.99 a cycle are 2.40 cycles for 8
elements, and it runs 11% over that; the bound without issue slots, its L1 loads, was 2.5 times
under its time. The ikj product and the stencil run 37% and 53% over their inner loop's bound, and
the rest is the work around each run of it, which that bound leaves out. Counted in the assembly
along the path these inputs take: the ikj product's k loop adds 28 slots to each run of 6 vector
iterations (90 slots), 118 for 48 elements, 0.49 cycles per element, which it runs 4% over; the
stencil's row adds its header and runtime overflow and overlap checks (77 slots), the vector loop's
exit test (5), 2 scalar iterations for its 62 = 15 x 4 + 2 columns (38) and its latch (9) to 15
vector iterations (360), 489 for 62 elements, 1.58 cycles per element, which it runs 16% over.

## forge layout

```bash
forge layout [--changed|--base <rev>|--all|<path>...] [--min-save <bytes>] [--include-all] [--all-structs] [--cross-access] [--cache-line <bytes>] [-j|--jobs <N>] [--text]
forge layout --all --min-save 8 --text
forge layout src/main.cpp --cross-access
```

Parses selected translation units with runtime-loaded pinned `libclang` 23.1.1 under the project's
target ABI (MSVC x64 on Windows, Itanium x64 on Linux) and analyzes concrete C/C++ `struct` and
`class` definitions from repository files (including repo headers included by the selected units;
pass `--include-all` to include non-system headers outside the repository root). For each record,
Forge reports exact byte offsets, internal and tail padding, cache-line counts (`--cache-line`,
default 64), and a suggested field order that minimizes size while preserving base/vptr prefixes,
bitfield runs, explicit `alignas` alignments, and access-specifier sections (unless `--cross-access`
is passed).

Before you reorder fields, `forge layout` flags reorder hazards across all parsed units:
- `packed` — `#pragma pack` or `packed` attribute (reordering is suppressed)
- `extern-c` — C linkage / C ABI boundary
- `explicit-alignas` — explicit `alignas` / `align` / `aligned` attribute (possible false-sharing or SIMD guard)
- `static-assert` / `offsetof` — `static_assert` checking `sizeof`/`offsetof` or an `offsetof` use
- `positional-init` — non-designated aggregate brace-initialization (`S{a, b}`), excluding empty `{}` and C++20 designated initializers
- `structured-binding` — C++17 `auto [a, b] = s` unpacking fields in declaration order
- `ctor-init-order` — constructor member-initializer reading another member (noted when reordering would invert initialization order)

When a scan omits a unit from the compile database, header-defined records are marked
`"hazardCoverage": "partial"` in JSON (with a note in `--text`). An unscanned unit may contain
a hazard; run `--all` before relying on an absence of warnings for shared headers.

Stdout is compact JSON (`units`, `analyzed`, `shrinkable`, `totalBytesSaved`, `totalCacheLinesSaved`,
and ranked `structs`) or human-readable layout tables with `--text`. By default only structs saving
at least `--min-save` bytes (default 1) are listed; pass `--all-structs` to inspect every analyzed
struct. `-j <N>` parses N units at once (default: the hardware threads); records and hazards are
merged in unit order, so the report does not depend on N. Edits no source file; each unit's result
is kept in `build/layout/` ([Result cache](#result-cache-for-keys-layout-odr-traits-headers-and-traps)).
Progress and summary go to stderr. A unit that fails to parse does not stop the run: the others are
analysed, each failure is named with its error on stderr and listed in a JSON `failed` array of
`{file, error}`. Exit 0 when every unit parsed, 2 for invalid input or when any unit failed to parse
(even if structs are reported).

### Target selection for tidy, opt, layout, buildtime, odr, traits, headers, and traps

All eight auto-discover `compile_commands.json` at the Git repository root, the current working
directory, `build/compile_commands.json`, or a single `build/*/compile_commands.json` /
`out/build/*/compile_commands.json` subdirectory (passing `--compile-commands <path>` selects an
explicit file or build directory when multiple exist). For a CMake project using Ninja
or Makefiles, configure with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` and point `--compile-commands`
at your build directory if you keep multiple configurations (`build/debug`, `build/release`).
Every command that reads a compile database (these eight, `similar`, `keys`, `deps` and `impact`)
takes an entry's relative `directory` as relative to the directory holding the database file;
`clang-tidy` 23.1.1 on its own matches no file to such an entry and skips it.
Outside Git, run `--all` or pass source
paths from the directory containing the database. Inside Git, explicit paths are relative to your
current directory. `--changed` (the default for `tidy`, `opt`, `layout`, `buildtime`, and `traits`) selects
worktree changes relative to `HEAD` plus untracked units; `odr` defaults to `--all` because
cross-TU comparison requires multiple units. `--base <rev>` selects files changed from the merge
base to `HEAD`, then analyzes your current files and compiler flags, not a historical snapshot.
Changed headers without their own database entry do not automatically select dependent translation
units; pass an affected source file or use `--all`.

A database is whatever was cloned, so an argument in it that loads code, or names a place clang
runs a program from while it plans a compile, from inside the repository's top, is never passed:
these eight, `similar`, `keys`, `cache gaps` and `tokens --reference` give that unit the problem
`argument that loads code from inside the repository is not passed: <argument>` and do not compile
or parse it (the unit is not compiled without the argument either, which would be a different
compile). The options are those of clang 23.1.1 that do so, in each spelling clang reads
(`-Xclang`, `-Xclang=`, `-Wp,`, `-Xpreprocessor`, `-Xanalyzer`, clang-cl's `/clang:`, and those
forwarded by `-Xarch_`, `-Xopenmp-target` and `-Xoffload-compiler`): the plugins `-fplugin=`,
`-fpass-plugin=`, `-load` and `--hipspv-pass-plugin=`; `-B`, `--prefix` and `-ccc-install-dir`,
where clang finds the GPU probe (`amdgpu-arch`, `nvptx-arch`) it runs for `-mcpu=native` or an
OpenMP offload with no architecture, even under `-###`; and `--offload-arch-tool=`, that probe
(`checkCodeLoads` in opt.cpp says how each was found). A relative path is taken under the entry's
directory, and under the working directory, where libclang runs; a path outside the top is passed
as written, unless it is on another machine or a device (`\\host\share`, `//host/share`, the
loopback `\\localhost\C$` too, `\\?\`, `\\.\`: `argument that loads code from another machine or
a device is not passed`). A configuration file (`--config`, `--config-user-dir=`,
`--config-system-dir=`), which clang reads as more arguments, is a problem of the unit wherever it
is: expand it in the database. An argument holding a NUL character, in the database (`\u0000`) or in
a response file, is a problem too: clang ends it there. clang-tidy takes the database's compiler as
clang's own path, reads its default configuration (`clang.cfg`) from that directory and runs
`offload-arch` from it, so `tidy` refuses a compiler whose path names a directory inside the top or
on another machine; a bare name (`clang`) names none, and clang reads no configuration beside the
unit for it. `tidy` checks every entry of each file it is given, since clang-tidy runs each, and
the database clang-tidy reads holds those entries alone.

What only names a program a compile runs as a job (`--sysroot`, `--gcc-toolchain=` and
`--gcc-install-dir=`, whose `as` a Linux target runs without the integrated assembler;
`--cuda-path=` and `--ptxas-path=`; the validators' `--dxv-path=` and `--spirv-val-path=`; and a
link's `-ccc-gcc-name`, `-fuse-ld=`, `--ld-path=` and `-fthinlto-distributor=`) is passed from
anywhere, since forge decides on the jobs themselves, and none of its clang runs links. Before each
compile (`opt`, `buildtime`, `cache gaps`, `similar`) forge asks the pinned clang for its jobs with
`-###`. When one is not clang's own `-cc1` or `-cc1as`, forge asks once more with one flag before
its own arguments, and compiles with that flag only if the jobs are then clang's own: for an
object, `-fintegrated-as` (`/clang:-fintegrated-as` for clang-cl), which turns an external
assembler (a Linux target's gcc `as`, xcore's `xcc`) into clang's; for IR of a CUDA or HIP unit,
`--cuda-host-only` (`/clang:--cuda-host-only`), so that its IR is that of its host code, which
`similar`'s and `opt --loops`' later stages compile for the host's target. IR lists no assembler,
so a unit under `-Werror` gets no flag it would not use. Otherwise the unit is the problem `clang
would run <program> for it, a program other than its own compiler, which forge does not run`, or
for CUDA's ptxas and fatbinary `clang would run <program> for it: CUDA's ptxas and fatbinary are
outside the pinned LLVM, and forge compiles a CUDA unit only to IR of its host code`: a CUDA or HIP
object, an OpenMP offload compile (whose device code `--cuda-host-only` drops, leaving its
`--offload-arch` unused), an nvptx target's object. `tokens --reference`'s preprocess and syntax
check are asked too: a preprocess of a language clang leaves to gcc (`-x f95`) plans gcc. A
command whose last argument takes a value (`-I`) would take forge's first one as it, and clang
would link: when a listing names another program or fails, forge asks clang about the command's
own arguments alone, and if clang says the last one's value is missing the unit is the problem
`<argument>, the command's last argument, takes a value: clang would take forge's <first> as it`.
libclang and clang-tidy run none of the jobs they plan.

The answer is kept for each compile's key: the driver, the entry's directory, what the compile
makes, and its arguments, with the unit's file and forge's own output, dependency and trace paths
each standing for any other of the same extension. Units that differ only in their file share one
`-###`; a `-###` that fails (a missing file) is that unit's and is not kept. A `-###` costs a clang
start, 0.22 s for a one-line unit (minimum of three runs of 20, Windows 11, 32 logical processors),
as much as compiling it. On a real CMake database, llama.cpp's Vulkan build (clang-cl, 311 units,
51 keys), the listings take 15.70 s one per unit and 2.71 s one per key, in sequence (minimum of
three interleaved runs).

A response file (`@file`) is expanded as clang expands it, and its arguments are checked and passed
in its place: by Windows' rules in clang-cl's mode or with `--rsp-quoting=windows`, by GNU's
otherwise, on any host (llvm's `TokenizeWindowsCommandLine` and `TokenizeGNUCommandLine`); for
`tidy`, whose clang-tidy expands it itself, by the host's rules, as clang tooling does. A nested
file is expanded too, a relative name taken under the entry's directory, as clang takes it (on
Windows, llvm's: `@/x.rsp` names a root and no drive, and so is relative). A file
that does not exist, one that names itself through any chain (llvm's bound: there is no depth
limit), a UTF-16 file, clang-cl's `/link` in a file (which clang-cl ends at the end of its line,
whatever `--rsp-quoting=` says) and
a response file passed on to `-cc1` (`-Wp,@file`, `-Xclang=@file`) are problems of the unit. A
database's `"command"` string is split as clang tooling splits it: by Windows' rules on Windows
(`clang -c 'a b.c'` is `'a` and `b.c'`), and elsewhere by tooling's own parser, where only a space
separates and `''` is an empty argument.

### Result cache for keys, layout, odr, traits, headers, and traps

Each of these commands keeps each unit's result in `build/<command>/` under the root, in a file named
by the unit's database entry, and reuses it while the unit's key is unchanged, so a run parses only
the units whose inputs changed. Deleting the folder clears the cache. The key covers:
- this forge executable: a hash of its bytes, so a result made by another build of forge is never
  reused (reading and hashing the 16 MB `forge.exe` takes 28 ms, 2026-12-10, the development
  machine);
- the command's name, the repository root, and libclang's path and the version it reports;
- the options a result depends on, as given: `--include-all` for `layout`, `odr` and `traits`;
  `--check` and `--include-all` for `traps`; `--heavy` for `headers`; none for `keys`. The options
  that only select units or shape the report are not keyed: `--all`, `--changed`, `--base`, paths,
  `-j`, `--text` and `--compile-commands`; `layout --min-save`, `--all-structs`, `--cross-access`
  and `--cache-line`; `traits --class` and `--all-records`; `headers --top`, `--costs`, `--cut` and
  `--pch`;
- the unit's database entry: its directory, file and arguments, which forge turns into what libclang
  is given;
- the path and contents of every file the parse read (both parses, for `traits`), as libclang read
  them;
- the sorted file names in every include directory the command names (`-I`, `-isystem`, `-iquote`,
  `-idirafter`, `/I`, `/imsvc`, `/external:I`, `-external:I`) and, beside each file the parse read,
  the names equal (case aside) to a component of a path it read, so a new header that shadows an
  included one changes the key while a build output written beside a source does not;
- the environment variables clang's include search reads: `INCLUDE`, `EXTERNAL_INCLUDE`, `CPATH`,
  `C_INCLUDE_PATH`, `CPLUS_INCLUDE_PATH`, `VCToolsInstallDir`, `VCINSTALLDIR`, `WindowsSdkDir`,
  `UniversalCRTSdkDir`, `WindowsSDKVersion` and `UCRTVersion`, and each variable a `/external:env:`
  argument names;
- for `keys`, every schema file the unit's annotations reached; for `headers`, the working directory
  and each file libclang names by a relative path, which `headers` reads through the working
  directory (the same unit run from another directory can report other sizes and paths).

Not keyed: a toolset clang finds by itself when none of those variables names one, on `PATH` or
through the Visual Studio setup API or the registry, and on Linux the GCC installation whose headers
clang selects. After installing a second toolset side by side, delete the folder; otherwise a stale
result can be served. Also not keyed: where a symbolic link points (the contents of the file it
pointed to are), and a file that appears beside an including file under a name no file read has as a
component, which matters only to a `__has_include` that did not find it.

A slot that does not parse, or whose fields are wrong, is a miss: the unit is parsed again and its
slot written again. A unit that does not parse is not stored, nor one whose two parses (`traits`)
read a file with different contents. A slot that cannot be written is named on stderr with its path;
it fails a `keys` run and leaves the other commands' exit codes as they were. The progress line of a
unit taken from the cache ends `(from the cache)`, and the summary on stderr counts such units.

Measured (i5-1035G4, 4 cores, 7.6 GB, Windows 11, libclang 23.1.1, 2026-12-10, `--all -j 2`). A
round runs main's forge, which has no cache, then this one with the folder deleted (cold), again
(warm), after a line is appended to one source file, and after a line is appended to a header most
units include. Each time is the minimum of 3 rounds. Other agents' processes ran beside the rounds;
on Forge the last two rounds held the machine's build lock, after a cold `layout` run beside other
builds ran out of memory. A run's slowest round took up to 3 times as long as its fastest.

| input | command | main | cold | warm | one source edited | header edited | slot folder |
|---|---|---|---|---|---|---|---|
| a second C++ codebase (28 units) | layout | 34.2 s | 22.7 s | 0.41 s | 2.7 s | 17.7 s | 2.1 MB |
| | odr | 14.5 s | 14.7 s | 0.37 s | 1.4 s | 12.9 s | 1.8 MB |
| | traps | 14.7 s | 14.8 s | 0.32 s | 2.1 s | 11.8 s | 0.5 MB |
| | traits | 26.2 s | 25.6 s | 0.40 s | 2.7 s | 21.3 s | 4.4 MB |
| | headers | 15.7 s | 18.7 s | 0.37 s | 1.8 s | 13.4 s | 2.4 MB |
| Forge (45 units) | layout | 288.4 s | 205.4 s | 0.53 s | 2.4 s | 273.9 s | 8.9 MB |
| | odr | 116.2 s | 117.0 s | 0.57 s | 4.1 s | 115.4 s | 6.2 MB |
| | traps | 92.7 s | 83.1 s | 0.36 s | 2.3 s | 95.6 s | 1.2 MB |
| | traits | 255.8 s | 241.8 s | 0.90 s | 6.7 s | 265.4 s | 13.2 MB |
| | headers | 146.0 s | 138.3 s | 0.59 s | 2.9 s | 89.3 s | 5.1 MB |

Main's `layout` has no `-j` and parses one unit at a time. One source edited parses that unit again
and takes the rest from the cache. The header edited is included by 22 of the second codebase's 28
units and by all 45 of Forge's (`forge.h`), so on Forge it parses every unit again, as a cold run
does, and the two differ by the noise. Main, cold and warm gave the same stdout and exit code in
every round, and in the first the run after the source edit gave the same as main's on the edited
tree.

A cold run costs a little more than main's. In 4 alternated pairs on the second codebase (`forge
bench`, holding the build lock; each cold run timed with deleting the folder first, which takes
0.2 s), the median of the paired changes was +6.4% for `layout` (both one unit at a time), +6.1% for
`odr`, +1.7% for `traps`, -6.2% for `traits` and +5.4% for `headers`; only the 95% interval of
`headers`, 5.0 to 13.5%, excludes no change. In profiles of cold runs of `layout`, `odr`, `traps`
and `headers` (that of `traits` exceeded the 10,000 functions `forge cpu` reports), the cache's own
work takes 3.7 to 5.4% of the CPU samples: hashing the buffers libclang parsed about 43% of it,
writing each slot (`ReplaceFileW` and `FlushFileBuffers`) about 40%, and `create_directories` 8%.

Where a warm run's CPU time goes (`forge cpu --sample-child`, 3 warm runs per command and input, as
shares of the samples): checking the keys, which reads and hashes each file the units read, once
per run, 26 to 54%; computing the keys from those hashes and the directory listings 9 to 21%;
parsing the slots 1 to 34%, most for `traits`, whose slots are largest; hashing forge's executable
3 to 19%; loading libclang 0.8 to 3.5%; the cross-unit step and the output 4 to 18%. Loading
libclang only when a unit misses would save at most that 3.5%, and the version it reports, which
the key covers, would then have to come from elsewhere, so it is loaded up front.

## forge bloat

```bash
forge bloat <binary> [--diff <after>] [--pdb <path>] [--pdb-after <path>] [--top <N>] [--min-bytes <N>] [--by <all|sections|units|templates|symbols|statics>] [--text]
forge bloat toolkit/build/forge.exe --text --top 15
forge bloat before.exe --diff after.exe --text
```

Deterministic binary size attribution and before/after diffing for PE32+ (`.exe`/`.dll`) and
little-endian ELF64 binaries. On Windows PE binaries, auto-discovers the matching PDB via the
CodeView RSDS debug directory entry (or an explicit `--pdb` / `--pdb-after` override) and loads
symbols offline with `dbghelp` (`SymInitializeW` / `SymEnumSymbolsW` / `SymGetLineFromAddrW64`),
falling back gracefully to section sizes and exports (`"symbolsSource": "exports-only"`) for
stripped binaries. On ELF64 binaries (cross-platform), parses sections, `.symtab`/`.strtab`
(or `.dynsym`), and `STT_FILE` compile-unit records, with lightweight Itanium C++ demangling.

Reports:
- **Sections** (`code`, `rodata`, `data`, `bss`, `other`) with file and virtual bytes
- **Compile units** and top **symbols** ranked by size
- **Template families** collapsing `<...>` template argument lists to aggregate total instantiation cost
- **Duplicate internal-linkage statics** with estimated wasted bytes and C++17 `inline constexpr` / `std::string_view` guidance. On Windows, PDB file-static records at distinct addresses are grouped by name and size, with known compilands used to avoid repeat records from the same translation unit. These are candidates, not proof that the data bytes match.
- **Dynamic startup initializers / `atexit` destructors** (`__cxx_global_var_init`, `_GLOBAL__sub_I_`, MSVC dynamic initializers)
- **`--diff`** signed byte deltas across totals, sections, compile units, template families, symbols, and duplicate statics

Stdout is compact JSON by default or aligned tables with `--text`. Read-only. Exit 0 on success,
2 on invalid arguments or unreadable/unsupported binaries.

## forge buildtime

```bash
forge buildtime [--changed|--base <rev>|--all|<path>...] [--trace <path>...] [--top <N>] [-j|--jobs <N>] [--out <file>] [--diff <baseline.json>] [--text]
forge buildtime --all --out baseline.json --text
forge buildtime --trace path/to/traces/ --diff baseline.json --text
```

Compiles selected `compile_commands.json` units in parallel into a temporary directory using pinned
Clang 23.1.1 with `-ftime-trace`, or parses existing Chrome-trace `.json` files/directories via
`--trace` without recompiling. Aggregates across all profiled translation units:
- **Per-unit timing**: total, frontend, and backend milliseconds
- **Headers**: both transitive (`inclusiveMs`) and exclusive (`selfMs`, computed via nested `"Source"` span subtraction without double-counting `Total *` summaries), include count, and distinct TUs
- **Templates**: `InstantiateClass`, `InstantiateFunction`, and `PerformPendingInstantiations` costs
- **Backend functions & passes**: `OptFunction` and `CodeGen Function` costs
- **Baseline save & diff**: `--out <file>` persists a compact JSON report; `--diff <baseline.json>` computes signed `deltaMs` and `deltaPct` across summaries, units, headers, templates, and functions

Stdout is compact JSON by default or aligned tables with `--text`; progress and errors go to
stderr. On Windows, text reports demangle MSVC function and pass names when possible. Text table
labels are shortened to fit; JSON preserves the original, unshortened names and paths.
Exit 0 on success, 2 on invalid arguments, trace/database errors, or compilation failure.

## forge odr

```bash
forge odr [--all|--changed|--base <rev>|<path>...] [--include-all] [-j|--jobs <N>] [--text]
forge odr --all --text
forge odr src/a.cpp src/b.cpp
```

Parses selected `compile_commands.json` translation units in parallel with runtime-loaded pinned
`libclang` 23.1.1 (defaulting to `--all`) and compares every shared record's (`struct`, `class`,
`union`) canonical `USR` across translation units, skipping internal-linkage anonymous-namespace
and function-local types. Detects cross-TU ODR and ABI layout drift:
- `sizeof` and `alignof` mismatches
- `base-mismatch` (differing base classes or virtual inheritance)
- `field-count`, `field-name`, `field-type`, `field-offset`, `field-size`, and `bitfield-width` mismatches
- `flagDiffs`: differing `-D`/`/D`, `-fpack-struct`, and `/Zp` flags between the TUs that observed each layout variant

Stdout is compact JSON (`summary` and `mismatches` grouped into deterministic `variants`) or a
human-readable report with `--text`. Edits no source file; each unit's records are kept in
`build/odr/` ([Result cache](#result-cache-for-keys-layout-odr-traits-headers-and-traps)). Exit 0
when all shared records agree, 1 when ODR/ABI drift is detected, and 2 for invalid arguments or an
incomplete check.

## forge traits

```bash
forge traits [--changed|--base <rev>|--all|<path>...] [--class NAME]... [--all-records] [--include-all] [-j|--jobs <N>] [--text]
forge traits --all --text
forge traits src/widget.cpp --class app::Widget
```

Reports what the compiler generates for each C++ class's special members. Trait values are the
compiler's own: each selected unit is parsed twice with runtime-loaded pinned `libclang` 23.1.1,
once as written to collect the `class`/`struct`/`union` definitions in repository files (all
non-system headers with `--include-all`) and the sites below, then again with a probe trailer
appended to the unit's own file that evaluates, for each record and each base, field and site
type, the builtins `__is_constructible`, `__is_trivially_constructible`, `__is_nothrow_constructible`
(default, copy, move), the matching `__is_*assignable` and `__is_*destructible` ones,
`__is_trivial`, `__is_trivially_copyable`, `__is_standard_layout`, `__is_aggregate` and
`__is_polymorphic`, and which member overload resolution selects for `T(T&&)` and `T& = T&&`.
Access control stays on: traits are what code outside the class sees.

Findings, each with causes at `file:line:column`:
- `move-copies` — `T(T&&)` selects the copy constructor of a type that is not trivially copyable
  (causes: the user-declared copy constructor, copy assignment, move assignment or destructor that
  suppresses the implicit move), or an implicit or defaulted move constructor copies a base or field
- `move-assign-copies` — the same for `T& = T&&`
- `move-not-noexcept` — `T` is copyable and `T(T&&)` selects a move constructor that is not
  `noexcept`, so `std::vector<T>` reallocation copies (causes: the user-provided move constructor,
  or each base or field whose move is not `noexcept`)
- `indeterminate` — `T`'s default constructor is implicit or defaulted, default-initialization
  leaves fields indeterminate (nested paths such as `inner.x`), and a selected unit default-initializes
  a `T` (`T x;` with automatic storage, `new T`, `new T[n]`); each site is a cause
- `move-call-copies` — a construction or assignment from `std::move(x)` selects a copy member of a
  type that is not trivially copyable (a `const` source, a type without a move)
- `inconsistent` — two units disagree on a record's probe values (an `#ifdef` changing a member,
  say); the record's other findings are then not derived

`--class NAME` (repeatable, qualified name) or `--all-records` lists records in `classes` with every
trait, the selected move members, the default constructor's kind, `indeterminateFields`, and for a
user-provided default constructor whose definition a unit saw, `initializedOnlyByConstructor`
(fields that would be indeterminate without it and that its initializer list sets) and
`notInitializedByConstructor` (such fields set neither by the list nor by a top-level assignment in
its body; no claim that they are indeterminate).

Class templates and their partial specializations, function-local classes, unnamed classes, and
classes that cannot be named from the end of the unit (private nested types) are skipped and
counted in `skipped`, as are C units, field and base types that cannot be named, and
`std::move` sites whose type cannot be named. Stdout is compact JSON (`units`, `records`, `skipped`,
`findings`, `classes`, `summary`) or a report with `--text`; progress with each parsed unit's pass
1 and pass 2 time goes to stderr. Edits no source file; each unit's result is kept in
`build/traits/` ([Result cache](#result-cache-for-keys-layout-odr-traits-headers-and-traps)). Exit
0 when analysis completes, with or without findings, and 2 for invalid arguments, a unit that does
not parse, or a probe that fails where the compiler's own traits say the operation is well-formed.

## forge headers

```bash
forge headers [--all|--changed|--base <rev>|<path>...] [--top <N>] [-j|--jobs <N>] [--heavy <name>...]
              [--costs <file> [--pch]] [--cut <header>] [--text]
forge headers --all --text
forge headers --changed --heavy boost/asio.hpp --text
forge buildtime --all --top 100000 --out times.json && forge headers --costs times.json --pch --text
forge headers --cut windows.h --text
```

Parses selected `compile_commands.json` translation units in parallel with runtime-loaded pinned
`libclang` 23.1.1 (defaulting to `--all`), once each, and answers include questions exactly from
the include graph and the names each file uses, without recompiling:

- **Removable `#include`s:** each project `#include` (in the unit or a project header) whose
  deletion leaves every name the code uses declared before the use, in every unit that meets it and,
  in a header the replay judges standing alone, there too. A header left unjudged alone (below)
  keeps an `#include` without which its replay alone misses a name: that replay may not be what the
  header compiles alone, so it withholds a verdict but gives none. Each verdict is for that
  `#include` deleted alone: two removable ones can be each other's replacement (two `#include`s of
  one header).
  A line with `// IWYU pragma: keep` or `// forge-headers: keep` is never reported. Each row's
  `kind` says what deleting it gives up. `unused`: no code after it in its own file uses a name it
  brings in (declared in the file it names or in one that file includes, entered or skipped), so it
  can go under any policy. `alsoThrough`: that code uses such a name, which another `#include`
  brings in too, so deleting it trades an explicit `#include` for one line less, which projects
  that include what they use keep. `alsoThrough` names that other line: the file's own first
  `#include`, by line, through which the name's first declaration comes once the line is deleted
  (for a header the replay does not judge alone, it may be the unit's). A name the file declares
  itself before the use needs no `#include`. `removableUnusedCount` and `removableAlsoThroughCount`
  count each kind.
- **Needed only by other files:** an `#include` whose own file needs nothing from it but other
  project files' code does, each named with its first use: a later header that does not include
  what it uses, or a unit relying on a header's includes.
- **Left unjudged:** an `#include` whose deletion would change what an `#if`, `#ifdef` or `#elif`
  decides (its macro no longer defined before it), which the replay does not evaluate again;
  `changesConditions` names each such line. `unjudged` gives the others, each with a `reason`:
  `neededOnlyBySystemHeaders`, with `by` naming each file outside the project that needs it and
  its first use there: the replay's known false needs arise in such files (a template's overload
  set, a redeclaration; below), so it claims none. It is neither removable nor shown as needed.
- **Forward declarations:** an `#include` that only its own file needs, and that only for
  declarations (a pointer or reference, a function declaration taking one), also with the file
  standing alone when it is a header. `forwardDeclarations` gives the lines that can replace it
  when every name is a class, struct or union directly in named namespaces that are not inline
  (`namespace a::b { struct X; }`); `forwardDeclarationsLeftOut` counts the ones naming anything
  else (a template, a typedef, a function, a nested class).
- **Headers that do not compile alone:** a project header the replay enters once whose own code,
  replayed standing alone, misses a name the unit declares before it. A use the unit meets only
  through a declaration after it (a friend class, a member type a source file defines) is not
  counted. A fragment meant to follow its includer's own declarations (an `.inc` test body) is
  reported too, with that file as the provider and no `#include`. `notSelfContained` gives the
  header, the line and name of its first such use, the provider (the file declaring the name, or for
  a system header the outermost one a project file includes) and the `#include` bringing the
  provider in, as written; `units` counts the units where this holds. A header where an `#if` would
  decide otherwise standing alone (its macro defined in the unit before it, not by what the header
  includes) is not judged alone: `unjudgedAlone` gives it with each such `#if` line and the number
  of units.
- **What each `#include` brings in:** in a unit's include graph each `#include` line, skipped ones
  too, is a node between its file and the file it names, and the files a line dominates from the
  unit's file are what only it brings in. `directiveCosts` ranks project `#include`s by that
  weight summed over units (`units` counts those where it is more than nothing), marking the
  removable ones: bytes (a file's size at each entry), or with `--costs <file>` milliseconds of
  parsing (`costUnit`), each header's `selfMs` over its `units` from the JSON `forge buildtime
  --out` writes. `forge buildtime` keeps only its `--top` headers, and `--costs` refuses a file
  that leaves any out; clang's trace drops events under 500 µs unless told otherwise
  (`-ftime-trace-granularity`), so such a header costs 0.
- **`--cut <header>`:** the fewest project `#include` lines to delete so that no selected unit
  reaches the header: a minimum cut, by Dinic's maximum flow, in the union of the units' include
  graphs, where each line has capacity 1, or no limit when it lies outside the project or carries
  a keep pragma, and of the minimum cuts the one nearest the header. `cut.directives` gives each
  line with the files deleting it drops in some unit, the other cut lines deleted too, and what
  that saves (bytes, or ms with `--costs`). Exit 2 when a unit reaches the header only through
  lines that cannot be deleted. The union takes a file's `#include` lines from every unit at once,
  so a line one unit's `#if` hides still counts in that unit (reasoned).
- **`--pch` (with `--costs`):** the headers to precompile into one PCH that every selected unit
  loads: of the sets closed under `#include` (a file in the set brings in all it includes), the one
  whose parse time saved, each header's time per unit in every unit entering it, less what loading
  it costs every unit, 10.3 ms per MB of its source, is largest. Picard's maximum-weight closure, by
  Dinic's maximum flow. `pch.headers` is what the PCH includes, each as a project file's `#include`
  writes it; the rest come in through these. A first-line header that no project file writes is
  reached in the units only through headers the set leaves out, and need not compile alone: clang's
  intrinsic sub-headers (`tbmintrin.h`, `avx10_2niintrin.h`) `#error` unless `<immintrin.h>` or
  `<x86intrin.h>` brought them in. So each such file, and the rest of its include cycle, is forced
  out (`pch.excluded`, its paths, sorted) and the closure solved again, until none is left. Each
  solve is exact given the exclusions, but "a file including it is chosen or a project file writes it" is
  an OR a closure cannot express: the result is the best closure that keeps those files out, not a
  global optimum. Otherwise the set is chosen from costs and the include graph alone: a header that
  does not compile alone (`notSelfContained`) and is written by a project file is not kept out
  (reasoned).
- **Heavy-header blast radius:** heavy standard and platform headers (`<regex>`, `<iostream>`,
  `<filesystem>`, `<chrono>`, `<windows.h>`, etc., plus repeatable `--heavy <name>`) pulled into
  project headers: `includedByUnits`, `referencedByUnits` (project code uses a name only the
  header brings in), `wastedUnits`, transitive bytes, and the `viaProjectHeaders` (`header:line`)
  introducing them.
- **Heaviest translation units:** ranked by transitive header files and bytes.

How it works. The detailed preprocessing record lists every `#include` the preprocessor met,
including one an include guard or `#pragma once` then skipped; `clang_getInclusions` lists each time
a file was entered. Probe (libclang 23.1.1, Windows): a unit including a guarded `g.h` and a
`#pragma once` `p.h` twice each, and `a.h`, which includes both, has 7 directives in the record and
3 entries. A walk of every cursor gives each file's uses: the declaration each name refers to, and
whether the use needs a complete type (a member access, a value, a base class, a handler that
catches a pointer or reference to it) or a declaration suffices (any other pointer or reference). A
macro expanded in a file is a use of its `#define`, and of the macros its body names, which libclang
does not record. Deleting an `#include` is then replayed: a guarded or `#pragma once` file enters at
the first remaining `#include` naming it, with the content it had (and so does a file guarded in a
way include guard detection misses, below), and any other file at each one.

What it cannot see (reasoned from libclang's interface unless marked):

- Names a template looks up when instantiated (dependent calls, argument-dependent lookup): libclang
  shows template definitions, not instantiations. Of the overloads a dependent call in a template
  sees, an operator needs none: the instantiation takes the operator built into a fundamental type,
  or one argument-dependent lookup finds with the class or enum, so only an operator declared
  outside its class's namespace is missed. Any other name needs each overload, so an `#include` that
  only adds an overload the instantiation never takes is needed by the template, and left unjudged
  when that lies outside the project: MSVC's `<mutex>` calls `std::swap` in a template, and a unit
  that includes `<array>`, which adds the overload for arrays, before it gets that line left
  unjudged, though it compiles without it (measured).
- A name found through a `using` declaration: libclang reports the declaration it names. A name a
  namespace qualifies but declared outside it (`std::isfinite`, which MSVC's `<cmath>` brings into
  `std` from the C library with `using ::isfinite;`) also needs a `using` declaration of that name
  in that namespace before it. For a typedef named that way (`std::size_t`, `std::uint32_t`)
  libclang shows no reference at all (probe, libclang 23.1.1), so the identifier after the
  qualifier is read from the source and needs that namespace's `using` declaration of a typedef by
  that name. Not seen: such a qualifier a macro spells (`_STD size_t` in MSVC's headers); a name
  used unqualified that a `using` declaration or `using namespace` brings in.
- A function or variable declared again takes on the earlier declaration's default arguments,
  linkage and attributes, so a redeclaration needs an earlier declaration where the parse met one.
  Where two headers declare the same function, the `#include` of the first is needed by the second,
  though the second alone would do, and left unjudged when the second lies outside the project: a
  unit that includes `<cstdio>`, then `<cstdlib>`, gets `<cstdio>` left unjudged for the C
  library's second declaration of `perror`, though it compiles without it (measured).
- An `#if` is not evaluated again. A deletion that leaves a macro an `#if` tests undefined there
  leaves the `#include` unjudged (above). A file entered at every `#include` whose later entries
  only test macros its first entry defines (a guard include guard detection misses, such as one
  inside `#ifdef ... #else` in clang's wrapper of MSVC's `yvals_core.h`) enters once, at the first
  `#include` left, like a guarded file. Any other file entered more than once keeps each entry as
  the parse saw it, and a deletion that leaves a macro one of them tests undefined is left unjudged
  too (`stddef.h`, which each includer configures). Not seen: an `#if` testing a macro a deleted
  file `#undef`s.
- Only the configuration in `compile_commands.json` is judged; code under another configuration
  (`#ifdef` a test or platform macro) is not seen.

A unit where libclang's two lists disagree, a file entered at some but not all of its `#include`s,
or code it cannot place is listed in `notReplayed` with the reason, and its `#include`s are not
judged. Code in a file entered more than once is placed by the end of its extent, which libclang
encodes relative to the file's entry (an end in a macro's body becomes the end of the expansion),
or, when that end is a macro argument, by the expansion the record lists there; an unguarded file
entered twice whose declaration ends in a macro argument at the same place in both cannot be
placed (verified on a fixture and with a libclang probe of both kinds of end).

PCH load against parse time, measured: clang-cl 23.1.1 on an i5-1035G4 under Windows 11 with
other builds running, the whole compiler's time (`-ftime-trace`, "Total ExecuteCompiler") of a
unit that only includes the set, without and with its PCH, less an empty unit's (32.7 ms), the
minimum of 7 interleaved runs:

| Set | Source | Parse | Load the PCH |
|---|---|---|---|
| `<vector>` | 2.03 MB | 504 ms | 7.4 ms |
| forge.h's standard headers | 5.69 MB | 3618 ms | 43.0 ms |
| forge.h | 5.84 MB | 4029 ms | 23.7 ms |
| forge.h and `<windows.h>` | 15.0 MB | 5354 ms | 54.9 ms |

A second run of the loads alone (15 rounds) gave 17.5, 57.3, 60.4 and 67.7 ms: up to 2.5 times
the first. Loading is far from proportional to the source, so `--pch` charges the largest load per
MB seen, 10.3 ms (forge.h in the second run), which overcharges larger sets: a header in the PCH
pays at least what it costs.

`lateUses` counts uses met only by a declaration after them (a template's later specialization,
say), which a replay only requires to stay declared somewhere.

Stdout is compact JSON (`removableUnusedCount`, `removableAlsoThroughCount`,
`forwardDeclarationsLeftOut`, `costUnit`, `removable`, `neededOnlyBy`, `changesConditions`,
`unjudged`, `forwardDeclarations`, `notSelfContained`, `unjudgedAlone`, `directiveCosts`,
`heavyHeaders`, `heaviestUnits`, `notReplayed`, `cut` with `--cut`, `pch` with `--pch`) or a
human-readable table with `--text`. Progress, a line per unit as it is analysed, goes to stderr.
Edits no source file; each unit's result is kept in `build/headers/`
([Result cache](#result-cache-for-keys-layout-odr-traits-headers-and-traps)). A unit that fails to
parse does not stop the run: the others are analysed (`unitsAnalyzed` counts only those), each
failure is named with its error on stderr and listed in a JSON `failed` array of `{file, error}`.
Exit 0 when every unit parsed, 2 on invalid arguments or when any unit failed to parse.

## forge traps

```bash
forge traps [--changed|--base <rev>|--all|<path>...] [--check <kind>]... [--include-all] [-j|--jobs <N>] [--text]
forge traps --all --text
forge traps src/parser.cpp --check dangling-view --check boundary-narrowing
```

Parses selected `compile_commands.json` C++ translation units in parallel with runtime-loaded
pinned `libclang` 23.1.1 (skipping C units) to audit eight high-bug-rate footguns:
- `noexcept-throw` — `noexcept` / `throw()` functions (including `noexcept(expr)` when evaluated
  non-throwing) calling potentially-throwing C++ functions or executing `throw` outside a
  `try { ... } catch (...)` block (`extern "C"` functions are excluded)
- `object-slicing` — pass-by-value, return-by-value, initialization, or assignment of a polymorphic
  base class from a derived object without an explicit cast
- `dangling-view` — `std::basic_string_view` / `std::span` bound to temporaries, local variables, or
  by-value parameters across function returns, constructor member initializers, default member
  initializers, member assignments, or immediate local temporary initialization (including through
  `.substr()` / `.subspan()` / `.first()` / `.last()`)
- `boundary-narrowing` — lossy implicit conversions (`size_t`→`int`, `double`→`float`,
  `pointer`→`bool`, out-of-range or negative-to-unsigned constants) at function call arguments,
  return statements, struct aggregate/designated initializers, and constructor member initializers,
  while ignoring explicit casts and in-range compile-time constants (and runtime widening `int`→`size_t`)
- `nondeterminism` — results that vary run to run or between standard libraries:
  `std::sort` / `stable_sort` / `partial_sort` / `nth_element` (and their `std::ranges` forms) ordering
  pointers by address (default or `std::less`-family comparator, or a lambda comparing pointers);
  range-for or `begin()` over `std::unordered_*` containers, and over `std::map` / `std::set` (and
  `multi*`) keyed by pointer with a `std::less`-family comparator; `fetch_add` / `fetch_sub` / `+=` /
  `-=` on `std::atomic` or `std::atomic_ref` of a floating-point type; `#pragma omp atomic`
  floating-point updates (when the unit compiles with `-fopenmp`); `std::reduce` /
  `std::transform_reduce` returning a floating-point value
- `vector-bool` — `std::vector<bool>` variables, fields, parameters and return types: elements are bits
  of shared words, so concurrent writes to different elements race, and `v[i]` is a proxy
- `heap-in-loop` — inside a loop body (for, range-for, while, do; not a for-init or the range
  expression): `new` (not placement new), `malloc` / `calloc` / `realloc` / `aligned_alloc` /
  `_aligned_malloc` / `strdup`, `std::make_unique` / `make_shared` / `allocate_shared` (and the
  `_for_overwrite` forms), and `std::vector` / `std::string` locals constructed by default, count,
  copy or list (not move, and not from a function's result, which a hoisted object would only
  move-assign); the detail gives the loop depth. Allocation inside called functions is not followed.
- `needless-heap` — a non-static local that owns a heap object of at most 4096 B (one page: a frame
  that grows by less needs no stack probe) and never leaves the function: a pointer from `new T`, a
  `std::unique_ptr` / `std::shared_ptr` from `make_unique` / `make_shared` / `new T`, or a
  `std::vector` constructed with a compile-time count or an initializer list. Every use must work
  the same on a stack object: `->`, `*`, `delete`, and for the vector `[]`, `at`, `size`, `empty`,
  `data`, `front`, `back`, the `begin` / `end` family and range-for. Any other use (passing it,
  returning it, `std::move`, `push_back`, use inside a lambda) counts as escaping.

The nondeterminism checks recognise names, not data flow: iterating an unordered container to
compute an order-independent result is still reported. Lambda bodies are not walked (libclang 23.1.1
gives a `LambdaExpr` no method child), so traps inside a lambda are not reported, except that a
sort comparator lambda is read to see whether it compares pointers. Template definitions are
skipped, as for every check.

Stdout is compact JSON (`units`, `skipped`, `findings`, `summary`) or a human-readable list with
`--text`. Edits no source file; each unit's result is kept in `build/traps/`
([Result cache](#result-cache-for-keys-layout-odr-traits-headers-and-traps)). A unit that fails to
parse does not stop the run: the others are analysed (`units` counts only those), each failure is
named with its error on stderr and listed in a JSON `failed` array of `{file, error}`. Exit 0 when
clean, 1 when findings exist, and 2 for invalid arguments or when any unit failed to parse, even if
findings exist.

## forge run

```bash
forge run [--rebuild] [--print-cache] <script.cpp|script.c|script.py> [args...]
forge run --cpp 'std::println("{}", argc);' a b
forge run --c 'return atoi(argv[1]);' 7
```

Compiles a single-file C++ or C script once with the pinned clang 23.1.1 (clang-cl with the
static CRT, `/MT /EHsc`, on Windows; clang++ or clang on Linux), caches the binary by content,
and runs it. Arguments after the script or code pass to it unchanged, it reads and writes
forge's own stdin, stdout and stderr (so it works interactively and in pipes), and its exit code
is forge's: on Windows all 32 bits (`return -2` gives -2), on Linux the usual low 8 bits or
128 + the signal. Ctrl+C reaches the script; forge waits for it and reports its exit code.

- **Scripts:** `.cpp` or no extension is C++ (default `-std=c++23`), `.c` is C (default
  `-std=c17`). A first line starting with `#!` (`#!/usr/bin/env -S forge run`) is blanked
  before compiling, and `#line 1` names the script, so diagnostics and `__FILE__` give the
  script's own path and line numbers.
- **Snippets:** `--cpp <code>` and `--c <code>` compile the code as the body of
  `int main(int argc, char** argv)`, after `<cstdio> <cstdlib> <string> <vector> <print>`
  (C: `<stdio.h> <stdlib.h> <string.h>`). Anything needing more belongs in a script file.
- **Directives:** `// forge: key=value ...` lines in the comment block at the top of the
  script (after the `#!` line; the first line that is neither blank nor `//` ends it). Keys:
  `std` (e.g. `c++20`), `opt` (`O0`..`O3`, default `O2`), `libs` (comma list; `a.lib` on
  Windows, `-la` on Linux), `defines` (comma list of `NAME` or `NAME=VALUE`). An unknown key, a
  repeated key, or a value that could read as an option is a named error.
- **Single file:** the generated source is compiled from the cache directory, so
  `#include "local.h"` does not find headers beside the script, and only the script's own bytes
  are in the cache key.
- **Python:** `.py` runs as `uv run script.py args...` (uv on `PATH`; uv handles PEP 723
  inline dependencies). No forge cache, directives, `--rebuild` or `--print-cache`.

Cache: `%LOCALAPPDATA%\Forge\scripts\<key>.exe` on Windows, `$XDG_CACHE_HOME/forge/scripts/<key>`
(or `~/.cache/...`) on Linux. The key is forge's 64-bit FNV-1a hash of the compiled text (the
script's bytes and absolute path), every compiler argument (the directives), and the
compiler's path, size and modification time. The compiler's stat stands in for its
`--version` output, which reports only properties of that binary, so a warm run starts no
process but the script; the pinned compiler's version is checked before it compiles. Visual
Studio, Windows SDK and system library updates are not in the key: `--rebuild` after one. A
compile writes a temporary source and binary under random names and renames the binary into
place, so concurrent first runs of one script each compile and leave one whole binary.
`--print-cache` builds if needed and prints the binary's path without running it. Antivirus can
block a freshly built binary: Windows Defender reported one tight-polling test script as malware
(`cannot start ...: Windows error 225`, exit 125) and removed it from the cache, so the next run
compiled it again.

Timing (Windows dev laptop, another worktree's 4-job build running, `forge bench`, interleaved,
minimum of 8 cold or 30 warm pairs): a cold `--rebuild` takes 0.72 s for a `<cstdio>` hello world,
4.2 s for a `<print>` hello world (3.0 s at `opt=O0`), and 7.2 s for a 193-line script with
`<iostream>`, `<print>` and containers; including `<print>` dominates. A warm run takes 71 ms
against 36 ms for running the cached `.exe` directly; `forge --version` alone takes 64 ms and
`forge run --print-cache` 63 ms, so the overhead is starting forge.exe itself, not the cache lookup.

Exit codes: the script's own; 125 when forge run fails (usage, directive, missing compiler,
cache I/O); 126 when the script does not compile, with the compiler's messages on stderr.
These follow `env`'s and `docker run`'s convention and can only be told from a script that
returns 125 or 126 by the `forge run:` message on stderr.

## forge bounds

```powershell
.\toolkit\build\forge.exe bounds .\toolkit\fixtures\bounds\dot3.ll --function dot3 --magnitudes 1,1,1,1,1,1
```

Analyzes a selected function in textual LLVM IR and reports conservative numerical bounds on
its absolute roundoff error. The reference is **the same instruction graph evaluated over the
reals**, not the original source before compiler transformations. The pinned Clang LLVM reader
validates and canonicalizes the input with optimization passes disabled; no LLVM development
libraries or new runtime DLLs are needed.

`--function` is the LLVM linkage name without `@` (retain LLVM identifier quotes for a quoted
name). `--magnitudes` supplies finite nonnegative upper bounds on the absolute values of the
function's exact floating-point arguments, in argument order. Decimal magnitudes are rounded
outward to binary64. Give `--magnitudes ""` for a function with no arguments. Arguments are
already-represented floating-point values: conversion of physical measurements or real inputs
to those values is **not** included.

### Supported graph and assumptions

- One basic block, a scalar `float` or `double` return, and scalar floating-point arguments.
- `fadd`, `fsub`, `fmul`, exact `fneg`, `float` to `double` `fpext`, `double` to `float`
  `fptrunc`, `llvm.fma.f32` / `llvm.fma.f64`, and `llvm.fmuladd.f32` / `llvm.fmuladd.f64`
  (below). Calls may carry `tail` and a `noundef` return, as Clang -O2 emits them.
- IEEE binary32/binary64, round-to-nearest ties-to-even, gradual underflow, and finite inputs.
  No flush-to-zero or denormals-are-zero. The analyzer checks its own binary64 rounding and
  subnormal behavior before computing bounds.
- Execution must follow the analyzed graph. Later reassociation, approximate lowering, or
  contraction of separate operations is outside this certificate.

Loops, branches, phi/select, memory operations, vectors, division, arbitrary calls, constrained
floating-point operations, fast-math flags (also on calls), accuracy-relaxing metadata, and
nondefault floating-point function attributes are rejected with named errors. Debug locations
and ordinary compiler attributes are accepted; `no-trapping-math` does not change the
finite-value arithmetic model. Even explicit denormal attributes are currently rejected rather
than interpreted. Only attributes belonging to the selected function and its calls are checked.
A graph whose magnitude bounds permit overflow is rejected even if a particular execution or
cancellation would avoid it.

### Bound computation

Each SSA value carries `magnitude` M and `absoluteError` E:

```text
|x| <= M, |computed_x - x| <= E
```

Input E is zero. For addition/subtraction, the inherited error is Ea + Eb, with exact-result
magnitude at most Ma + Mb. For multiplication it is:

```text
Ma*Eb + Mb*Ea + Ea*Eb
```

The bound on the operation applied to computed operands uses Ma + Ea and Mb + Eb. Its rounding
contribution is `u*work + eta/2`, where u is 2^-24 or 2^-53 and eta is the smallest positive
subnormal. For binary64, unrepresentable eta/2 is conservatively replaced by eta. FMA propagates
the product and addend errors but adds **one** rounding contribution, not two. Widening and
negation introduce none. Exact zero operations add no rounding error.

All bound additions/multiplications are nonnegative and rounded outward with `nextafter`,
including analysis-host underflow. Higher-order products of errors are retained: this is not
a first-order sensitivity estimate. Reused SSA values are retained; subtracting a value from
itself has zero error. Other dependencies and cancellation are not generally exploited, so
bounds may be loose.

### Multiply-add: `llvm.fmuladd`

Clang's default `-ffp-contract=on` turns a source `a*b + c` into `llvm.fmuladd`, whose LLVM
semantics let the backend evaluate it either **fused**, fl(a*b + c), or **unfused**,
fl(fl(a*b) + c). The IR does not say which. Verified with the pinned Clang 23.1.1 on
`fixtures/bounds/fmuladd.c` (`-O2 -S`): the same IR becomes `mulsd` + `addsd` for the
baseline x86-64 target and `vfmadd213sd` with `-march=haswell`, on both
`x86_64-pc-windows-msvc` and `x86_64-unknown-linux-gnu`.

What Clang 23.1.1 emits (`-S -emit-llvm`, verified on both targets above, Linux with Ubuntu 20.04
headers; `-fno-math-errno` changes none of these lines):

| Source | -O0 | -O2 |
|---|---|---|
| C/C++ `a*b + c` | `call double @llvm.fmuladd.f64(...)` (`.f32` for float) | `tail call double @llvm.fmuladd.f64(...)` |
| C `fma`, `fmaf`; C++ `std::fma(double)` | `call double @llvm.fma.f64(...)` (`.f32` for `fmaf`) | `tail call double @llvm.fma.f64(...)` |
| C++ `std::fma(float)` | call to the inline `std::fma` overload, whose body calls `@llvm.fma.f32` | `tail call noundef float @llvm.fma.f32(...)` |
| `a*b + c`, `-ffp-contract=fast` | (not checked) | `fmul contract` + `fadd contract`: rejected |
| `a*b + c`, `-fno-signed-zeros` | (not checked) | `tail call nsz double @llvm.fmuladd.f64(...)`: rejected |

No case produced a plain libm `call double @fma`, so none is supported. -O0 IR goes through
memory (`alloca`/`load`/`store`) and is rejected anyway; analyze -O1 or -O2 output.

The bound must hold for either evaluation. With operand bounds (Ma, Ea), (Mb, Eb), (Mc, Ec), the
rounding contribution r(w) = u*w + eta/2, and

```text
I  = Ma*Eb + Mb*Ea + Ea*Eb          inherited product error
Wp = (Ma+Ea)*(Mb+Eb)                bound on the product of the computed operands
Wc = Mc + Ec                        bound on the computed addend

fused:    E_f = I + Ec + r(Wp + Wc)
unfused:  E_u = I + r(Wp) + Ec + r(Wp + r(Wp) + Wc)
E_u - E_f = r(Wp) + [r(Wp + r(Wp) + Wc) - r(Wp + Wc)] >= r(Wp) >= 0
```

since r is nonnegative and nondecreasing. So E_u bounds both, and forge reports it: exactly the
bound of a separate `fmul` then `fadd` (the tests check bit equality), counted as two
`roundingOperations`. The unfused intermediate magnitudes (Wp + r(Wp), then the sum) are also at
least the fused ones, so its overflow checks cover the fused evaluation. The cover costs r(Wp),
about u*Wp, over a fused-only bound. Worked example, the plain C `a0*b0 + a1*b1 + a2*b2` at -O2
(`fmul` a1*b1, then two `fmuladd`), all magnitudes 1, first order in u:

| Step | Unfused (reported) | Fused only |
|---|---|---|
| p = a1*b1 | u | u |
| s = fmuladd(a0, b0, p) | u + u + 2u = 4u | u + 2u = 3u |
| fmuladd(a2, b2, s) | 4u + u + 3u = 8u | 3u + 3u = 6u |

Reporting 6u would understate the baseline x86-64 code, which rounds five times.

### Report and tests

stdout is one compact JSON document with `status: "bounded"`, reference semantics, assumptions,
argument bounds, `roundingOperations`, per-instruction bounds, and the returned value's
`magnitude` / `absoluteError`. `irLine` is a line in **canonicalized IR**, not an original source
line. Scientific notation preserves tiny errors; serialized numbers are also rounded outward.
Exit 0 means bounded **under the listed assumptions**, not verified accuracy of an executable.
Exit 2 means no bound; errors go to stderr and stdout stays empty.

A computed result with absolute value larger than E has a certified sign relative to the
reference graph. A result inside [-E,E] is unresolved, **not proven equal to zero**. These error
budgets do not replace measurement, discretization, or convergence tolerances.

To produce real scalar IR from the example source on Windows, from the repository root:

```powershell
& "$env:LOCALAPPDATA\toolchains\llvm-23.1.1\bin\clang.exe" -O1 -ffp-contract=off -fno-vectorize -fno-slp-vectorize -S -emit-llvm .\toolkit\fixtures\bounds\operations.cpp -o .\toolkit\build\bounds-operations.ll
.\toolkit\build\forge.exe bounds .\toolkit\build\bounds-operations.ll --function matvec_row1 --magnitudes 4,5,6
```

On Linux, use the pinned `clang` with the same compiler flags. Plain C with Clang's default
flags works too; its multiply-adds become `llvm.fmuladd`:

```powershell
& "$env:LOCALAPPDATA\toolchains\llvm-23.1.1\bin\clang.exe" -O2 -S -emit-llvm .\toolkit\fixtures\bounds\fmuladd.c -o .\toolkit\build\bounds-fmuladd.ll
.\toolkit\build\forge.exe bounds .\toolkit\build\bounds-fmuladd.ll --function horner --magnitudes 1
```
`bash toolkit/build.sh --bounds` runs the focused tests. They check hand-derived arithmetic
budgets, sequential versus pairwise sums, the 8u leading-order unit-magnitude three-term dot bound, all three cross-product
components, componentwise matrix-vector bounds, fused versus unfused operations, mixed precision,
higher-order error terms, gradual underflow, known catastrophic cancellation, and 1,000
deterministic binary32 dot products against exact binary64 references. The dot/cross/matvec
source fixture is compiled with the real pinned Clang and its resulting IR is analyzed.
`fixtures/bounds/fmuladd.c` (dot products in double and float, a Horner polynomial) is compiled
with Clang's default flags at -O2, both live and as the committed `fmuladd.ll`; the tests check
its `llvm.fmuladd` bounds against the hand derivations above (8u dot, 4.5u Horner), bit equality
with a separate `fmul` + `fadd`, and every fused/unfused evaluation of 1,000 binary32 dot
products against an exact binary64 reference.
Rejection tests cover malformed IR, unsupported semantics, bad arguments and possible overflow.

## forge cache

```powershell
forge cache flags --text
$flags = forge cache flags | ConvertFrom-Json
$clang = "$env:LOCALAPPDATA\toolchains\llvm-23.1.1\bin\clang-cl.exe"
& $clang /c /O2 /MT $flags.'clang-cl'.compile matmul.c
& $clang /MT matmul.obj $flags.runtime /Fe:matmul.exe /clang:-fuse-ld=lld /link $flags.'clang-cl'.linker
forge cache run --text -- .\matmul.exe ikj 256
forge cache gaps --changed
```

Simulated data caches for one run of a program, as valgrind's cachegrind gives them, plus the
memory lines threads write in turn (false sharing), on Windows and Linux, with no valgrind, no
admin rights and no new dependency. clang's AddressSanitizer instrumentation, in callback mode
with its callbacks renamed, makes every load and store, of any width, call
`__forge_cache_load<n>(address)` or `__forge_cache_store<n>(address)` (n = 1, 2, 4, 8, 16), or
`__forge_cache_loadN(address, size)` or `__forge_cache_storeN(address, size)` (any other size or
alignment), just before it, and replaces each `memcpy`, `memmove` and `memset` with
`__forge_cache_memcpy` and the like. forge embeds a C runtime, `cacheRuntime.c`, that defines
those functions in place of AddressSanitizer's runtime and simulates the caches inside the
program; at exit it writes one JSON report, which forge merges with those of any other process of
the run, symbolises and ranks.

- **`forge cache flags [--text]`** compiles the runtime with the pinned clang on first use, never
  instrumented (`/O2 /Zl /GS-`, C17; `-O2 -fPIC` on Linux), caches it as forge run caches
  scripts (`%LOCALAPPDATA%\Forge\scripts\<key>.obj`, `$XDG_CACHE_HOME/forge/scripts/<key>.o`), and
  prints `{"runtime": <object>, "clang-cl": {"compile": [...], "linker": ["/DEBUG"]}, "clang":
  {"compile": [...], "linker": []}}`. Compile with `compile`, add the runtime object to the link,
  and link with `linker`: `/DEBUG` writes the PDB that file and line come from, and
  `-gline-tables-only` gives lines without full debug information. On Windows give `compile` to
  the compile step only: a link step that sees `-fsanitize=address` links AddressSanitizer's
  runtime, whose functions clash with forge's (clang-cl and clang both,
  `-fno-sanitize-link-runtime` notwithstanding). On Linux `-fno-sanitize-link-runtime` keeps it
  out, so the flags may also go to a step that compiles and links. The `-mllvm` options turn off
  what needs AddressSanitizer's own runtime (module constructors; red zones around locals and
  globals) and every exemption it makes of an access: a second access to an address in a block, a
  global's at a constant offset, locals a static analysis proves in bounds, locals that code
  compiled without optimisation keeps in memory, accesses past the 10,000th of a block.
  `-fno-sanitize-ignorelist` instruments also the one function clang's own list exempts, the
  Microsoft C++ library's `std::_Find_elem`. `-D_DISABLE_VECTOR_ANNOTATION
  -D_DISABLE_STRING_ANNOTATION` turn off that library's container annotations, which
  `-fsanitize=address` turns on: each object would then record `annotate_vector=1` and
  `annotate_string=1` for the linker to match against objects compiled without the flags (`=0`),
  and link `stl_asan.lib`. Besides the callbacks, the runtime defines what instrumented code calls
  of AddressSanitizer's: `__asan_handle_no_return` (before a `throw` or `longjmp`); on Linux the
  Itanium C++ ABI's array-cookie functions (`new[]` and `delete[]` of a class with a destructor
  read and write the element count through them, and they count as an 8-byte store and load); and
  the interface allocators and containers call (`ASAN_POISON_MEMORY_REGION`,
  `__sanitizer_annotate_contiguous_container`), which does nothing.
- **`forge cache run [--geometry <spec>] [--reuse] [--coherence] [--top N] [--text] -- <program>
  [args...]`** runs the program with `FORGE_CACHE_OUT` (a new temporary directory),
  `FORGE_CACHE_GEOMETRY`, `FORGE_CACHE_REUSE` and `FORGE_CACHE_COHERENCE` (`1` with `--reuse` and
  `--coherence`, else `0`) set. Child processes inherit them, and each
  instrumented one writes its own report. The program's stdout and
  stderr go to forge's stderr, so stdout holds only the report. The program's exit code is in the
  report (`exitCode`), not forge's. The caches simulated are this machine's, as the OS reports
  them (`geometry.source` `os`), unless `--geometry L1=48K/12,L2=512K/8,L3=6M/12,line=64` gives
  each level's bytes and ways (`option`; K, M and G are powers of 1024). Lines of 16, 32 or 64
  bytes (the runtime keeps a line's used bytes in 64 bits); every level a whole number of sets of
  its ways; L1 and L2 a power-of-two number of sets (the last level takes any number: a 9 MiB
  12-way L3 has 12288). `--reuse` also measures reuse distances (`reuse`, below), whose tables are
  most of a thread's memory and whose upkeep most of an access's time (Tables and Measurements,
  below); without it the report leaves them out rather than giving zeros, and `--text` says they
  were not measured. `--coherence` also counts coherence misses (below).
- **`forge cache gaps [--changed|--base <rev>|--all|<path>...] [--compile-commands <p>] [-j N]
  [--top N] [--text]`** compiles each selected unit of `compile_commands.json` (selected as forge
  opt selects them) to optimised textual IR with the flags above, and counts per function the
  memory operations a callback reports (`hooked`) and those none can: `intrinsic` (a call to an
  x86 intrinsic with a pointer operand: AVX2 and AVX-512 gathers and scatters, AVX masked loads and
  stores, `lddqu`, `clflush`), `asm` (inline assembly with assembly text and a memory operand or a
  `memory` clobber), `bulk` (`memcpy`, `memmove` or `memset` called by name, as under `no_builtin`
  or `-fno-builtin`, or left as an intrinsic in a function the instrumentation skips) and `other`
  (a load, store, atomic or generic masked access without a callback: in a function marked
  `no_sanitize("address")`, marked `nosanitize` itself, or to another address space). A load,
  store, atomic or masked access is hooked when a callback was called since the function's
  previous memory operation or call: the instrumentation puts each callback just before the access
  it reports (a masked access's, one per lane, in blocks of their own just before it). clang turns
  AVX-512 masked loads and stores (`_mm512_maskz_loadu_pd`) into generic masked intrinsics, which
  are hooked; AVX2 and AVX-512 gathers stay x86 intrinsics, which are not. Functions are listed by
  unseen operations, with file and line from their debug information (a function without it has
  an empty `file` and `line` 0, and `--text` shows no place for it); one a header defines counts
  once. It prints `{"units", "functions", "hooked", "unseen": {"intrinsic", "asm", "bulk",
  "other"}, "top": [...]}`, each of `top` with `function`, `file`, `line`, `hooked` and the four
  unseen counts (`--text`: a table).

Exit 0 with a report, 2 on invalid input or when there is none: the program does not link the
runtime ("wrote no report"), ran no hooked load or store, or a process of the run ended without
running its exit handlers (a crash, `_exit`, `TerminateProcess`: the runtime writes its report
from `atexit`) or was still running when the program ended, or the runtime could not start; each
is a named error on stderr.

### The report

`forge cache run` prints one compact JSON object (`--text`: a summary for people):

| Field | Meaning |
|---|---|
| `program`, `exitCode` | what ran and how it ended |
| `geometry` | `source`, `lineBytes`, and per level `bytes`, `ways`, `sets` |
| `processes`, `threads` | processes that wrote a report; threads simulated, summed over reports |
| `loads`, `stores`, `bytes` | hooked accesses and the bytes they moved |
| `misses` | accesses that missed L1, L2 and the last level |
| `fills`, `usedBytes` | L1 lines brought in by misses, and how many of their bytes were read or written before they left L1 (or the run ended): `usedBytes / (fills * lineBytes)` is the share of fetched bytes used |
| `coherence` | with `--coherence`: accesses that missed because another thread's store invalidated the line since the thread last touched it, also counted in `misses` (below) |
| `reuse` | with `--reuse`: 20 counts of reuse distance, the number of other lines the thread touched since it last touched this one: [0] distance 0; [b] 2^(b-1) <= distance < 2^b; [19] a first touch, or one after the line left the window (below) |
| `loadsBySize`, `storesBySize` | hooked accesses of 1, 2, 4, 8, 16, 32 and 64 bytes, then of any other size (a 12-byte `<3 x float>`, a 56-byte piece of a `memcpy`) |
| `siteCount`, `sites` | access sites ranked by misses summed over the levels: `module`, `offset`, `function`, `file`, `line` and the counts above |
| `sharingCount`, `sharing` | lines several threads of one process stored to, ranked by `transfers` (stores by a thread other than the line's last writer): `kind` (`true` when two writers stored to a common byte, `false` when their bytes are apart), `process`, `address`, `untracked`, and per writer `thread`, `mask` (the bytes it stored to, bit k for byte k, as a `0x` hexadecimal string) and its first store's site |
| `overflow` | what did not fit the runtime's tables (below) |
| `limits`, `unsymbolised` | those tables' sizes; modules whose symbols could not be read, and why |

A site is the callback's return address: one per load or store in the code, and one per call of
`memcpy`, `memmove` or `memset`. On Windows dbghelp reads its function, file and line from the
PDB beside the module; on Linux the ELF symbol table gives the function, and the line is `null`
(`--text` says so).

### The model, not the machine

Every count is the simulation's, and differs from the hardware in these ways:

- **Caches per thread, not per core.** Each thread has its own L1 and L2, all threads share the
  last level, and nothing models threads that share a core or move between cores.
- **True least-recently-used replacement** in every set; hardware uses cheaper approximations and
  adaptive policies that vendors do not document. No prefetcher: a stream that the hardware
  prefetches misses every line here.
- **Non-inclusive, write-allocate, no write-backs.** A miss fills the line at every level that
  missed, a store's miss too; an L1 hit does not touch L2 or the last level; evictions write
  nothing back and evict nothing elsewhere.
- **Coherence only under `--coherence`.** Without it a store does not invalidate other threads'
  copies, so false sharing costs no misses; the `sharing` table reports it instead. With it a store
  invalidates its line in every other thread's L1 and L2: that thread's next access to the line
  misses both, is counted in `coherence` at its site, and is filled from the last level like any
  miss. The invalidation is lazy: the sharing table counts each line's stores, and a copy is stale
  once another thread's store has moved the count on since its thread last touched the line.
  Threads interleave as the host schedules them, so the last level's counts, `transfers` and
  coherence misses vary from run to run.
- **Real addresses.** Sets are picked from the addresses the run used, so conflict misses move
  with the memory layout, as on hardware: `matmul.exe ijk 200` missed L2 20,932 times in four
  runs, and 20,930 times in three with one more environment variable (300 bytes) set, its loads,
  stores, bytes, L1 misses and fills unchanged. The layout can also change from one run of a
  command to the next: in six runs of `matmul.exe ijk 512`, three with `--reuse`, L3 missed 98,308
  or 98,309 times, and L2 134,857,733 times in five and 134,858,757 in one.
- **Plain set index.** Every level picks the set from the line address (modulo the set count); a
  real last level hashes addresses over its slices.
- **Instrumented accesses only.** Code compiled without the flags (the C runtime, libraries,
  system DLLs), accesses the backend adds (register spills, stack arguments, saved registers) and
  what `forge cache gaps` counts are invisible. Instruction fetches are not simulated. The flags
  change the code a little: each callback is a call, around which the backend keeps values in
  other registers or on the stack, and `-fsanitize=address` implies
  `-fno-assume-sane-operator-new`, so the compiler no longer assumes that memory from
  `operator new` is reached through no other pointer.
- **Every line an access touches.** An access of any width references each line it touches, with
  the bytes it touches there: one miss per level if any of them missed, but a reuse sample and a
  fill per line. A masked load or store is one access per lane its mask enables. `memcpy` and
  `memmove` are simulated as a loop of line moves: each piece of the source within one line is
  read, then the same bytes of the destination written (they may span two lines); a `memmove`
  whose ranges overlap as a forward copy. `memset` writes its range line by line. All of a call's
  accesses count at its site.
- **Copies of the runtime.** On Windows an executable and a DLL that each link the runtime
  simulate apart: separate caches and reports, and a thread that runs code in both counts in each.
  On Linux an executable linked against a shared library that links its own copy binds the
  library's callbacks to the executable's copy (the first definition in lookup order wins), which
  then simulates both; the library's copy writes a report with no accesses.
- **Bounded tables** (below): overflow is counted, never dropped silently.

### Tables and overflow

| Table | Size | When full |
|---|---|---|
| threads | 256, each with its own tables: 1.9 MB with this machine's L1 and L2, 17.3 MB more with `--reuse`, 0.27 MB more with `--coherence`, committed at the thread's first access (Windows charges all of it to the commit limit then), given memory page by page as they fill | a later thread's accesses, and those of a thread whose tables cannot be allocated, go to `overflow.lostThreads` / `lostAccesses` |
| access sites per thread | 16384 | accesses at further sites count at one unattributed site (`overflow.unattributedAccesses`) |
| reuse window per thread (`--reuse`) | 2^18 lines (16 MiB of 64-byte lines) | the line touched longest ago leaves the window (`overflow.reuseWindowEvictions`); its next touch counts as a first |
| sharing table | 196,608 lines (1024 stripes of 256 entries, each stripe full at three quarters), 40 MiB, and 2 MiB of store counts with `--coherence` | stores to further lines go to `overflow.sharingUntracked`, and under `--coherence` invalidate nothing |
| writers per line | 8 (eight threads each storing to its own 8-byte slot of a 64-byte line) | further writers' stores count in the line's `untracked` |

The sharing table records every line any thread stores to, so a program that stores to more than
196,608 distinct lines (12 MiB of 64-byte lines) fills it with lines one thread wrote, and lines
first written later are not watched. The last level is one table in the process (16 bytes a way:
1.5 MiB for a 6 MiB 12-way L3).

### Measurements

Measured 2026-12-10 on an i5-1035G4 (4 cores, 8 threads; L1d 48 KiB 12-way, L2 512 KiB 8-way, L3
6 MiB 12-way, as forge cache run read them from Windows 11), with other work running throughout
(32% to 57% of the CPU busy at eight samples); timings are `forge bench` pairs, interleaved,
minimum (median). Every number that compares runs with and without `--reuse` was measured later
the same day, with less other work running (5% to 40% of the CPU busy at twelve samples), and
every one with and without `--coherence` later still (3% to 16% of the CPU busy at twelve
samples). The plain programs are built by the pinned clang-cl with `/O2 /MT
/clang:-gline-tables-only` and linked by lld with `/DEBUG`; the instrumented ones are compiled
with `/O2 /MT` and the `compile` flags, and linked with the runtime object, as in the example
above.

`matmul.c` multiplies two n x n matrices of doubles: `ijk` keeps the inner loop on k, so it reads
B down a column; `ikj` keeps it on j, so it reads B and writes C along rows (vectorised to 16-byte
accesses, the widest the default target has). n = 512:

| | ijk | ikj |
|---|---|---|
| hooked accesses | 269,221,893 | 202,113,029 |
| L1 misses | 134,871,045 (50.1%) | 16,908,293 (8.4%) |
| L2 misses | 134,857,733 | 16,908,293 |
| L3 misses | 98,308 | 98,309 |
| filled L1 bytes used, `usedBytes / (fills * 64)` | 12.8% | 100.0% |
| native time, 8 pairs | 236 ms (346) | 67 ms (123) |
| `forge cache run`, one run | 14.2 s | 3.8 s |
| `forge cache run --reuse`, one run | 33.5 s | 10.7 s |

ijk walks B's column at a 4 KiB stride, so (by the geometry's arithmetic) its 512 lines fall into
16 of L2's 1024 sets, 128 ways in all, and miss L2 as well as L1; one 8-byte double of each
64-byte line is used. ikj misses L1 and L2 once per line and uses all of it. Both miss L3 only on
the 98,304 lines of the three matrices and a few more. ijk's top two sites, both loads at
`matmul.c:10` in `ijk`, miss L1 and L2 on each of their 67,108,864 accesses: together, B's 512^3
reads.

`counters.c` runs four threads that each add 1 to their own `long long` counter (a relaxed atomic
load and store): `packed` puts the four in one 64-byte line, `padded` gives each a line. Natively,
10^8 additions per thread, 8 pairs: packed 379 ms (551), padded 271 ms (328). Under
`forge cache run` with 10^6 additions per thread, packed reports one line, `kind` `false`,
1,896,769 transfers in its 4,000,000 stores, and the four writers' masks `0xff`, `0xff00`,
`0xff0000`, `0xff000000` at `counters.c:23` in `count`; padded reports no shared line. The two
miss L1 13 and 17 times: without `--coherence` false sharing shows in `sharing`, not in misses.
With it, in three runs, packed misses L1 and L2 3,792,171 to 4,369,280 times, all but 13 of them
coherence misses, about one in two of its 8,000,018 accesses (and its transfers are 2,275,365 to
2,596,162); padded has none, and misses L1 17 or 18 times. `forge cache run`, 8 pairs: packed
254 ms (313) without `--coherence` and 654 ms (673) with it, 50 ns more an access; padded
113 ms (123) and 136 ms (147), 3 ns more.

Cost, on `matmul.exe ijk 256`: 33,751,045 hooked accesses, none to the line the thread touched
just before (reuse distance 0), so every one takes the simulation's full path. Per access is the
time less the plain build's, over 33,751,045, from the minimums:

| Run | Pairs | Time | Plain build in the same pairs | Per access |
|---|---|---|---|---|
| callbacks compiled in, runtime off (no `FORGE_CACHE_OUT`) | 10 | 123 ms (157) | 53 ms (55) | 2.1 ns |
| runtime on, run directly, reuse distances measured | 5 | 4,069 ms (4,805) | 54 ms (58) | 119 ns |
| `forge cache run`, symbolising included | 5 | 1,338 ms (1,378) | 52 ms (58) | 38 ns, 26x the plain run |
| `forge cache run --reuse`, symbolising included | 5 | 3,548 ms (3,692) | 48 ms (51) | 104 ns, 74x the plain run |

The first two rows were measured before reuse distances became optional: the second measured them,
as every run did then.

Against the SanitizerCoverage hooks forge cache used before, which see only 1- to 16-byte loads
and stores: the same program built with `/clang:-fsanitize-coverage=func,trace-loads,trace-stores
/clang:-mprefer-vector-width=128` and linked with that runtime makes the same accesses (equal
loads, stores, bytes, L1 misses and fills; L2 misses 1,285,237 against 1,284,790). In the same
pairs:

| Runtime | Pairs | SanitizerCoverage hooks | Callbacks | Callbacks less hooks, per access, from the minimums (medians) |
|---|---|---|---|---|
| off | 10 | 172 ms (219) | 194 ms (258) | 0.6 ns (1.2) |
| on, run directly, reuse distances measured | 6 | 4,217 ms (4,702) | 4,389 ms (5,165) | 5.1 ns (13.7) |

The callbacks' runtime-off minimum is 123 ms in the first table and 194 ms in the second,
measured minutes apart: compare within a table, not across.

A CPU profile of the direct run, reuse distances measured (`forge cpu --sample-child`, runtime
compiled with line tables, 1,821 samples), puts 81% of them in `cacheLookup` itself, 85% with the
renumbering of access times it calls. It reads the reuse-distance tree (2^19 counts of 4 bytes,
2 MiB) and the window's hash table (2^19 slots of 16 bytes, 8 MiB), both larger than this
machine's L2, and the sets of each level; without `--reuse`, only the sets. An access to the line
the thread touched last skips all of it: the n = 512 runs above, run time over hooked accesses,
cost 19 ns per access for ikj (66.4% such accesses) and 53 ns for ijk (none) without `--reuse`,
53 ns and 124 ns with it, under the lighter load stated above; on an idle machine, unmeasured.

`forge cache run --reuse` against `forge cache run`, on `matmul.exe` n = 256, 5 pairs: ijk
3,561 ms (3,609) against 1,405 ms (1,434), 64 ns more for each of its 33,751,045 accesses; ikj
1,147 ms (1,204) against 520 ms (564), 25 ns more for each of its 25,362,437, 66% of them to the
line touched last. Memory, from a program whose N threads each make one store and which then
reads its private bytes (all it has committed): 9 threads less 1, over 8, give 1.86 MB a thread
without `--reuse` and 19.2 MB with it, the sizes of the runtime's tables.

`forge cache run --coherence` against `forge cache run`, 5 pairs: on `matmul.exe ijk 256`
1,854 ms (1,943) against 1,367 ms (1,513), 14 ns more for each of its 33,751,045 accesses; on
`ikj 256`, whose accesses to the line touched last now take the full path too, 849 ms (942)
against 531 ms (552), 13 ns more for each of its 25,362,437. Without the switch nothing is
measurably slower: the runtime from before `--coherence` and this one took 1,426 ms (1,432) and
1,407 ms (1,494) on `matmul.exe ijk 256`, 5 pairs. Memory, from the program used for `--reuse`:
2.14 MB a thread with `--coherence` and 1.87 MB without, and with one thread 2.43 MB more, 2 MiB of
it the store counts.

`forge cache gaps toolkit/cache.cpp toolkit/lines.cpp -j 1`, on two of forge's own units with
their `compile_commands.json` commands (clang-cl `/O2 /WX`, C++23), took 14.2 s and 13.4 s in two
runs and found 302 functions. The callbacks see all 13,719 of their memory operations; none is
unseen (the fixture's units, below, hold one of each unseen kind, and each is counted).

### Tests

`bash toolkit/build.sh --cache` builds a fixture program with the pinned clang and the flags
`forge cache flags` prints, as above (on Windows a compile step with the flags, then a link step
without them; on Linux one step), runs its scenarios under `forge cache run --geometry ...`, and
checks counts worked out by hand from each scenario's accesses: two passes over 1 MiB, one byte a
line, miss all 32,768 accesses at every level, the second pass at reuse distance 16383; 32 lines
that fit L1 miss only on their first touch; two lines alternating in a direct-mapped L1 miss every
time there and twice in L2; a 3-set last level picks sets modulo 3, and a 2-way one keeps two
alternating lines that L1 and L2 cannot hold together; a hand-written line sequence gives
distances 0, 1 and 3; 600,000 alternating accesses keep distance 1 across the runtime's
renumbering of its access times; 2^18 + 8 lines of 16 bytes push 16 lines out of the reuse
window (these run with `--reuse`; without it the report has no reuse counts in the totals or at
any site, no `overflow.reuseWindowEvictions` and no `limits.reuseWindow`, `--text` says they were
not measured, and the misses are the same); a load straddling two lines counts one miss per level
and two fills; a 64-byte load and an
unaligned 32-byte store reference the 4 and 3 lines they touch, each access one miss per level,
and count as 64 and 32 bytes; a `memcpy`, a `memmove` and a `memset` count the loads, stores,
misses and reuse distances of the loop of line moves above, each at its call's site, and still
copy and fill; access sites rank by misses, and one site run by two threads counts both; two
threads storing to disjoint bytes of one line are `false` sharing with their exact masks, to the
same bytes `true`, to different lines not shared; a ninth writer's stores are counted as
untracked; under `--coherence`, with threads that take turns for 100 rounds so every count is
exact, four threads adding 1 to their own int of one line miss L1 and L2 on all 400 of their
loads, 396 of them coherence misses (without the switch only the 4 first loads miss, and the
report has no `coherence` field), and with the ints a line apart only the first loads miss; a
thread loading a value another stores, the loading thread first, has 99 coherence misses in its
100 loads, and so does one that pushes the line out of its L1 each round, its L2 copy stale too; a
thread's own stores leave its copies valid; `--text` gives the count and its share of L1 misses;
the top site's function, and on Windows its line, are the fixture's; the fixture named
as `<dir>/fixture.exe` starts from the current directory, on Windows also with
`NoDefaultCurrentDirectoryInExePath` set. A C++ program (clang++ on Linux) that makes and deletes
an array of a class with a destructor, throws, calls `longjmp` and calls AddressSanitizer's
poisoning and container interface runs to its end and reports only the array cookie's store and
load and the thrown value's store. Error cases: a program without the runtime, one that ran no
hooked access, one that called `_exit`, and malformed or unsupported geometries.
`forge cache gaps` is run on a C unit and two C++ units under `/WX` (`-Werror`), whose functions
each hold one kind of operation (a 32-byte load and store, a 16-byte one, an AVX2 gather, an
AVX-512 masked load, scalar accesses, a `memcpy` through the runtime and one left a call to the C
library, an atomic add, an `asm` statement with a memory operand, a 4-byte and a 16-byte access in
functions without callbacks, an array cookie's store and load, a function named as the one clang's
ignorelist exempts), and a header's member function both C++ units compile, which counts once as
`ns::Box::sum`; it checks each function's counts, file and line.

## forge tokens

The tokens of a C or C++ file as forge reads them, without a compiler: the scanner and the
preprocessor the source tools are to share, printed so that what they read can be read and checked.
Nothing is compiled. forge may run a gcc outside the repository, with `-E -v` on empty input, to ask
which directories it searches (see the compiler's own headers below), and never one inside it;
`--reference` runs the pinned clang's preprocessor.

```
forge tokens <file>[:<first>-<last>] [--expanded [--replay M]] [--json]   one file's tokens
forge tokens --all [--expanded [--replay M]] [--top N] [--json]           counts and seconds
forge tokens --reference (<file>... | --all) [--replay M] [--top N]       against clang's
```

A row is `<line>:<column>`, kind, class and spelling, two spaces apart; the column counts characters.
Line splices are removed (a backslash, any blanks and the line end; a token that had one keeps the
place it starts at), comments are dropped, and adjacent string literals are one token. A `.c` file
is C: `class`, `new`, `template` and `this` are names there, `restrict`, `_Generic` and `_Bool`
keywords, the alternative tokens (`and`, `not`) names. Any other file is C++.

A file the command line names is the file of that path made absolute, with each Windows 8.3 short
name in it (`RUNNER~1`) spelled long, as git spells the repository's top: from a directory reached
by a short name, a file has its entry in `compile_commands.json` and is shown as from the long name.

A file is read in the dialect of its compile command, the `-std` and target of its entry in
`compile_commands.json` as `--expanded` takes them (a file without an entry: those of the first unit
of its language; no database: the host's target in the newest standards forge knows, with GNU's
extensions, `gnu++23` and `gnu23` for a `.c` file), and an included file in the dialect of the unit
including it. A `.c` file is C and any other C++, but for a `.h` file of a repository whose sources are
C alone (a `.c` file among them, and no file but `.c` and `.h` ones): it is read as C, as every unit
that includes it is, so that its functions have the keys a C unit's calls give them (the merge line,
under `forge tokens --resolved`). Clang's own default (`gnu++17`, `gnu++14` for a Windows target, `gnu17`) is not taken:
code without a database is as likely new as old, and C++20's keywords read as names turn a
requires-clause into a declaration. The dialect decides, as clang 23.1.1 decides it:

- where a token ends: `<=>` from C++20; `1'000` from C++14 and C23; raw strings from C++11 and in
  gcc's C from C99; `u"x"` from C++11 and C11, `u8'x'` from C++17 and C23; `<::` as `<` and `::`
  from C++11; no `//` comment and no digraph in strict C89; `1p+3` one number in C from C99;
  `0xe+1` two tokens with Microsoft's extensions;
- which words are keywords: clang's own answer for each (`__is_identifier`), so `inline` is a name
  in C89, `bool` one before C23, `co_await` one before C++20, and clang's `__attribute__` a keyword;
  and from C++20 the `import` or `module` that starts a directive (first on its line or after a
  line's first `export`, with a word or a `:` after it on the line, for `import` also a header's
  name and for `module` a `;`), which is a name anywhere else;
- which literals it takes: the built-in suffixes (`u`, `ll`, C++'s `z`, C's `wb`, `f16`, `i64` for
  a Windows target), a user-defined suffix from C++11 (`_x`, not `__x`; without the `_` only the
  library's, `ms` from C++14, `d` and `y` from C++20), where a digit separator may stand, the
  digits of each base, the escapes of a character or string with C++23's `\x{...}`, `\o{...}`,
  `\u{...}` and `\N{name}`, and the values an element of each encoding holds.

A name after a string or character is its suffix only when it is a user's or, after a string, the
library's (`"x"_id`, `"x"sv`): `"%"PRIu64` is a string and a name. An identifier holds the
characters clang takes there (Unicode's XID sets in C++ and C23, the ranges of the C11 and C99
annexes in older C), and a universal character name in one is the character it names: `caf\u00e9`
is `café`. Those sets and the character names of `\N{...}` are data, `unicode.txt`, which
`unicode.py` writes from the answers of clang itself. The names are those of the Unicode Character
Database (16.0.0, the newest whose names clang 23.1.1 takes all of); the file's header holds the
database's licence, and `build.sh` stops at a file without its names.

| kind | what |
|---|---|
| `name`, `keyword` | an identifier; a keyword of the file's dialect |
| `literal` | a number, character, string, `true`, `false`, `nullptr` or `NULL` |
| `operator` | a punctuator, with digraphs (`<%`) and alternative tokens (`and`) classed as what they stand for; `>>` is one token, as the language's preprocessing tokens have it, which a parser splits where it closes two template lists |
| `header` | the `<file>` or `"file"` of an `#include`, of a `__has_include` on the line of an `#if`, and from C++20 of an `import` that starts a line or follows a line's first `export` |
| `pragma` | with `--expanded`, a pragma that is not obeyed: its text |
| `other` | what starts no token: a character such as `@` or a lone backslash, a universal character name no identifier can hold where it stands, a quote without its closing one (with the rest of its line, as in clang), `''`, a raw string that never closes or whose delimiter the language does not take |

| class | what |
|---|---|
| `NULL` | `nullptr`, `NULL`; with `--expanded`, whatever a macro named `NULL` expands to, as one token |
| `ZERO`, `ONE` | an integer 0 or 1 however written (`0x0`, `1u`, `0b1`) |
| `INT=<value>` | any other integer, in any base, with digit separators and any standard suffix |
| `FLOAT=0`, `FLOAT=1`, `FLOAT` | a floating literal, decided on its digits (`0.0f`, `1e0`, `0x1p0`), never by a rounding conversion |
| `NUL`, `CHAR=<code>` | `'\0'`; any other character literal, by its code (`'\n'` and `'\x0A'` are both 10) |
| `true`, `false` | themselves |
| `STR` | a string with any prefix, raw or not |
| `+<suffix>` | after any of these, a user-defined suffix, part of what the literal is (`INT=100+ms`, `STR+sv`) |
| `-` | a token of another kind, and a literal the dialect does not take (`0x`, `08`, `1__x`, `1'`, an integer beyond 64 bits, `'\x'`, a character its type does not hold, strings joined across two encoding prefixes) |

No input fails the scan: what is no token is `other`, a literal the dialect does not take has the
class `-`, and a block comment that never closes is the rest of the file. With `--expanded` each of
those that the program holds, so not one under an inactive branch, is a problem of the unit, named
on stderr with its place. `--json` gives `{"file","tokens":[{"line","column","kind","spelling"}]}`
with `class`, `value`, `suffix` and `punctuator` where a token has them, and `pieces` for a string
joined from several: each one's `line`, `column` and `spelling` (with `--expanded` its `file`,
`invocation` and `argument` too).

`--expanded` preprocesses the file (translation phase 4) and prints the program a compiler would
see, with two more columns before the spelling:

- The calls a token went through: `M` for a token of a macro's text that came through a call of M
  last (a token of M's body, or one M's `#` or `##` made), `(M)` for a token the user wrote that M
  took as an argument last, then `<N` for each call that call is inside, `-` for a token of the
  file's own text that no call took. A token of a macro's text has the place of the call that
  stands in the program's text, a token the user wrote the place it is written at. `--json` gives
  each token `invocation` (an index into `invocations`) and `argument` (the user wrote it), and for
  a token of a macro's text where that is written, `spelledFile`, `spelledLine` and `spelledColumn`
  (in the `#define` for a token of a body), with `origin` when no text holds it: `pasted` (made by
  `##`, placed at its left operand), `stringified` (made by `#`, placed at that `#`) or `computed`
  (put for `__LINE__`, a compiler query, `_Pragma` or a call of NULL, placed at that name).
- Each of `invocations` has its `macro`; `file`, `line`, `column`, where the call's name is written
  (in a `#define` for a call a body makes); `endLine`, `endColumn`, after its name or its `)`, with
  `endFile` when that is in another file; `parent`; `written`, the nearest call up its parents whose
  name stands in the program's text, when that is not the call itself (that call's stretch is the
  text of the program this call's tokens replace, and its end is moved past text that a call under
  it took as arguments: `#define F G` and `F(1)`); `outer`, the call in a file's own text it is
  under; `definitionFile`, `definitionLine`, `definitionColumn`; `arguments`, each with `line`,
  `column`, `endLine`, `endColumn` (the `,` or `)` that ends it) and `uses`, how often the
  replacement holds it, 0 for one the macro drops; `firstToken` and `endToken` for a call in a
  file's own text, the tokens of the unit it came to, equal when it came to none; `inDirective` for
  a call in a directive's line. A record with `copyOf` is no call: it stands for the call numbered
  so, whose tokens `parent` took as arguments after it was replaced (`EVAL(G ARGS())`), so that a
  token names every call it went through. `readings` lists the files read, the unit's own first:
  `file`, `firstToken`, `endToken`, and for an included one `parent` and the `line` of its
  `#include`. The text as written is derived from these: a token without an invocation is written
  where it stands, and a call in a file's own text replaced the tokens from its start to its end.
- The line of the `#if`, `#elif` or `#else` the token is under, `!<line>` when that branch is not part
  of the program, `-` outside every conditional. The tokens of an inactive branch are kept where they
  stand, unexpanded; nothing in one can fail the file and its `#define`s define nothing. `--json` gives
  each token `branch` and each of `branches` its `file`, `line`, `column`, `arm` (0 for the `#if`,
  one more for each `#elif` and `#else`), `group` (the branch of the conditional's `#if`, the same
  for all its arms), `active`, `condition` and `parent`.

Other code of the toolkit reads a unit through `forge.h` ("forge tokens"): `SourceSession` finds
the repository, lists the files `--all` reads (`sources`), gives a path as it is shown (`shown`)
and preprocesses a file into a `SourceUnit`, which has the dialect it was read in and the C++
standard library it is compiled against (`mode`) and whose tokens, calls, arguments, branches and
readings are what `--json` prints;
`SourceUnit::slice` gives the tokens between two offsets of a file, `SourceUnit::place` the text
of the program a token stands for, and `SourceLines` the line and column of an offset from a
table, without reading the text again. `splitTarget` reads `<file>:<first>-<last>`.

With `--replay on` (`SourceSession::replay`) a file included again is not read again when all that
its first reading rested on is as it was: the macros its words name and the macros those name, the
`#pragma once` and include guards it asked about, the dialect, the include directories, the file it
was found as and under what name, and for a Windows target where a search through the directories of
the files including it ended. What that reading came to is copied, and each reading of the unit gets
a `variant`: two readings of a session have the same one only when they are alike from their first
token to their end, in every unit of the session. A reading that rests on the unit's other readings
is not kept, nor one that includes it: one that reads `__COUNTER__`, `__INCLUDE_LEVEL__` or
`__BASE_FILE__`, pops a macro that no `push_macro` of its own kept or leaves one of its pushes open,
`#import`s, or stops at a limit; one that pushes a macro and pops it again is kept. `--replay check`
reads each unit both ways and makes a difference a problem. `--replay resource` and `--replay
check-resource` do the same for the headers found in the include directory of clang's resource
directory (`-resource-dir`, the one beside the compiler, or on Windows the pinned LLVM's for a file
without a command) and the readings within them alone, and read every other inclusion each time.
Each prints on stderr the inclusions replayed and read, the MiB kept, and the seconds spent matching
keys, copying and finishing units.
Over nektar++ 5.0.3 (1311 units, no database), before a reading that pushes and pops was kept,
replay reads 1684 of 6508 inclusions and keeps 172 MiB; `--all --expanded` takes 3.44 s against
3.64 s without it (fastest of 5, interleaved) and 414 MiB against 184 MiB: copying the replayed
tokens (0.94 s) and finishing the units they stand in (1.14 s) take most of what not reading them
saves.

`--replay on` keeps every variant it can, with no bound on its memory. Keeping the readings that
push and pop raised its peak commit (one run each of `forge tokens --all --expanded --replay on`,
without and with that rule) from 1,048 to 1,882 MiB on micropython, 1,992 to 4,730 MiB on
JarkViewer, 1,211 to 5,942 MiB on rocksdb and 1,139 to 13,203 MiB on folly. `--replay resource` is
the mode for large trees: on 20 trees, these four among them, its peak was 22 to 96 MiB above
`--replay off`'s, one run each.

How it reads:

- Macros expand as the standard says: arguments first, except under `#` and `##`; a macro is not
  expanded inside its own expansion; variable arguments, `__VA_OPT__` and gcc's `, ## __VA_ARGS__`;
  `__LINE__`, `__FILE__`, `__COUNTER__`, `__BASE_FILE__`, `__FILE_NAME__` and `__INCLUDE_LEVEL__`.
  `__DATE__`, `__TIME__` and `__TIMESTAMP__` are fixed text (`"??? ?? ????"`, `"??:??:??"`,
  `"??? ??? ?? ??:??:?? ????"`), so that no two runs differ by the clock; `--reference` defines the
  three names so for clang too.
- A condition is computed as clang computes it, in 64-bit signed and unsigned arithmetic. A name
  that is no macro is 0 and not `defined`; every such name a condition asked for that no file read
  defines is counted (`undefined macros in conditions`). A character has the sign of its type on
  the unit's target (`'\xff'` is -1 where char is signed, 255 on Arm Linux) and computes as
  unsigned where its type is (`'a' - 98 < 0` is false on Arm Linux, and `U'A' - 66 < 0`
  everywhere), `true` and `false` are names in C before C23, and a `defined` that a macro's
  expansion made is the operator, and
  counted (`defined from a macro's expansion`). Problems, with the condition false: a call of a
  name that is no macro (`#if UNKNOWN(1)`), a number or character with a user-defined suffix, a
  number no 64-bit type holds, a division by zero whose value is used, anything that is no
  expression, and an operand inside more than 200 parentheses, unary operators and arms of `?:`
  together (each level is a call of the evaluator; clang reads 1,000 parentheses, and a chain of
  binary operators has no bound in either). Problems, with clang's value: an overflow whose
  value is used (signed arithmetic, a shift by 64 or more or out of the type) and a decimal number
  without a suffix that only an unsigned type holds.
- A unit starts with the macros clang 23.1.1 predefines for the target (`--target`, else the machine
  forge was built for), the driver (clang, or clang-cl for a cl-style command) and the `-std` of its
  entry in the `compile_commands.json` at the repository's top, then the entry's `-D` and `-U`:
  `__clang__`, `__GNUC__`, `_MSC_VER` and `_WIN32` for a Windows target, `__linux__`, `__x86_64__`,
  `__cplusplus`, the feature-test macros. They are data, `predefines.txt`, which `predefines.py`
  writes from the answers of clang itself (`clang -dM -E`, 430 of them: six targets, two drivers,
  C and C++, every standard) and checks by rebuilding each answer from the file. A gcc or cl command
  is read as clang's, and `-ansi` as the oldest standard. Not modelled: options that change the
  macros further (`-O`, `-m`, `/MD`, `-fno-exceptions`), and the installed Visual Studio's version
  (`_MSC_VER` is clang's own default, 1933). A target or standard the file has nothing for is a
  problem of the unit, named on stderr; so is a target with a version of its system or compiler
  (`x86_64-apple-macos14`, `x86_64-pc-windows-msvc19.38`) or another environment (`gnux32`), whose
  macros differ. An option that changes the unit's text and that forge does not read is a problem
  of the unit too: a language other than the file's (`-x c`, `/TC`, `/TP`), a forced include
  (`-include`, `-include-pch`, `-imacros`, `/FI`), and Microsoft's extensions switched against the target
  (`-fms-extensions` off Windows, `-fno-ms-extensions` on it). A
  file the database does not name (a header) is read with the options of the database's first unit
  of its language (C for a `.h` of a repository of C alone, as above), and without a database as plain clang for the host with `-std=gnu++23` (`gnu23`
  for a `.c` file), its headers searched for in the platform's installed ones after the
  repository's, as the compiler's own: on Windows, as that clang searches them, first clang's own
  (the include directory of clang's resource directory, `lib/clang/<version>/include`: the pinned
  LLVM's in the toolchain cache, and only if those are absent the `lib/clang/<n>/include` beside
  `forge.exe`: its cpuid.h, x86intrin.h, and an iso646.h that defines nothing in C++), then
  the directories of the INCLUDE variable when it is
  set, else the include directory of the newest MSVC under `Microsoft Visual Studio` and the ucrt,
  um, shared and winrt directories of the newest Windows SDK, in either Program Files directory
  (newest by the numbers of the version: 14.39 is newer than 14.4); on Linux those the `gcc` (C)
  or `g++` (C++) on PATH lists when asked, as for a gcc command below (gcc's own include directory
  holds its copies of clang's cpuid.h and the like). Without one outside the repository, the run
  says so and scans: the newest libstdc++ under /usr/include/c++ with its target directory and
  `backward` (C++ only), the newest gcc's own include directory under /usr/lib/gcc/<triple>,
  /usr/local/include, /usr/include/<triple> and /usr/include, for the first triple there that names
  linux and the machine's processor; the newest is not always the gcc a build runs (Ubuntu 24.04:
  g++ is gcc 13, and gcc 14's directories are beside it). None are looked for on another system.
  When any are missing, the run (`--expanded`, `--reference`, `--resolved` and `forge similar
  --source`) says which once on stderr, after what it prints, and reads on; with no MSVC or Windows
  SDK found, it says how many units were read without them and how to get them (the Visual Studio
  Build Tools with the C++ workload, or `toolkit/fetchMsvc.sh` from a clone). A unit with a command
  is searched in what its command names and in its compiler's own headers: the resource directory of
  that compiler, or the run reports it missing.
- `__has_include` is answered from the search: 1 for a file forge finds, 0 for a `"header"` it
  does not, and 1 for a `<header>` it does not: the header of a compiler or library whose directory
  the command leaves to the compiler is taken as there, and each one is counted by its name
  (`headers taken as present`), so the guess shows. Its operand is expanded when it is a macro, and `<...>` on the line of an `#if` is
  one name. Outside a directive it is a problem, as in clang. `__has_embed` says 1, 2 for a file
  without bytes (a byte order mark is three) or cut to none by `limit`, and 0 for a file forge does
  not find.
- The compiler's other questions (`__has_feature`, `__has_extension`, `__has_builtin`,
  `__has_constexpr_builtin`, `__has_attribute`, `__has_cpp_attribute` or in C `__has_c_attribute`,
  `__has_declspec_attribute`, `__has_warning`, `__is_identifier`, `__is_target_arch` and its
  kin) get clang 23.1.1's own answers (`__building_module`, which clang's own headers ask, is 0:
  forge builds no module) for the unit's target, driver and standard, wherever they
  stand: `__has_cpp_attribute(nodiscard)` is `201907L`. The answers are data, in `predefines.txt`
  with the macros. clang has no list of the names its questions know, so `predefines.py` asks each
  question of every run of identifier characters in the clang binary and keeps the names some
  answer is not 0 for (13,387 questions, asked under each of the 430 configurations). A question
  without an answer there is 0, as clang says for a name it does not know, and is counted by its
  text (`compiler queries without an answer`); `compiler queries` counts all of them by name.
- A header is searched for as clang searches: a quoted name in the directory the including file
  was found in (for a Windows target, as Microsoft's compiler does, then in those of the files that
  include that one, innermost first), then in the entry's `-iquote` directories; both forms in its
  `-I` (`/I`), `-isystem` (`/external:I`), the compiler's own, `/imsvc`, MSVC's and the Windows
  SDK's, and `-idirafter` directories, in that order. A directory named twice is searched once,
  where clang searches it: a `-I` directory that is also a `-isystem` or `-idirafter` one at that
  one's place. An option given through clang-cl's `/clang:` with its value in the next argument has
  the value behind a `/clang:` too (`/clang:-isystem /clang:dir`).
- The compiler's own headers are found as the build runs the compiler, the command's first
  argument: a path as written, or under the command's directory, and a bare name in the first of
  PATH's directories that has it (with `.exe` on Windows), links followed. A clang (any name with
  `clang` in it: clang++, clang-cl, clang-18) searches its resource directory's include,
  `<its bin>/../lib/clang/<major>/include`, as `clang -v` and `clang-cl -v` 23.1.1 list it: after
  `-isystem` and `/external:I`, before `/imsvc`; `/X` keeps it, `-nobuiltininc` leaves it out,
  `-nostdinc` leaves it out with every directory but `-I`, `-isystem`, `/external:I` and
  `-idirafter`, and the last `-resource-dir` names the resource directory instead. clang knows its
  own major; forge, which does not run it, takes the newest numbered directory under lib/clang that
  has an include directory. A gcc (any name with `gcc` or `g++` in it) is asked: forge runs it as
  `<gcc> -x c -E -v -` (`-x c++` for C++) on empty input in its own directory, once a run for each
  gcc and language, compiles nothing, and searches what it lists, in its order, after `-isystem`:
  the directories under `#include <...> search starts here:` up to `End of search list.`, and
  those under `#include "..." search starts here:` for the quoted form alone, after `-iquote`.
  `-nostdinc` asks nothing and searches none; `-nostdinc++` searches the C list, which is the C++
  list without libstdc++'s. A gcc inside the repository is never run: it is code of whatever was
  cloned. One whose file, or the directory that names it (a link in the repository to a gcc
  outside it, a PATH directory in the repository), is inside the repository's top is a problem of
  each unit, `compiler inside the repository is not run`, which then reads none of its headers; so
  is a gcc that exits with an error or lists no directories. A clang for a Linux target (`--target`,
  or the host's) searches what clang 23.1.1 does (`Linux::AddClangSystemIncludeArgs`): libstdc++'s
  directories of the gcc installation it picks, its resource directory, then its
  `../include/<triple>`, usr/local/include, the installation's `<triple>/include`,
  usr/include/<arch>-linux-gnu, include and usr/include, all under `--sysroot`; `-nostdinc++` leaves
  out libstdc++'s, `-nostdlibinc` all but the resource directory. The installation is clang's: under
  the sysroot, sysroot/usr and the clang's `bin/..` (without a sysroot `bin/..` and /usr), the first
  with one, in lib64 and lib, `gcc/<triple>` and `gcc-cross/<triple>` for the target's triple, it
  without an `unknown` vendor and clang's names of the processor's (x86_64, aarch64); the newest
  version whose directory has crtbegin.o, a version without a minor (`9`) newer than one with it
  (`9.3.0`); libstdc++'s directories the first of clang's candidates that exists (include/c++/<version>
  with Debian's `<triple>/c++/<version>` or its own `<triple>`, then `backward`). Each list is copied
  from `clang++ -v -E` over a tree in that layout. A clang-cl's `-nostdlibinc` (through `/clang:`)
  is its `/X`: it leaves out MSVC's directories and keeps its own, `/imsvc`'s and the DIA SDK's. A
  cl has no headers of its own, and any other name (cc, c++) is known by the file a link leads to. Problems of the unit, each
  naming what it names: a compiler that is not on this machine, a clang without
  lib/clang/<major>/include, a gcc inside the repository or that lists no directories when asked,
  a compiler of another kind, a `-resource-dir` without an include directory, and for a
  Linux clang `-stdlib=libc++`, a Gentoo gcc configuration (etc/env.d/gcc), Red Hat's toolsets
  (/opt/rh, without a sysroot), a 64-bit multilib directory (`<version>/64/crtbegin.o`) and a
  32-bit gcc with one newer than the gcc clang would otherwise take, which clang reads and forge
  does not; and a clang with its GNU driver for any target but Linux (Windows's MSVC or MinGW,
  macOS, bare metal), whose system directories forge does not derive, unless `-nostdlibinc`. clang only skips a directory that is not there; forge says so,
  since every header of the compiler's would then be missing.
- An option that changes where headers are searched for and that forge does not follow is an
  option the unit's command has that forge does not read (named, the first of its command): from
  clang 23.1.1's options `-I-`, `-ibuiltininc`, `-nostdsysteminc`, `-cxx-isystem`, `-iprefix`,
  `-iwithprefix`, `-iwithprefixbefore`, `-iwithsysroot`, `-isysroot`, `-isystem-after`,
  `-stdlib++-isystem`, `-iframework`, `-iframeworkwithsysroot`, `-ivfsoverlay`, `-F`, `-m32`,
  `-mx32` (another target, with a gcc installation of its own),
  `--gcc-toolchain=`, `--gcc-install-dir=`, `--gcc-triple=` and clang-cl's `/external:env:`;
  `--sysroot` for any compiler but a clang for Linux; and `-nostdlibinc`, `-nobuiltininc` and
  `-resource-dir` for gcc, which has none of them.
- MSVC's and the Windows SDK's directories are those clang-cl 23.1.1 derives from a clang-cl
  command's `/winsysroot`, `/vctoolsdir`, `/vctoolsversion`, `/winsdkdir`, `/winsdkversion` and
  `/diasdkdir` (or `-winsysroot` and so on), in its order: the DIA SDK's include, MSVC's include and
  atlmfc/include, the SDK's ucrt (when MSVC's include has no stdlib.h), shared, um, winrt and, from
  10.0.17134, cppwinrt. A version not named is the newest by its numbers (14.100 after 14.44), as
  clang reads them. `/X` leaves out all but the DIA SDK's (and keeps clang's own), `-nostdinc` those and `/imsvc`'s. A
  directory the options name, or a version under it, that is not there is a problem of the unit;
  clang-cl only skips it.
- Without `/winsysroot` or `/vctoolsdir`, a clang-cl command searches what clang-cl 23.1.1 finds
  installed (llvm's `MSVCPaths.cpp`), read once a run from the environment forge was started
  with, each list from the environment checked against `clang-cl -v`:
  after the DIA SDK's, the directories of INCLUDE, then of EXTERNAL_INCLUDE, as written but for one
  separator at the end, when they name any and no option names MSVC, the SDK or a version of either
  (`/vctoolsversion` and `/winsdkversion` keep them out too); else MSVC from `VCToolsInstallDir`,
  else `VCINSTALLDIR`, else the first directory of PATH with `cl.exe` beside `link.exe` that is a
  toolchain's bin (`VC\Tools\MSVC\<version>\bin\Host<arch>\<arch>`, `VC\bin`, `VC\bin\<arch>`, and
  Microsoft's internal `<arch>ret` layout, whose include directory is `inc`). Where clang-cl asks
  the Visual Studio setup API and the registry, which forge does not, forge scans ProgramFiles and
  ProgramFiles(x86): MSVC is the newest version with an include directory under any
  `Microsoft Visual Studio\<year>\<edition>\VC\Tools\MSVC` (`/vctoolsversion` names another under
  that edition), and the SDK, unless `/winsdkdir` names one, the newest under the `Windows Kits\10`
  whose Include has the newest version with a ucrt directory (`/winsdkversion` names another, as
  written). The order and spelling are then `/winsysroot`'s: `<MSVC>\include`,
  `<MSVC>\atlmfc\include`, `<SDK>\Include\<version>\ucrt`, `shared`, `um`, `winrt` and, from
  10.0.17134, `cppwinrt`, each from the Program Files directory as the environment spells it. The
  scan stands in for clang's query, which by llvm's source (`findVCToolChainViaSetupConfig`, not
  run against a Visual Studio) takes the newest Visual Studio installation and its default MSVC
  (`Microsoft.VCToolsVersion.default.txt`), and the registry's `KitsRoot10`, and can differ from it: a run that used it says so once on stderr (`MSVC and the Windows SDK found by
  scanning ProgramFiles and ProgramFiles(x86), ...`). No MSVC found, no SDK found, and an INCLUDE
  and EXTERNAL_INCLUDE of no directory that is there are problems of the unit. On Windows forge
  sets INCLUDE, when it is not set, to the fetched MSVC in the toolchain cache
  (`adoptFetchedMsvc`) for the compilers it runs; a compile command never reads that INCLUDE, as
  the fetched MSVC is not one clang-cl would find installed (a unit without a command does).
- The first directory that has the file ends the search, and the file is read there, inside the
  repository or outside it (a compiler's or a library's header is read as the repository's are). One
  that cannot be read (its bytes are not UTF-8) is refused: a problem of the unit, named, and no
  later directory's file is taken in its place.
- A header found nowhere is the one file of the repository whose path ends with its name: a build
  may generate the directory a command names. Two such files are not chosen between: the include
  counts as unresolved and is named on stderr.
- A file is one file under every name: named through `./`, `..`, a link or, on a disk that ignores
  case, another case, it is read once under `#pragma once` and has one include guard.
- `__FILE__` is spelled as clang spells it: the unit's name as its command has it, and for a header
  the directory it was found in as the command or the including file names it, the machine's
  separator (`\` on Windows) and the name as the `#include` has it (`src\sub/d.h`). For a header
  found as the repository's one file of its name it is the path from the repository's top.
  `__FILE_NAME__` is what follows the last separator.
- An `#include` line names one header: one that names none (`#include`, `#include 42`, `<a.h`
  without its `>`, `""`) is a problem and includes nothing; tokens after the name are a problem and
  the header is read all the same, as in clang. A name a macro gives in angle brackets is joined
  from its tokens with a blank wherever one stood.
- An included file is read in place, tokens and all, with the macros of that place: a header gives
  each unit what that unit's macros make of it, and an X-macro list included twice gives two
  different expansions. Nothing of a header is kept from one unit to the next but its text and its
  scanned tokens. A header with an include guard or `#pragma once` is read once a unit; the
  summary says how many includes were read and how many were skipped that way.
- An `#error` or `#warning` in an active branch is a problem of the unit, named on stderr with its
  place and its message; the file is read to its end all the same.
- Conditionals are checked where they are obeyed: a second `#else`, an `#elif` after the `#else`, a
  conditional its file does not close, an `#ifdef` (`#ifndef`, `#elifdef`, `#elifndef`) without a
  macro name, which is then false, or with more than one, and tokens after an `#else` or `#endif`
  are problems; so is a directive that is none of the language (`#assert`). In a branch that is not
  read nothing is looked at.
- `#line`, and the `# 12 "file"` a preprocessor writes, moves `__LINE__` and `__FILE__` as in clang.
  A token's own position stays where it is written; `--json` gives each token read under a `#line`
  its `presumedLine`, and its `presumedFile` when one was named, beside that.
- `#include_next` goes on through the include directories after the one the file being read was
  found in; in a file that was not found in one it is an `#include`, as in clang. `#import` is an
  `#include` of a file that is read once, and reads nothing the unit has read already, by
  `#include` too. For a Windows target it is Microsoft's import of a type library, a problem, as
  clang refuses it.
- A `#pragma` line, a `_Pragma("...")` and, for a Windows target, Microsoft's `__pragma(...)` is one
  token of kind `pragma` where it stands, its spelling the pragma's text (`omp parallel for`).
  Three are obeyed instead and leave no token: `once`, and `push_macro("X")` and `pop_macro("X")`,
  which keep and bring back a macro's definition, a built-in one's too (`__LINE__`); one without
  a plain string in parentheses is a problem and does nothing, as a `_Pragma` of a string with a
  user-defined suffix is.
- Limits, so that no input hangs or exhausts memory: 200 nested includes; macro calls 200 deep in
  their arguments; macro replacements nested 65,536 deep; a unit's 4,194,304 tokens, also in every
  buffer an expansion fills on the way; 4,194,304 macro calls, as many arguments of calls and as
  many readings of files (a file without tokens included again and again);
  16,777,216 bytes of text made by `#` and `##`. Each is checked before anything is written, so
  nothing grows past it. A unit that reaches one is read up to there, named on stderr (`read in
  part: ...`) and counted as `truncated`.
- Adjacent strings are one token after expansion; the strings of the program join across the
  tokens of an inactive branch between them, as the compiler has them.
- A macro named `NULL` is one token of class `NULL` where its call stands, whatever its header
  spells it as (`0`, `((void*)0)`, `__null`); `--reference` compares what it expands to. A `NULL`,
  and in C before C23 a `true` or `false`, that no macro defines is a literal after an `#include`
  forge did not find, whose header may define it, and a name before it and after its `#undef`
  until the next such `#include`. Without `--expanded` no include is followed, and they are
  literals.
- From C++20 the header of an `import` that starts a line is one token also when a macro gives it
  (`import HEADER;`, `HEADER` a `"name"` or a `<name`), in part or whole. The macros of an imported
  header are not imported.
- For a Windows target Microsoft's `#@x` in a macro's body makes a character of its argument, which
  must be one character, as in clang.
- A carriage return without a line feed after it ends a line, as in clang.
- Not read: `#embed` (a problem where it is met), a forced include (a problem of the unit, see
  above), trigraphs (a problem of a file that holds one where the unit has them: as the last of
  `-trigraphs`, `-ftrigraphs` and `-fno-trigraphs` says, else C before C23 and C++ before C++17,
  without gcc's or Microsoft's dialect).

`--all` reads every C and C++ file git tracks (outside a repository or with no git to run, every
one below the working directory that no `.gitignore` names, which a line on stderr then says with
the reason, `not in a git repository` or `cannot start git`, as `--resolved` and `forge similar
--source` say it) and prints only what that came to: `files`, `lines`, `tokens`
and `seconds` with the time spent listing, reading and scanning; with `--expanded` each file is preprocessed
as a unit of its own, and the summary adds `macros defined`, `macro expansions`, `includes resolved`
(how many were read in place and how many skipped by a guard or `#pragma once`), `tokens from
included files`, `includes unresolved`, `conditions`, `undefined macros in conditions`, `compiler
queries`, `compiler queries without an answer` and `headers taken as present` (those with names
show their `--top N`, default 10, most frequent), `defined from a macro's expansion`, `truncated`,
`problems` (a call with the wrong number of arguments, a condition that cannot be evaluated, an
`#error` reached: the first `--top` are named on stderr), and the time spent expanding. One file
with `--expanded` says seven of the counts in one line on stderr: tokens, macro expansions, includes
read and not found, undefined macros in conditions, headers taken as present and compiler queries
without an answer.

`--reference` checks the preprocessor against a compiler's, offline: the pinned clang (LLVM 23.1.1)
preprocesses the file's unit (`clang -E -dD` with the arguments of its `compile_commands.json` entry,
once for each entry the file has, `--all` for every entry; without a database plain
`clang++ -std=gnu++23 -E`, `clang -std=gnu23 -E` for a `.c`). The lines its output has for the files of the repository are then read back
by clang itself (`-fsyntax-only -Xclang -dump-tokens`, as text that is preprocessed already), so
each token's bounds and kind are those of clang's lexer and not of forge's. Forge's scanner reads
the output only to find its lines: a line marker, a `#define`, an `#undef` and a `#pragma` are told
from the program's text by their tokens, so one inside a raw string is text, and a `#` of the
program that is first on its line stays a token. Those tokens are set against forge's expanded
tokens in the same files, a joined string piece by piece, by a longest common subsequence. A token
is equal by its spelling and by its class: name, keyword, number, character, string, punctuator,
header or other (`true`, `false` and `nullptr` are keywords to clang; a raw string's line end is one
whether or not a carriage return stands before it). A unit gets one row, `<file>: equal, <n> tokens`
or `<file>: <n> differences in <n> tokens: <n> system macro, <n> condition, <n> other` with the
first `--top N` (default 10) differences under it: the line (after the file when that is not the
unit's own), the cause, forge's tokens and clang's (16 of each at most; tokens spelled alike are
shown with what each side calls them, `NULL (literal)` against `NULL (identifier)`). A file with
several entries has `(entry <k>)` after its name. The causes:

- `system macro N`: forge has the word N where clang has what it expands to, and before the place
  of the difference clang's output has a `#define` of N in a file outside the repository or among
  clang's own, with no `#undef` of N after it. Expected where forge did not find that file: in a
  directory the command leaves to the compiler, which forge does not search. When a
  parenthesis follows N, every difference up to the one that closes it is N's: clang has the call's
  arguments inside the macro's body (reasoned from the call's extent; clang's output does not say
  which tokens a call made).
- `condition on N`: the difference is inside a conditional that asked forge for N, which no file
  forge read defines, or at a macro whose `#define` stands inside one, in any file of the unit (the
  innermost such conditional names it); and clang's output has N defined where that conditional
  stands. Expected for a system header's macro.
- `header name`: one string of forge's against one of clang's, in a header clang read through a
  directory forge chose for it (below) or found beside such a header, where forge's is that
  header's path from the repository's top, with either separator: `__FILE__`, which clang spells
  through the directory it was given. No command names such a header, so neither spelling is a
  compiler's. Counted in a unit's row and in the sums only when there is one.
- `other`: none of these, so forge's to explain.

clang is helped in two ways, and a unit whose clang used either is never `equal`: its row is
`<file>: the same <n> tokens, compared with <k> headers stubbed and <m> found by forge's search`,
and a row of differences ends with the same words. A header forge did not find is an empty file in
a directory made for that unit alone, searched after every directory of clang's own: clang reads
the stub only for a header it has nowhere (a library that is not installed), and no other unit's
`__has_include` sees it. A stub clang did not read helped all the same when the unit's
`__has_include` asked for its header in quotes, which forge answered 0 and the stub 1. A header
forge found only as the one file ending with its name is given to
clang by its directory, also searched last, unless the unit's command names that directory itself.
Searched last, it loses to a system header of the same name: Ipopt's `IpTypes.h` is also a header
of the Windows SDK, which clang then reads where forge reads the repository's, and the differences
that follow are `other` (verified: clang's line markers name the SDK's file).
A unit clang names an error in (it exits with anything but 0) is not compared and is named on
stderr. More than one unit ends with the sums: units equal, the same with help, different and not
compared, and the differences of each cause with their `--top N` most frequent macros.

Not compared: white space and line starts, which clang's output has its own of, and where a token
came from. The report is by unit, not by function body: it covers every token of the unit's
repository files.

Exit 0 when the files were read; 1 with `--expanded` when a unit has a problem or reached a limit
(`--all` then ends stderr with `N files read in part, M problems`: its counts are of less than
the repository); 2 for an argument, a file that cannot be read or a repository that cannot be
listed (one named line on stderr). With `--reference` 0 when every unit is equal, 1 for a
difference or a unit compared with help, 2 when one could not be compared; a unit forge read in
part or names a problem in is never equal, and with the same tokens as clang's it is `not equal,
the same N tokens of a unit ...`. Test selector: `bash toolkit/build.sh --source`.

Measured (i5-1035G4, Windows 11, warm cache, one thread, 2026-12-14, the summary's own clock, the
fastest of eight runs, alternating): this repository (147 files, 145,297 lines, 1,189,978 tokens as
written) `--all` 0.202 s (listing the files with git 0.081, reading 0.037, scanning 0.076) and
`--all --expanded` 0.272 s (listing 0.084, reading 0.038, scanning 0.079, expanding 0.072) for 2,855,818
tokens, 1,614,407 of them from the 177 includes read in place (6 more skipped by `#pragma once`):
expanding is the walk over every unit's own tokens and its headers' with that unit's macros, so
its time follows the tokens of the headers a unit reads, not the size of the unit's file.
`--reference --all` here (80 units, 441 s on 2026-12-13, two runs of clang a unit): 0 equal, 80
different by 1,925 differences, every one a `system macro` (`SIZE_MAX` 172, `stderr` 111,
`UINT64_MAX` 96 the first), none a `condition` or `other`; no unit is equal because `forge.h`, which
every unit reads, uses system macros itself.

## forge tokens --resolved

What each token of C or C++ is, read without a compiler from the preprocessed tokens of `forge
tokens --expanded`: the declarations of the repository and each function body as statements and
expressions, a tree for each function; (to come) every name resolved and typed. `parse.cpp` holds
it and reads each unit through `SourceSession` and `SourceUnit` (`forge.h`); `forge tokens` hands it
the options.

```
forge tokens <file>[:<first>-<last>] --resolved   each token of the file with what it is
forge tokens <file>[:<first>-<last>] --facts      the facts a compiler also knows, one a row
forge tokens --all --resolved [--top N]           the summary of the repository
forge tokens --all --facts                        every unit's facts, `== <file>` before each, then
                                                  the merged rows after `== merged`
forge tokens --all --resolved --files             every unit's `--resolved` rows
```

Each C and C++ file of the repository is read as a unit (its own, then the headers it includes in
place, with the macros of that place); the tokens of an inactive `#if` branch and pragmas are left
out. Each unit is read as it reads alone ("Each unit read alone"). Pass 1 reads every declaration at namespace and class scope, with function
bodies, initializers and default arguments passed by their brackets: namespaces (nested, inline, anonymous, `a::b`,
aliases), classes, structs and unions with their bases (access and `virtual` kept), members of
every kind, enums (scoped or not, underlying type) and enumerators, typedefs, `using` aliases and
alias templates, templates with type, non-type and template parameters, packs and defaults,
specializations, functions with their full declarators (pointers, references, arrays, function and
member pointers, trailing return types, qualifiers, `noexcept`, attributes, `requires`), variables,
using-declarations and directives, linkage specifications, structured bindings, and in C the tags in
their own name space, K&R definitions and `typedef struct`. A declaration's name is looked up as the
language says (template parameters, the class and its bases, the namespaces out to the global one
with the `using namespace` read so far in the unit), and only among the declarations the unit has
read before that place: what another unit declares is not seen. A constructor or deduction guide is
not found by lookup; the class's name names the class.

Where the index does not have a name, a token is not guessed. The two readings that decide a
declaration are kept apart: `<` after a name the index does not have opens template arguments only
when no `,` stands before its `>`; the parentheses after a declarator's name are a function's
parameters when a type or nothing stands first (`f(int)`, `f()`, `g(std::string_view s)`, `h(FILE*)`)
and an initializer when a value does (`x(4)`, `s("a")`). They are parameters too where no variable
can stand: when anything but `,` or `;` follows them (a body, `noexcept`, `= delete`; a variable's
parenthesized initializer ends its declarator), and when the declared type is `void`, which no
variable has (`void f(Foo* x);`; `void q(n);` with `n` a variable is then not read). A declaration
whose parentheses could still be either (`T x(y);`, `bool f(FILE* stream);` with `FILE` unknown) is
not read. A function defined after a qualifier the index does not have (`int A::f() {...}`,
`A::A() : m(0) {...}` where the class's header was not found) is read with its body, declared as
`?::f` in the scope it stands in and entered nowhere, so no lookup finds it; without a body after
its declarator (`int A::x = 3;`, `int A::y{3};`, a declaration, `= default`) such a declaration is
not read. A using-declaration of a name the index does not have (`using std::unique_ptr;` where the
standard library was not read) says nothing of what the name is: after it the name reads as one the
index does not have. A template parameter
with a constraint the index does not have (`std::integral T`) may be a type or a value, and the
place it is used in decides. A declaration that cannot be read is named with its place and the
construct, counted, and passed to its `;` or past its braces; the declarations of it read before the
fault stay. A call of a macro the repository does not define, a name and its parentheses with a new
line after them that cannot go on with the declaration, is passed alone.

Function bodies are read in the same reading of the unit, so that what a body sees is what the
unit has declared before it, and a member function's body (and a default member initializer) is
read when its outermost class is complete, so that a member declared after it is found. A body is a
tree of statements (compound, declaration, expression, `if` with an initializer, `constexpr` and
`consteval`, `switch`, `case`, `default`, `for` and range-for with an initializer, `while`, `do`,
`return`, `break`, `continue`, `goto` and labels, `try` and `catch`, `co_return`, `static_assert`,
`using` in a block, local classes and enums, `asm`) and expressions with the language's precedence
and associativity (every unary and binary operator, `.*` and `->*`, conditional, assignment and
compound assignment, comma, calls, subscripts with several arguments, member access, `++` and `--`,
C-style, functional and named casts, `sizeof` (also of a pack), `alignof`, `typeid`, `noexcept`, `new`
and `delete` in all forms, `throw`, `co_await`, `co_yield`, lambdas with captures, template
parameters and specifiers, braced and designated initializers, fold expressions, requires-expressions,
GNU statement expressions, `_Generic`). Constructor initializer lists, variable initializers,
default arguments, enumerator values, bit-field widths, array bounds, `requires` clauses and concept
definitions are read as expressions too. A local is in scope from its declaration to the end of its
block, a condition's and a `for`'s to the end of the statement. A using-declaration, alias, class or
enum declared in a body (a lambda's too) is the function's, a local found the same way, a type's
name included; read as one of the class or namespace around it, as before, MSVC's `queue::swap() {
using _STD swap; ... }` made `std::swap` a member of `queue`, and `q.swap(r)` found both.

What decides between two readings is the index and the locals in scope, never a guess. A statement
is a declaration when it can only be one and an expression when it can only be one; when a name the
index does not have leaves both open (`T * x;`, `T(y);`), its tokens are marked ambiguous and
nothing is declared. `(x) - y` with x unknown is a cast or a difference: marked ambiguous. `f<a>(b)`
with f unknown: read as template arguments and marked ambiguous, unless only one reading can stand
(a type in the brackets, nothing after the `>` that template arguments have before). The
parentheses after a local's name are an initializer when what is in them cannot be a parameter list
(`.`, `->`, a literal, an operator, a name the body has as a value alone as an argument). A
statement the parser cannot read is named on stderr and its tokens kept flat, marked fallback; the
next statement is read.

A standard name is what the declarations of the headers read say it is: forge tokens follows every
`#include` the search finds, the compiler's and the platform's headers too (a unit without a
compile command also searches the installed headers, see `--expanded`), and lookup finds
`std::vector` there as it finds the repository's names.

A token stands where clang's expansion location puts it: a token written in a file, also as a
macro's argument, where it is written; a token of a macro's own text, and one `##`, `#` or the
preprocessor made, at the call written in the file's text it came from, the outermost (in
`WRAP(MAKE)` the tokens of MAKE's body stand at `WRAP`; the case `macroInsideMacroArgument` holds
clang's answer).

The two outputs have one source and two readers: `--resolved` is for a person and for the matchers
that come after the parser, every token with what it is; `--facts` is the part of it a compiler
also knows, in the rows the clang fixtures are written in, for the tests.

Every row of `--facts` and `--resolved` is fields a tab apart, then a newline. A field holds
spaces as they come (a path `my dir/a.cpp`, a name `(anonymous namespace)::f`, a type `const char*
const`), and within a field nothing else changes. No name, type or spelling holds a tab (a
spelling's tab and newline are written `\t` and `\n`); a path holding one is not handled. A place
is `<line>:<column>`. The rows:

| Row | Fields |
|---|---|
| `--facts` declaration | place, `decl`, kind, name |
| `--facts` type | place, `type`, type |
| `--facts` reference | place, `ref`, target |
| `--facts` operator | place, `op`, role |
| `--facts` span | place, `span`, kind, the place of its last token |
| `--facts` call | place, `call`, kind, callee, caller, macro (`-` for none) |
| `--all --facts`, before each unit's rows | `==`, the unit's path |
| `--all --facts`, after the last unit's rows | `==`, `merged` |
| `--all --facts` merged entity | `entity`, key, then the place of each definition, `<path>:<line>:<column>` |
| `--all --facts` merged odr | `odr`, key, place, place |
| `--all --facts` merged link | `link`, the call's place, key, the definition's place |
| `--resolved` | place, spelling, then `decl`, kind, name and type (`-` for a declaration that has none: a type, a namespace alias), or the role, or `inactive`, or `-`; then `ambiguous` or `fallback` when the token is: the only field a row leaves out is its last |

`--facts` rows are sorted by place. What each field holds:

- `decl`, kind, name: a declaration's name. kind: `namespace`, `namespaceAlias`, `class`,
  `struct`, `union`, `enum`, `enumerator`, `typedef`, `alias`, `function`, `method`, `constructor`,
  `destructor`, `conversion`, `field`, `variable`, `parameter`, `templateParameter`, `concept`,
  `using`, `deductionGuide`. name: qualified from the global namespace (`a::b::S::f`,
  `(anonymous namespace)::U`, an operator `S::operator->`, a conversion `S::operator bool`, `?::f`
  for a function defined after a qualifier the index does not have); a parameter's or template
  parameter's alone.
- `type`, type: the type of the variable, field or parameter declared there, canonical (typedefs
  and aliases looked through) and C-style: the scalar classes `i8` to `i64`, `u8` to `u64`, `long`
  and `ulong` (their width is the platform's), `i128`, `u128`, `f16`, `f32`, `f64`, `longdouble`,
  `bool`, `char`, `wchar`, `char8_t`, `char16_t`, `char32_t`, `void`, `nullptr_t`; a class or enum
  by its qualified name with template arguments; `$D.I` for a template's type parameter (depth,
  index); `?` for what the index does not have. `const char* const*`, `i32(*)(f64,char)`, `i32
  S::*`, `i32(&)[4]`, `void(S::*)(i32) const`. In C, `f()` declares no parameters
  before C23 (`i32()`) and none at all from C23 on (`i32(void)`), by the unit's standard.
- `ref`, target: what a name that declares nothing names: where the entity lookup finds is first
  declared in the unit (clang's canonical declaration, per translation unit, not over the run),
  `<line>:<column>`, or `<file>:<line>:<column>` in a file other than the unit's. Every
  name is looked up as clang looks it up: in expressions and types, each part of a qualified name, a
  member after `.` or `->` in the class of what the object's tokens refer to (through a class's one
  `operator->`), the class after `~`, a designator's member, a capture, a label, and an unqualified
  call's name with argument-dependent lookup on its arguments' types (a friend declared only in a
  class found through that class). `implicit`: a special member the class does not declare
  (`a.operator=(b)`). `overloads:<qualified name>`, and ambiguous: lookup finds several functions,
  an overload set forge does not choose among, named by the first it finds, which is in the first
  scope it searches that has one (`overloads:touch` for `touch(item)` where ordinary lookup finds
  `touch` and argument-dependent lookup `lib::touch`). `?`: lookup finds nothing in the index, or
  a member of a class it cannot give (one whose type the
  tables do not have, a base they do not have, a template-id that a partial specialization could
  match, since choosing one takes deduction). A template-id matching an explicit specialization's
  arguments exactly names that specialization's member.
- `op`, role: an operator of an expression and what it does there: `mul`, `div`, `rem`, `add`,
  `sub`, `shl`, `shr`, `lt`, `gt`, `le`, `ge`, `cmp`, `eq`, `ne`, `bitand`, `bitxor`, `bitor`, `and`,
  `or`, `comma`, `assign` and the compound ones (`addAssign`, ...), `memberPointer`, `arrowPointer`,
  `deref`, `addrof`, `plus`, `minus`, `not`, `compl`, `preinc`, `predec`, `postinc`, `postdec`,
  `conditional` (both `?` and `:`). An operator in an ambiguous or fallback statement has none.
- `span`, kind, last place: the shape of the tree, a row for each node clang's syntax tree has
  one for, at its first token with the place of its last: each statement (`compound`, `declaration`,
  `if`, `for`, `range-for`, `while`, `do`, `switch`, `case`, `default`, `return`, `break`,
  `continue`, `goto`, `label`, `try`, `catch`, `null`) and each operator by its role, `conditional`,
  `call`, `subscript`, `member`, `arrow`, `cast`, `functionalCast`, `namedCast`, `sizeof`, `alignof`,
  `typeid`, `noexcept`, `new`, `delete`, `throw`, `lambda`, `parenthesised`. A statement ends where
  clang's range ends it: before its `;`, but for a declaration's and a null statement's; one that
  holds another (a label, `case`, `if`, a loop) where that one ends. Spans at one place are written
  outermost first. `a - b - c` is `3:13 span sub 3:21` then `3:13 span sub 3:17` (tabs between the fields): which operands each
  operator has, which the role rows alone do not say.
- `call`, kind, callee, caller, macro: a call of a function, at the callee's name (`f` of
  `ns::f(x)`, `o.f(x)`, `p->f(x)`, `fp(x)`), or at the callee expression's first token when that is
  no name (`(*fp)(x)`, `get()(x)`, `table[i](x)`). kind: `direct` for a function named (qualified
  or not, found by argument-dependent lookup, a static member), `member` for a non-static member
  function through an object, `.`, `->` or `this` (a virtual one by its static target; `p->B::f()`
  by `B`'s `f`, the qualifier looked up in the object's class first), `pointer`
  for anything else (a variable, parameter or field of function pointer type, `*fp`, a call's
  result, a subscript). callee: as a `ref` row names the name the call goes through (for `pointer`
  the variable, parameter or field, where clang's `getCalleeDecl` looks: through `*`, `&` and to
  the right of `.*` and `->*`), `?` when there is none. caller: the decl row's name of the function
  whose body holds the call, a lambda's call operator as `lambda@<line>:<column>::operator()` (its
  closure's type row and the operator's name), `-` outside any body (a namespace-scope
  initializer). macro: the outermost macro the callee's name came from, `-` when it came from no
  macro's text, so that every call row has the same fields (`LOG(x)` in a function `use`, with
  `#define LOG(x) logLine(x)` and `logLine` declared at 1:6, is `call direct 1:6 use LOG` at the
  `LOG`, tabs between the fields). Overloaded
  operators, a call of an object of class type (its `operator()`), constructors, destructors and
  conversions have no call row, as clang's syntax tree has no call expression of its own for them.

A `--resolved` row's fields after the spelling say what the token is: `decl`, kind, name and type
for the token that names a declaration, the token's role for one the parser gave a role (an
operator's, or `call`, `subscript`, `member`, `arrow`, `cast`,
`functionalCast`, `grouping`, `templateOpen`, `templateClose`, `lambdaIntroducer`,
`structuredBinding`, `rangeForColon`, `labelColon`, `constructorInitializer`, `initializer`,
`destructor`, `arrayDeclarator`), `inactive` for one of an inactive branch, `-` for any other; then
`ambiguous` or `fallback` when the token is.

The summary counts units, tokens (and those of inactive branches), the declarations of the index by
kind and how many times units read them (a header once for each unit that includes it, one record
for each place), the unread declarations by construct with the first `--top` places, the functions
(and lambdas), statements and tree nodes read, the statements left ambiguous by kind, the statements
and expressions not read by construct with places, the headers that read differently in two units
(their tokens, with the macros of each, differ), the names taken as macros of headers forge does not
read (a name where the grammar has no place for one: `class EXPORT C : B`, `EXPORT void f()`), the
deepest nesting and the most parse work per token of any unit, the seconds of preprocessing and of
parsing, and the most memory one unit's index and trees took.

The summary also accounts for the calls of the units' own files, the ones the call rows of `--all
--facts` give (a header is counted as a unit of its own, not again in each unit that includes it),
and `--all --facts` prints the same three lines on stderr (`forge tokens <file> --facts` does not):

```
calls 9 in the units' own files: resolved 3, pointer 1 (awaiting pointer flow), unresolved 5 (unknownName 1, overloadSet 1, memberOfUnknownClass 1, deducedType 1, dependent 1, multipleDefinitions 0)
unreadStatement 1, ambiguousStatement 1; not counted yet: castPointer and emptyPointerSet (need pointer flow), calls in default and template arguments (not read)
merge: keys 5, entities 2, definitions without a key 0, links across units 0, within the unit 0, to no repository definition 3, to a definition without a key 0, unlinkable 0, odr 0
```

Each call the parser reads is in one count, so they sum to the calls; it does not read default
arguments (`int f(int v = g())`, `template <int N = g()>`) or expressions as template arguments
(`A<g()>`), and the second line names their calls as not counted. `resolved`: one function, with or without a
body in the repository (a library function is a leaf, not a defect), or a special member the
language declares (`implicit`). `pointer`: a `pointer` call row, whose targets pointer flow is to
give. Unresolved, by the first rule that holds: `deducedType` for a call through a variable whose
type is `auto` or the like, which the parser does not type yet (a lambda's closure, perhaps, and no
pointer); `dependent` for one through a variable or parameter whose type depends on a template
parameter; `overloadSet` for `overloads:`; then, for a name lookup did not find, `dependent` when a
token of an unqualified call (callee or arguments: argument-dependent lookup waits for the
arguments' types) or of a member access (object or qualifier) names a template parameter or a
value whose type depends on one; for a member, when the object's class is known, `dependent` if a
base of it depends on a template parameter, `memberOfUnknownClass` if it was only declared in the
unit or a base is one the index does not have, `unknownName` if it and its bases are all known;
when the class is not known, `deducedType` for an object whose type is `auto` or the like (through
a pointer after `->`), `memberOfUnknownClass` for any other; `unknownName` for any other name not
found. `unreadStatement` counts the statements and expressions not read (fallback) in the units'
own files, and `ambiguousStatement` the statements there left ambiguous between a declaration and
an expression (`helper(t);` with `helper` a name the index does not have: a call if an expression,
a variable `t` of type `helper` if a declaration, so no call row): sites, not calls, each of which
may hide calls. `multipleDefinitions`: a call `resolved` to a function that is not inline, a
template or a member of one, which the units' own files define more than once under its key (two
programs' `main`, or a function each build configuration defines in its own file); it is taken
from `resolved`. The kinds the parser does not give yet are named as not counted, never as 0.

The merge line matches the calls to the definitions across the run's units, by key, the identity
`parse.md` "Identity across runs" gives a function: its qualified name, a template's parameters
(`<$0.0>`), its parameters' types with their top-level `const` and `volatile` left out and an array
or a function as a pointer, and the function's own `const`, `volatile`, `&` or `&&`
(`geo::Circle::area() const`); a C function's or an `extern "C"` one's name alone; with `@` and the
repository-relative path of its file for internal linkage (`static` at namespace scope, an unnamed
namespace). A header's `static` or `static inline` function is each including unit's own, but all are
the header's one text, so a call of it links to that definition, read in the header's own unit (`one@h.h`
from `a.c` to `h.h`), and the copies are no odr, not being one entity. `keys`: the keys of the definitions and calls; `entities`: the keys a unit's own file
defines (a header's functions from its own unit, once); `definitions without a key`: the
definitions of the units' own files whose function has no key (as for `unlinkable` below: a header
that is not self-contained, read alone, gives `?` for its includer's types); then each call of the units' own files
resolved to one function, in one of: `links across units` (defined in another unit's own file),
`within the unit` (in the calling file), `to no repository definition` (a library's function, or one
declared and never defined), `to a definition without a key` (none either, but a definition without a
key has the function's qualified name, so the call may be its: `size(const Thing&)` from `a.cpp`, to
the `size` of a header that reads alone as `size(const ?&)`), `multipleDefinitions` as above, and `unlinkable`, a call whose function
has no key: a part of it is unknown (`?`, `?::`), it is a lambda's or a local class's, an explicit
specialization or instantiation, a member of a class's explicit or partial specialization, or a
template the unit specializes explicitly, whose call may be the specialization's (the parser does
not choose among them); or whose key two places of one file define, overloads that differ only in
what the key leaves out (a template's constraints), which are then no entity. `odr`: the inline or
template keys defined more than once whose bodies' tokens differ. The merge is the repository's, not a
program's: the index does not know which units are linked into one program, so two programs' own
functions of one key count as odr or `multipleDefinitions` though no program holds both: Forge's
`Handle` and the `similar` fixtures' copies of it (odr), and `scoreText`, defined in `seek.cpp` and
in the `similar` fixture `scoreText.cpp` with another return type (its 3 calls
`multipleDefinitions`). The summary's seconds give the merge's apart.

`--all --facts` ends with the merge's rows, after the row `==`, `merged`: by key in byte order, then
by place (path in byte order, then line and column), so they are the same in any order of the units.
They are written from the buffer that held each unit's rows, after the last unit, a part of half its
capacity at a time (at least 32 KiB), so they take no memory of their own however many there are.
With tabs between the fields:

```
entity  twice(i32)  b.cpp:2:5
link    a.cpp:2:20  twice(i32)  b.cpp:2:5
entity  f()  a.cpp:1:12  b.cpp:1:12  c.cpp:1:12
odr     f()  a.cpp:1:12  c.cpp:1:12
```

`entity`, key, places: a key a unit's own file defines, with its definitions' places (several for
`multipleDefinitions`, or an inline function or template each unit defines). `odr`, key, two places:
its first definition and the first whose body differs from it. `link`, call place, key, definition
place: a call that links across units, to the key's first definition; a call within the unit has no
row. A key holds spaces (`pair(i32, long)`, `(anonymous namespace)::use()@my dir/a.cpp`), and so
does a path.

### Each unit read alone

`--all` reads each unit as `forge tokens <unit>` reads it alone: with an index and a parser emptied
for it, their memory kept for the next, so a run holds what its largest unit needs. The summary's
declarations are still the repository's, each counted once (`DeclarationRecords`): a record of 20
bytes for each place, kind, name and what the declaration belongs to, as many at one place as one
unit reads there, a namespace's members belonging to its first declaration of the run.

Removed 2026-12-19, with the numbers that removed them: one index kept for every unit, and with it
a header read in one state replayed in a later unit in the same state when its lookups saw the same
declarations there (the default then; an option read every header into the one index instead). Both grew
with the units (folly passed 80 GB), and both made a unit's rows depend on the units read before
it: fmt's `src/os.cc` read after `src/fmt.cc`, which includes it, found nothing for a class local
to a lambda. `--all --facts` differed from each unit read alone in 2 units of fmt (196 rows; also
`test/gtest/gmock-gtest-all.cc`) and 2 of re2 (12 rows; `re2/dfa.cc`, `re2/nfa.cc`). A stored
reading pointed into the index it was made in, so none could outlive emptying it; most were never
replayed (Ipopt 2,542 of 3,044, fmt 3,867 of 4,394), and each held a copy of every reading nested
in it (Ipopt 25.1 million declaration records against 0.94 million made in their own files).
Replaying saved parse time: folly 63.3 s against 101.8 s reading every header (2026-12-14), at
14.42 GB against 8.54. Peak commit of the job in MiB, `--all --resolved` then `--all --facts`, one
run each (2026-12-19):

| tree (units) | replaying | one index, every header read | each unit alone |
| --- | --- | --- | --- |
| this repository (109) | 175 / 199 | 180 / 201 | 127 / 149 |
| fmt (72) | 2,821 / 2,839 | 1,463 / 1,484 | 482 / 484 |
| re2 (78) | 1,429 / 1,432 | 920 / 924 | 186 / 186 |
| Ipopt (410) | 4,514 / 4,531 | 5,298 / 5,315 | 245 / 261 |

`FunctionReader` (forge.h), what a matcher's workers read units with, reads units the same way.
Kept, a worker holds what its largest unit needed: against an index and a parser made anew for each
unit, the peak working set of `forge similar --source --all --jobs 8` rose by 12% at most on 20
trees (Panda3DS 4,043 MB against 3,604; ROSPlan 1,558 against 1,401; one run each, 2026-12-18), and
parsing allocates nearly nothing (forge.h). A reader for each worker that replayed headers as
`--all` then did gave each unit the same functions, roles, blocks and statements, less parse time
and much more memory: `forge similar --source --all --jobs 8` through a matcher build, 7
interleaved rounds (2026-12-16), parse seconds fastest / median and peak MB, a reader for each unit
against one for each worker: JarkViewer 4.76 / 4.88, 1,128 against 2.89 / 2.94, 3,241; ros2_medkit
2.91 / 2.95, 543 against 1.30 / 2.45, 1,347; RocksDB 14.91 / 21.47, 2,482 against 31.83 / 53.67,
15,549.

A configuration reads one arm of each conditional, and a copy can stand in an arm it does not take
(folly's `ChecksumDetail.cpp` holds its functions under `#if FOLLY_SSE_PREREQ(4, 2)` and the
`#else`: 0 functions read, 27 with the passes). So `FunctionReader` reads a unit again for each arm
number k from 0, with `SourceSession::preprocess(path, unit, k)`: every conditional of the unit's
own file takes arm k (`#if` is 0, each `#elif` or `#else` one more), or its last when it has fewer,
whatever its condition says; the files it includes keep the arms their macros give. A header's own
arms are read when it is the unit, as the listing holds the repository's headers. Forcing every
file of the repository instead read folly's headers again in nearly every unit: 2,198 of 2,408
units gave functions from a pass, 1.98 M in all, and parse took 974.9 s against 210.2 without passes
(`forge similar --source --all --jobs 8`, one run each, 2026-12-17). Arm k of a one-armed
conditional such as an include guard is its only arm, which the configuration takes too. Of the arm
numbers up to the most arms a conditional of the unit's file has, a pass reads only those that are
the first to open an arm the configuration does not take and that holds code itself (a token outside
a directive, an `#include` or a `#define`, outside the conditionals nested in it). An arm is open
in pass k when it and every arm around it are each k or their conditional's last arm no greater
than k. Counting only an arm with a `{` or an `#include` in it left functions out on 5 of 20 trees
(2026-12-18): a body a macro writes, a function whose `{` follows the arm, and one a `#define` in
another conditional's arm completes. With the rule above, `forge similar --source --all` gave the
output of every pass on those 20 trees. A pass gives a function only when an
arm around it, its own or one it stands in, was not taken by the configuration (matched by file and
where the arm's `#` is), and only the first pass that has it. A unit is read once when no arm of
its own file that its configuration does not take holds a `{` or an `#include`; a function made only
by a macro called in such an arm is missed. `FORGE_CONFIGURED_ARMS` set reads only the
configuration's arms. What `forge tokens` gives, `--resolved` and `--facts` with it, reads the
configuration's arms only.

Every reading passes over, unread, the body of a function defined in a file outside the repository's
top, other than the unit's own file: such a body gives no function a matcher compares and no note a
row of the repository's shows, and once every header the include search finds is read most bodies
are the system headers' (RocksDB, `forge similar --source --all --jobs 8`, 2026-12-17: reading
bodies took 56.6 of 284.2 s of parse CPU). A body that decides its function's type is read: a
return type with `auto` or `decltype(auto)` in it, `auto*` and `const auto&` too (`decltype` of an
expression decides nothing). A body a macro writes is in the file of the macro's call.
`FORGE_ALL_BODIES` set reads every body, for comparison.

No input hangs the parser or exhausts its stack. A construct nested deeper than 256 levels
(statements, expressions, declarators, template arguments, classes, braced lists) is read as flat
tokens and named: the deepest this repository, Ipopt and folly go is 47, and 1,000 nested
parentheses still read where 3,000 overflowed the stack (clang's default bracket depth is 256 too).
A unit whose reading takes more work than 64 per token and 2^20 more (scopes searched by lookup,
tokens read again after a rewind or scanned ahead for a bracket's end, items passed to add one to
the end of a list, entries of the index a lookup walks, declarations at one place that declaring
passes) is cut short and named as truncated, exit 1: the most any unit of the three took is 7.933
per token (folly, 2,408 units, 303 million tokens), 2.364 here, 2.531 in Ipopt. A list (a
braced list, a call's arguments, a block's statements, constructor initializers) is built in time
proportional to its length: built by walking it for each item, a generated table of 219,000 values
(Panda3DS `country_list.hpp`, 1.3 MB) took 33.0 s, and now 0.23 s, of which 0.17 s is reading its
tokens. Exit 0 when the files were read, 1 when a unit reached a limit of
the preprocessor, 2 for an argument or a file that cannot be read.

Test selector: `bash toolkit/build.sh --parse`.

Measured (AMD Ryzen AI Max+ PRO 395, Windows 11, warm cache, 2026-12-13, the fastest of three
runs, the machine shared with other work): this repository (149 units, 2,854,107 tokens read after
preprocessing, 78,651 more in inactive branches) `--all --resolved` 1.59 s for the process, 1.110 s
by the summary's clock: preprocessing 0.627, parsing 0.483; peak working set 170 MB, the index and
the trees 90 MiB. `toolkit/source.cpp --facts` 0.47 s. 44,095 declarations (read 277,082 times),
21,672 of them locals; 9,132 functions (1,746 of them lambdas), 111,308 statements, 922,239 tree
nodes. Ambiguous: 2,731 statements (declaration or expression), 27 casts, 654 `<` (the standard
library's names are not in the index yet: `std::vector<int> v;` is one). Not read: 14 statements (13
in the token-pasting macros of `cacheRuntime.c`), and 74 declarations: 54 parentheses that could be
parameters or an initializer (a type the index does not have, `FILE* stream`), 13 a name after the
declarator, 4 a name in a declarator and 2 aliases (Windows' `WINAPI`, `CALLBACK`, `NTAPI`, macros of
headers forge does not read), 1 a fixture written not to parse. Since parentheses where only a
function stands are parameters (later the same day, counted by `--all --resolved`): 19 declarations
not read, 1 of them parentheses that could be either; Ipopt 44 to 12; folly 11,925 to 11,370, its
functions 17,247 to 17,543 and its variables 9,125 to 9,040: of `--all --facts`' variable rows 98
went, each a type, a function or a constructor read as a variable before (`string
IPAddressV4::toJson() const {` declared a variable `string`), and 13 came (`vector<int> v;` after
`using std::vector;`). One header reads differently in two
units: `tests.h` read alone and read in `benchTests.cpp`.

`fixtures/parse/cases.txt` holds 64 cases, each with what the pinned clang knows of it (2,070 facts),
written by `fixtures/parse/cases.py` from libclang, clang's JSON syntax tree and its tokens, and
sharing no code with forge; `--facts` prints the same rows, and the tests compare the two as
strings. forge agrees with clang on every `decl`, `type`, `ref`, `op` and `span` row of the 64 cases but those
at 24 places the tests name: a type that comes from an initializer (`auto`, structured bindings, a
lambda's closure, a generic lambda's `auto` parameter, `int a[] = {...}`) or a class's size. A
`/*?*/` written before a token of a case marks a name forge must leave `?` where clang knows the
answer (a member of `Traits<int*>` where a partial specialization `Traits<T*>` could match), so
the fact is `ref ?` and not clang's; `/*overloads:<qualified name>*/` marks a call of an overload
set, so the fact is `ref overloads:<qualified name>` and its value `?`.

## forge keys

```
forge keys               every unit in compile_commands.json
forge keys <path>...     the units the database has for these paths
```

It checks the string arguments of annotated functions against a JSON Schema, so a misspelt
configuration key or option name fails the check and not the run. The codebase defines the macro
itself; forge supplies no header:

```c
#if defined(__clang__) && defined(FORGE_KEYS)
#define FORGE_KEY(source) __attribute__((annotate("forge.keys:" source)))
#else
#define FORGE_KEY(source)
#endif

void configSet(Config* config, FORGE_KEY("solver.json#/properties") const char* key, double value);
```

`source` is `<file>#<pointer>`: a JSON file, relative to the directory of the file holding the
declaration, and a JSON Pointer (RFC 6901) to a `properties` object (a key is a path of names joined
by `.`, each a member of the current `properties`, and may stop at a section) or to an array of strings
(a key is one of them, whole). Each unit is parsed with libclang with `FORGE_KEYS` defined, so every
other build sees an empty macro. A call is checked when its argument folds to string literals: a
literal, a `const` variable, either branch of a `?:`, a `std::string` or `std::string_view` built from
one. Anything else is reported as unchecked.

An API that creates an object by name and then sets its parameters by name through the returned handle
takes two more macros. Objects and their parameters share one `properties` map, told apart by their
schemas: a member whose schema (after local `$ref`s) has `properties` or a `type` of `"object"` is an
object, every other member is a parameter, and a `type` array holding `"object"` and another type is
reported as unchecked.

```c
#if defined(__clang__) && defined(FORGE_KEYS)
#define FORGE_OBJECT(source) __attribute__((annotate("forge.keys.object:" source)))
#define FORGE_PARAMETER_OF(n) __attribute__((annotate("forge.keys.parameterOf:" #n)))
#else
#define FORGE_OBJECT(source)
#define FORGE_PARAMETER_OF(n)
#endif

void* Create(FORGE_OBJECT("objects.json#/properties") const char* name);
void Set(void* object, FORGE_PARAMETER_OF(0) const char* name, double value);

void* s = Create("solver.gmres");
Set(s, "restart", 30);
```

The key of `Create` must be a path ending at an object (`"solver.gmres"`, not `"solver.tolerance"`), and
the call's return value is a handle to that object. The key of `Set` must name a parameter, one level
down, of the object that argument 0 is a handle to: after `Create("solver.gmres")`, `"restart"` passes,
and `"tolerance"` (solver's), `"gmres"` (an object) and `"basis.size"` (a path) are errors. A handle is
traced within one function: a call of the creating function, a local variable that is not static,
initialised from such a call and written nowhere in its function (no assignment, `++`, `--`, `&` or
binding to a non-const reference), or a `?:` of such handles. Any other handle (a parameter, a global, a
member, a written or address-taken variable, a key that is not constant or not valid) is reported as
unchecked with its reason. Not designed: checking the value against the parameter's schema, a handle
as a method's `this`, and handles across functions. An annotation that cannot work is an error at the
annotation: an index past the function's parameters, naming the annotated parameter itself or not a
number, an object rule on a function returning `void`, two object rules on one function, or a reference
that does not reach a `properties` object.

A method shared through a base class whose keys depend on the object it is called on takes a key set
per class, chosen at each call by the static class of the object:

```cpp
#if defined(__clang__) && defined(FORGE_KEYS)
#define FORGE_KEY_SET(source) __attribute__((annotate("forge.keys.class:" source)))
#define FORGE_CLASS_KEY __attribute__((annotate("forge.keys.classKey")))
#else
#define FORGE_KEY_SET(source)
#define FORGE_CLASS_KEY
#endif

struct Configurable {
    void set(FORGE_CLASS_KEY const char* key, double value);
};
struct FORGE_KEY_SET("solver.json#/properties") Solver : Configurable {};
struct FORGE_KEY_SET("precond.json#/properties") Precond : Configurable {};

solver.set("restart", 30);  // checked against solver.json#/properties
precond.set("restart", 30); // error: "restart" is not in precond.json#/properties
```

The class macro is not named `FORGE_KEYS`: forge defines that name for every parse, so a macro of that
name is a redefinition there, and in other builds its empty `#else` definition makes `defined(FORGE_KEYS)`
true for every header read after it. The rules:

- The object is the expression before `.` or `->` as written (its type before the conversion to the
  method's class; a pointer's pointee), an operator call's left operand, or, for a call through the
  implicit `this`, the innermost enclosing method's class (a lambda's too) or, in a member's
  initialiser, that class.
- The class's own `FORGE_KEY_SET` decides; else each path through its bases stops at the first annotated
  class it meets, and the sets found must be one (the same file and pointer reached twice is one set).
  Two or more are reported as unchecked, naming each and the class it came from: annotating the class
  itself chooses. A class with no set in its chain (a call through `Configurable&`), a base that cannot
  be resolved (a class template's dependent base) and a set whose annotation is in error are each
  reported as unchecked with that reason, never passed.
- The static class decides, not the dynamic one: a call through a base reference is unchecked even when
  the method is virtual. An override shares its base's rule, as for `FORGE_KEY`. An instantiation of a
  class template has its template's annotation and its own bases; inside the template, its written
  bases.
- A parameter carries one rule: `FORGE_CLASS_KEY` and `FORGE_KEY` on one parameter (or across its
  declarations and overrides) is the two-references error. A default key of a class-key parameter is
  unchecked at the declaration: there is no object there.
- Errors at the annotation: `FORGE_CLASS_KEY` on a parameter of a free function, a constructor or a
  static method (there is no object), `FORGE_KEY_SET` on a parameter, another forge annotation on a
  class, two different sets on one class, and the reference errors of `FORGE_KEY`. Each class
  annotation a parse reads puts its schema file in the unit's cache key, whether or not a call uses it.

- stdout: `<path>:<line>:<column>: error: "<key>" is not in <file>#<pointer>` for each key outside its
  set (`"<key>" is not an object in <file>#<pointer>` and `"<key>" is not a parameter of <object> in
  <file>#<pointer>` for the two object rules), `<path>:<line>:<column>: unchecked: <reason>` for each
  place forge could not check, and, when
  the key is written inside a macro, a second line `<path>:<line>:<column>: note: the key is written
  here` at its spelling (the first line is where the macro is used). Paths are relative to the
  repository root, with `/`. A finding in a header is printed once per run, not once per unit
  including it.
- stderr: a progress line per unit, each error as `<path>:<line>:<column>: error: <message>` (an
  unparsable unit, a bad schema reference, a parameter annotated with a type that is not a string), then
  `<U> units (<X> from the cache), <A> annotated parameters, <C> calls checked, <K> keys not in their set, <N> unchecked, <E> errors`.
  A is the distinct annotated parameters (a function and a parameter index) and C the distinct checked
  calls (a file, line and column) over the run, so a header read by several units counts once; K, N and
  E count what was printed, so a header's finding counts once. An unparsable
  unit is one error whatever the number of diagnostics printed for it. Arguments that make warnings
  errors (`/WX`, `-Werror`) are dropped before libclang parses: it adds flags clang-cl warns about, and
  `/WX` turned each of those into an error (every unit of this repository's own database, 2026-10-27).
  So are a unit's output, dependency-file and mode options, as forge opt drops them (clang-cl's bare
  `-MD` and `-MT` stay: they name the runtime library); an `@response` file is an error, so expand
  it in the database. forge headers, layout, odr, traits and traps give libclang the same arguments,
  without `-DFORGE_KEYS`.
- Every run checks every unit, every entry of a source the database lists more than once among them;
  each unit's result is kept in `build/keys/` and reused while its key holds (see
  [Result cache](#result-cache-for-keys-layout-odr-traits-headers-and-traps)), the key also covering
  every schema file the unit's annotations reached (a missing one included, so one that appears
  changes the key). A slot that cannot be written is an error. On this repository's 14 units: 39 s
  with no cache, 0.65 s with every unit cached (2026-10-27, the development machine).
- Exit 0 when no key is outside its set and there are no errors; 1 otherwise, which includes an
  argument, a path the database lacks, a missing libclang and a run in which no parameter carries
  `forge.keys` (the codebase's macro is not reaching forge). Unchecked places do not fail the run.
- Needs `git`, `compile_commands.json` at the top level of the working directory's repository or the
  file or build directory `--compile-commands <p>` names (the
  `"arguments"` form, as for `forge similar`), and the pinned LLVM's libclang in the toolchain cache,
  which `bash toolkit/fetchLlvm.sh` puts there.

## forge retro

```
forge retro [--project <path>] [--since <date>] [--until <date>] [--branch <name>] [--session <id>]
forge retro --source all|claude|copilot|vscode [--stdout] [--json]
forge retro --watch [--watch-once] [--live-path <path>]
forge retro --tools [--summary] [--no-commands] [--all-projects] [--top <n>]
forge retro --episodes [--summary] [--no-commands] [--all-projects] [--top <n>] [--evidence-match <substr>]... [--evidence-chars <n>]
forge retro --sessions [--since <date>] [--until <date>] [--branch <name>] [--session <id>] [--source <src>]
```

Correlates a repository's git history with AI session transcripts across **Claude Code**
(`~/.claude/projects/<encoded-cwd>/*.jsonl` plus `<session>/subagents/agent-*.jsonl`),
**Copilot CLI / VS Code Agent Host** (`~/.copilot/session-state/<uuid>/events.jsonl`), and
**VS Code Native Chat** (`workspaceStorage/<hash>/chatSessions/*.jsonl`).
`--claude-projects-dir <p>`, `--copilot-dir <p>` and `--vscode-storage-dir <p>` override those three
roots; `--threshold <k=v>` overrides a signal threshold (for example `hotspot_pct=0.5`) and repeats.

Each root may hold its layout at any depth, so a folder of copied trees (one per machine, or a
copied `~/.claude` beside a copied `~/.copilot`) reads as one store:

- Claude Code: every `*.jsonl` below the root, except under a `subagents` directory (those attach
  to their session), whose file name is a `sessionId` it records (all 23 transcripts on this
  machine, 2026-12-08); `history.jsonl` and subagent transcripts are not. Without `--all-projects`
  the file's directory must be the project's encoded path.
- Copilot: `session-state/<id>/events.jsonl` wherever a `session-state` directory sits.
- VS Code: every directory holding `workspace.json` and `chatSessions/`; nothing below it is walked.
- A session found more than once (same host and `sessionId`) is read once, from its largest copy:
  hosts only append to a transcript. On this machine's default roots no id repeats (2026-12-08).

- Reports **Highlights / Watch-outs / Stats**, Commits and Sessions tables, **Cost & Subagent
  breakdown** (input, cached input, and output tokens separated between the main agent and
  subagents, plus native Copilot `premiumRequests`, `copilotCredits`, and `nanoAiu`, and Claude
  Code's own USD total), **Skills & workflow cost** (both `SKILL.md` prompt character/token
  footprint and downstream active-span turns, tool calls, subagents, tokens, and credits), and
  **Subagents across the window** by type (`general-purpose`, `Explore`, `fork`,
  `execution_subagent`, `runSubagent`) with each subagent's nano-AIU.
- Sessions show **active** time (the sum over prompts of prompt to last agent event) beside
  **wall clock**; `long_session` uses active time. A Copilot session left open measured 62 s of
  work against 7361 min of wall clock because `session.shutdown` came five days later. For
  Copilot, only assistant output, tool completion and subagent completion count as work; for
  VS Code Chat, each request's response time.
- A value a host did not write is `not recorded`, never zero, and the reason is listed under
  `Not recorded:`. Copilot sessions with no `session.shutdown` or `session.usage_record` have
  unknown tokens (their nano-AIU checkpoints exist). `session-store.db` is not read: every
  session with usage rows there also had a `session.shutdown` with the same totals. A
  Claude Code transcript without a `cost-state` line has unknown USD. USD is the last
  `cost-state` `totalCostUSD` (the lines are cumulative and sometimes repeated); it is never
  computed from tokens. Sessions with unrecorded tokens are left out of the effort-vs-output
  ratio, and the signal says how many.
- A Copilot turn is one model call: a distinct `apiCallId` among `assistant.message` events,
  main agent and subagents. One call can write several messages (137 for one call that ran server
  tools; VS Code Agent Host sessions on this machine wrote 8806 messages for 5740 calls), and
  messages with no `apiCallId` come from the harness, not a model. A resumed Copilot session keeps
  writing to the same `events.jsonl` after its `session.shutdown`: tokens are that shutdown's
  cumulative totals plus every `session.usage_record` after it (main agent, or the subagent its
  `agentId` names), and premium requests and nano-AIU come from whichever of the shutdown and the
  last `session.usage_checkpoint` is later (both are cumulative).
- VS Code Chat logs are replayed as VS Code reads them: kind 0 is the whole document, 1 sets the
  value at path `k`, 2 truncates the array at `k` to length `i` (when present) and appends `v`, 3
  deletes; only the final state is read. A log with an entry VS Code could not apply is skipped.
- `--json` prints one compact JSON document, one trailing newline. Its `sessions` are the objects
  `--sessions` prints, one per line (keys below).
- Without `--stdout` or `--json`, writes the Markdown report to
  `~/.forge/retros/<project>/<stamp>_<unit>.md` (or `$FORGE_RETROS_DIR`) and prints that path
  to stdout.
- `--watch` monitors the three transcript directories in the background (`ReadDirectoryChangesW`
  on Windows) and atomically updates `~/.forge/retros/live.json` (or `--live-path <path>`) as
  turns, skills, and subagents land on disk.
- `--since` and `--until` take an ISO date or timestamp, or `<n>d` for n days before now.
- Exit 0 on success, 2 on argument or runtime error.

### Tool-call records (`--tools`)

`--tools` skips git and the report and prints one JSON line per tool call in the selected
sessions (the same `--project`, `--since`, `--until`, `--branch`, `--session`, `--source` and
directory overrides; `--all-projects` reads every project's sessions). A call with a timestamp
outside the window is dropped even when its session is inside it. Keys are flat and always present,
null when they do not apply, so the records feed `forge table` directly:

```
forge retro --tools --all-projects --since 30d | forge table --group-by tool --count
forge retro --tools --all-projects --since 30d | forge table --group-by host,head --count
forge retro --tools --all-projects --since 30d | forge table --group-by target --count
forge retro --tools --summary --all-projects --since 30d --top 20
```

| key | value |
|---|---|
| `host` | `claude`, `copilot` (Copilot CLI and VS Code Agent Host, both in `~/.copilot`), `vscode` (VS Code Chat) |
| `sessionId`, `timestamp` | the session, and the call's ISO time (VS Code: its request's time) |
| `project`, `projectPath` | the directory the host tied the session to (Claude `cwd`, Copilot git root or `cwd`, VS Code workspace folder) and its last component |
| `tool` | the host's tool name; VS Code uses the response part's `toolId` when the call has one |
| `isSubagent` | Claude `subagents/agent-*.jsonl`, Copilot events with an `agentId`, VS Code parts with a `subAgentInvocationId` |
| `isShell`, `command` | shell tools: Claude `Bash` and `PowerShell`, Copilot `powershell` (and `bash`), VS Code `run_in_terminal` (the part's `commandLine.original`) |
| `head`, `heads` | the program each pipeline segment starts, and the first of them |
| `target`, `targets` | resolved script/subcommand target per segment (e.g. `bash toolkit/build.sh` -> `build.sh`, `python -m pytest` -> `pytest`, `git status` -> `git status`), and the first of them |
| `patterns` | the search patterns of the call (below): a text-search tool's pattern argument, or the pattern of each `grep`, `egrep`, `fgrep`, `rg`, `forge grep`, `findstr`, `Select-String` and `sls` in the command; `[]` when the call searches but no pattern can be read; null when it searches nothing |
| `failStreak` | consecutive failing calls (`error` or non-zero `exitCode`) for the primary `target` within the session (`0` on pass/unknown, `null` when non-shell) |
| `exitCode` | Claude: the `Exit code N` an error result starts with (success states none); Copilot `shellExecution.exitCode`; VS Code `terminalCommandState.exitCode` |
| `error` | the host's own failure flag: Claude `is_error`, Copilot `!success` (true only when the tool itself failed: a command exiting non-zero keeps `success`), VS Code none |

**Records contain the command text and search patterns by default, which can include secrets**
(a pattern is as revealing as the command it came from: names, addresses, paths). `--no-commands`
writes both as null and keeps the heads and targets. Nothing is uploaded or sent anywhere. Invalid UTF-8 in
a transcript (raw bytes, unpaired `\ud800` escapes) is written as U+FFFD, so every line is valid
JSON.

Heads are a heuristic word split, not a shell parse, so counts are directional: a segment ends at
an unquoted `|`, `||`, `&&`, `;`, newline, or a `&` that is neither a redirection (`2>&1`, `&>`) nor
PowerShell's leading call operator; quotes, `\` (POSIX) or `` ` `` (PowerShell) escapes, `$( )`,
PowerShell `@( )` and `@{ }`, and POSIX backticks stay inside one word, so `grep "a|b"` is one
segment; POSIX here-document bodies, PowerShell here-strings and `#` comments are skipped. In each
segment leading `(`/`{`, `NAME=value`, words starting with `-` (PowerShell operators such as
`-not`), `sudo`/`env`/`nice` (with their options), `time`, `nohup`, `exec`, `command`, `builtin`
and the keywords `! if elif elseif then else do while until switch try catch finally` (also glued,
as in `if($x)`) are skipped; a segment that starts with a PowerShell `$`, `@` or `[` expression,
changes directory (`cd`, `pushd`, `popd`, `chdir`, `Set-Location`, `sl`), opens or closes a loop
(`for`, `foreach`, `done`, `fi`, `esac`, `case`) or is control flow or a definition (`exit`,
`return`, `break`, `continue`, `throw`, `function`, `export`) has no head. The head loses trailing
`)`/`}`, its directory and a `.exe` suffix: `cd a && git status | head -5` gives `git`, `head`;
`FOO=1 make` gives `make`; `& "C:\Git\bin\bash.exe" x` gives `bash`. A first run over this machine's
27,141 calls listed `if($LASTEXITCODE`, `@{`, `Old`/`New` (hashtable keys) and `-not` among the
top heads, which is why the glued-keyword, literal and operator rules exist.

`--summary` prints the calls by host and tool, then the `--top` (default 15) command heads and
resolved targets (with failure counts and max failure streak) counted over every pipeline segment
(`forge table --group-by head` counts only each command's first head), then the word pairs
below.
VS Code `chatSessions/*.json` (the older whole-document form) is not read; this machine has none.

#### Search patterns

`patterns` is there to mine what agents search for. Text-search tools and the argument read, as
this machine's transcripts name them (2026-12-08): Claude Code `Grep` (`pattern`); Copilot `grep`,
`rg` (`pattern`), `grep_search`, `lexical_code_search`, `github-mcp-server-search_code`
(`query`); VS Code `grep_search`, recorded as `copilot_findTextInFiles`, and
`github_text_search` (`copilot_githubTextSearch`) (`query`). Not text searches, so `null`: `Glob`,
`glob` and `file_search` (file names), `semantic_search` and `search_code_subagent` (questions in
prose), tool and web searches. A VS Code call that only a response part records (a subagent's) has
no arguments in the chat log, so `[]`: 319 of the 589 `copilot_findTextInFiles` calls on this
machine. Their arguments are in `workspaceStorage/<hash>/GitHub.copilot-chat/transcripts/`, which
retro does not read.

Shell commands use the same word split as heads, so a pattern is the text the program receives
(quotes removed, `"a\|b"` kept as `a\|b`). In each segment whose head is a search command, and in
the search commands inside its `$( )`, PowerShell `@( )` and POSIX backticks:

- `grep`, `egrep`, `fgrep`, `rg`, `forge grep`: options may come anywhere and cluster (`-rnE`);
  every `-e PAT`, `-ePAT`, `--regexp PAT` and `--regexp=PAT` is a pattern, and without one the
  first word that is no option (or follows `--`) is. Options that take a value, from each tool's
  own help, never give the pattern: GNU grep `-e -f -m -d -D -A -B -C` and `--regexp --file
  --max-count --label --binary-files --directories --devices --include --exclude --exclude-from
  --exclude-dir --before-context --after-context --context --group-separator`; ripgrep 14.1
  `-e -f -E -m -j -g -d -t -T -A -B -C -M -r` (its `-E` is `--encoding`) and every long option its
  `--help` lists with a value; `forge grep` `-e -A -B -C -m -j` and `--glob --type --context --top
  --max-per-file --jobs --replace --when --unless --when-file --unless-file --lines`, with `--limit`
  and `--threads`, the names `--top` and `--jobs` had. Long
  options are matched whole (getopt's abbreviations such as `--incl` are not).
- `findstr`: each `/C:string` is a pattern; without one, the first word that is no `/` or `-`
  option is (its spaces separate alternatives; the text is kept whole).
- `Select-String`, `sls`: `-Pattern` (and any unambiguous prefix, `-Pattern:x` too), else the first
  positional argument; an array (`'a','b'`, `'a', 'b'`) gives one pattern per element. Every
  parameter of PowerShell 7.4's `Select-String` and the common parameters, with their aliases,
  is known; an unknown or ambiguous one (`-Pa`) reads nothing.
- Nothing is read, so the command adds `[]`, when the patterns come from a file (`-f`, `--file`,
  `/G:`), or when a word the shell computes (`$PAT`, `$(...)`, backticks, PowerShell `@name`
  splatting or a `( )` expression) stands at or before the pattern: its text is not what the
  program receives. A redirection (`2>/dev/null`, `> out`) is never a pattern; the `)` or `}`
  that closes a subshell or block around the command is no part of it, a quoted one is.
- Not read: a search run through another program (`git grep`, `xargs grep`, `timeout 60 grep`,
  `find -exec grep`) or inside a string another shell runs (`ssh host '...'`, `bash -c "..."`,
  `pwsh -Command "..."`). In the measurement below a regular-expression count puts those at 51,
  2, 5, 0 and 83 calls, against 3,678 shell calls with a pattern.

`--summary` then counts word pairs, as evidence for a person curating synonyms (for `forge similar
--find`), never as a synonym list: words searched together are often not synonyms (`class` and
`struct`, `failed` and `passed`). A distinct pattern text counts when it is a top-level alternation:
split at each `|` outside `[ ]` and `( )`, and also at `\|` when the pattern came from a
basic-regex `grep` (no `-E`, `-P` or `-F`) or a PowerShell command line (`\(` `\)` then group too).
Each alternative loses `^` and `$` anchors, `\b` `\<` `\>` word boundaries and one pair of
enclosing parentheses, and is kept, lowercased, when what is left is 3 or more ASCII letters; a
pattern with fewer than two distinct such words counts nothing, so an alternation wrapped whole,
`\b(a|b)\b`, does not count (59 distinct patterns in the measurement below). Every two distinct
words of one pattern add one to their pair. The summary prints how many
distinct patterns there are and how many give a pair, then the `--top` pairs (`first`, `second`,
`patterns`: the distinct patterns listing both), most patterns first, then by the words.

Measured 2026-12-08 on this laptop, default roots, `--all-projects --since 2000-01-01 --until
2026-12-08`, run outside any repository: 31,487 calls, 6,429 with a `patterns` array, 6,086 of
them with a pattern; 5,859 distinct patterns (3,607 from shell commands, 2,296 from search tools),
1,783 of them giving a word pair. The records equal the previous build's once `patterns` is
removed. Records took 1.009 s against 0.973 s before, the summary 0.973 s against 0.945 s
(minimum of six interleaved runs each).

### Session records (`--sessions`)

`--sessions` skips git and the report and prints one JSON line per session of every project under
the three roots, in start order: what the report computes per session, plus cache-write tokens, the
tokens by day and model, the skills typed as slash commands, and calls and errors per tool, so one
pass replaces a report per project and a `--tools` run. The window defaults to all history (every
session the roots hold); `--since`, `--until`, `--branch`, `--session`, `--source` and the directory
overrides select, as for the report: a session is in the window when its last event is. Counts
cover the whole session, including events outside the window. `--project`, `--all-projects`,
`--summary`, `--no-commands` and `--top` are errors. The `--json` report's `sessions` are the same
objects.

```
forge retro --sessions > sessions.jsonl
forge retro --sessions --since 30d | forge table --group-by host --sum costUsd
```

A value the host did not record is `null`, never 0:

| key | value |
|---|---|
| `host`, `source` | `claude`, `copilot`, `vscode` as in `--tools`; `claude-code`, `copilot-cli`, `vscode-agent`, `vscode-chat` |
| `sessionId`, `project`, `projectPath`, `branch` | as in `--tools`; `branch` as the host recorded it |
| `startedAt`, `endedAt`, `durationMs`, `activeMs`, `turns` | first and last event, wall clock and active time (see above), model calls by the main agent |
| `inputTokens`, `cacheReadTokens`, `cacheWriteTokens`, `outputTokens` | main agent; `inputTokens` is every input token, the cache read and the cache written included (Claude `cache_creation_input_tokens`, Copilot `cacheWriteTokens` / `cache_write`); null with `usageGap`; cache counts null for VS Code Chat, which writes prompt and completion counts only |
| `subagentCount`, `subagentInputTokens`, `subagentCacheReadTokens`, `subagentCacheWriteTokens`, `subagentOutputTokens` | the same for all subagents together |
| `usageGap` | why the main agent's tokens are unknown, or null |
| `byDayModel` | one `{day, model, inputTokens, cacheReadTokens, cacheWriteTokens, outputTokens}` per UTC day (`YYYY-MM-DD`) and model, main agent and subagents together, summing exactly to the main plus subagent counts; from each Claude turn, each Copilot `session.usage_record` (its `usage.model`), each VS Code request. Null with `usageGap`, or with `byDayModelGap` |
| `byDayModelGap` | why tokens cannot be split: a Copilot session whose per-request records do not add up to its `session.shutdown` totals (records missing before the shutdown, or short of it) |
| `premiumRequests`, `nanoAiu` | Copilot only |
| `copilotCredits` | VS Code Chat only |
| `costUsd`, `unknownModelCost` | Claude Code's last `cost-state` (null without one; other hosts null) |
| `models` | model calls per model (main agent) |
| `tools` | `{calls, errors}` per tool name over every call `--tools` lists for the session (subagents included); `errors` counts calls whose host failure flag is set (the `--tools` `error` key: Claude `is_error`, Copilot `!success`), null when no call of that tool carries a flag (VS Code never does) |
| `commands` | slash commands typed, by name without `/` (Claude `<command-name>` tags, Copilot and VS Code prompts starting with `/`) |
| `skillCommands` | the typed commands that loaded a skill: Claude, a command whose message is the `parentUuid` of a `Base directory for this skill:` prompt with no `sourceToolUseID` (a built-in such as `/model` writes none); Copilot, `skill.invoked` with `trigger` `user-invoked` (Copilot 1.0.114 schema); null for VS Code Chat, whose logs on this machine show no typed skill to establish the shape. Skills the model loaded (Claude `Skill` tool) are in `skills` |
| `agents`, `filesTouched` | subagents spawned per type; files edited, with edit counts |
| `thinkingBlocks`, `nonemptyThinkingBlocks`, `compactions` | as the report's signals count them |
| `skills` | skill spans as in `--json`: `name`, `contentChars`, `estContextTokens`, `turns`, `toolCalls`, `subagents`, `inputTokens`, `outputTokens`, `premiumRequests`, `copilotCredits`, `nanoAiu`, `usageGap` |
| `subagents` | runs: `agentId`, `agentType`, `model`, `spawnDepth`, `turns`, `toolCalls`, the four token counts, `nanoAiu` |

Measured 2026-12-08 on this laptop, default roots, all history, run from a directory outside any
repository: 113 sessions (66 Copilot, 23 Claude Code, 24 VS Code Chat) in 0.84-1.19 s over four warm
runs (2.0 s the first). Cross-check against `forge retro --tools --all-projects --since 2000-01-01`
run straight after: the same 32,062 tool calls and 480 failure flags per host and tool. The 23 Claude
Code sessions' main, subagent and day-by-model tokens equal a separate reader that sums each
transcript's `usage` by `requestId`. `byDayModel` is null for 23 Copilot sessions: 3 with a
`usageGap`, 20 whose records do not add up to the shutdown totals (14 with no record before the
shutdown, 6 with records 0.3-2.7% short).

### Episode records (`--episodes`)

`--episodes` extracts compact structured records from selected sessions without dumping raw
transcript prose, pairing assistant conclusions/claims with adjacent tool results and user
corrections:

```
forge retro --episodes --since 30d
forge retro --episodes --summary --all-projects --since 30d --top 10
forge retro --episodes --evidence-match "CHECK failed" --evidence-chars 400 --since 30d
```

Each JSONL line carries `host`, `sessionId`, `timestamp`, `project`, `projectPath`, `kind`
(`fail`, `correction`, or `claim`), `status` (`recovered`/`unrecovered` for `fail`,
`verified`/`refuted`/`unverified` for `claim`, `null` for `correction`), `target`, `command`
(cleared to `null` by `--no-commands`), `exitCode`, `streak`, `isSubagent`, `files` (recent files
in context), `hypothesis` (preceding assistant sentence), `text` (claim or user correction
snippet), and `evidence` (error snippet).

For `evidence`, `--episodes` searches each failed tool output top-to-bottom for the first line
containing any repeatable `--evidence-match` substring (case-insensitive), then built-in failure
markers (`error:`, `CHECK failed:`, `undefined symbol`, `traceback`, etc.), and otherwise falls
back to the tail of the output (skipping trailing `<shellId: ...>` footers), truncated to
`--evidence-chars` (default `220`).

Notes on customizing `--evidence-match` and `--evidence-chars`:

- **Anchoring vs. filtering:** `--evidence-match` controls *where the snippet starts* inside a
  failed tool's output; it does not drop episodes whose output doesn't match. Combine with
  `forge table --where "target=..."` or `--where "kind=fail"` to filter rows.
- **What to match:** use specific substrings your build, test, or lint tools emit rather than
  generic words like `error` or `fail` when earlier lines contain progress banners:
  - C++/Forge: `"CHECK failed"`, `"lld-link:"`, `"undefined symbol"`, `"AddressSanitizer"`,
    `"noexcept-throw"`, `"would change"` (`forge format`), `"unknown"` (`forge spell`).
  - JS/Python/Rust: `"AssertionError"`, `"FAIL "`, `"TS23"`, `"panicked at"`, `"ENOENT"`.
  - Windows/agent friction: `"exit code 9009"`, `"-1073741515"`, `"requestedSchema"`,
    `"Multiple matches found"`.
- **Reading multi-line compiler notes:** pair with `--evidence-chars 400` and keep JSONL output
  (omit `forge table --text`, which narrows long columns for 80-column display):

```
forge retro --episodes --no-commands --since 30d --evidence-match "error:" --evidence-chars 400 | forge table --where "kind=fail" --where "target=build.sh" --select timestamp,evidence
```

`--episodes --summary` prints counts by kind and claim verification status, top failing targets,
and cross-session clusters of repeated hypotheses or friction (`>= 2` sessions), routing each
cluster to a deterministic fix hint (instructions/`SKILL.md`, hook/pre-flight check, or code
comment/invariant).

**Recommended workflow for deep cross-session review:** pair deterministic extraction with a
fast, inexpensive model rather than feeding raw multi-MB transcripts to an LLM:

```
forge retro --tools --summary --since 30d
forge retro --episodes --no-commands --since 30d --evidence-chars 300 > episodes.jsonl
```

1. Use `forge retro --tools --summary` (or `forge table`) for exact call counts and failure
   streaks (`--episodes --summary` for a fast zero-LLM friction pointer).
2. Hand `episodes.jsonl` (typically a few hundred KB instead of tens of MB of raw transcripts,
   with shell commands stripped by `--no-commands`) to a fast model to group semantically
   related root causes across sessions and propose prompt, code-comment, or hook improvements.

## forge nudge

```
forge nudge < hook.json
```

A Claude Code `PreToolUse` hook, wired by `harness/hooks/hooks.json` for `Bash`, `PowerShell`, `Edit`
and `Write`. It reads the hook's JSON from stdin and, when it has advice, prints the hook JSON that
adds it to the agent's context beside the tool result. It never blocks or changes the call.

- A shell command that starts `sed`, `head`, `tail`, `wc`, `grep`, `egrep`, `fgrep`, `findstr`, `awk`,
  `jq`, `file`, `Get-Content`, `Select-String`, `Group-Object` or `ConvertFrom-Json` (on Windows also
  `ps`, `tasklist`, `Get-Process`, `du`) is pointed at the forge command for the job. Heads come from
  the command parser of `forge retro --tools`, so a quoted `"sed | head"` is not a head. `sort` is
  not on the list: `forge sort` measured no faster than GNU `sort`.
- An `Edit` or `Write` that defines a function its file did not define is shown up to three
  functions of the repository that rank highest for the new function's name and comment, by the
  ranking of `forge similar --find`, without the function itself. No new function, no listing of the
  repository. A file outside the repository that is indexed (the working directory's repository
  root, as `forge similar` finds it; a relative path resolves against the hook's `cwd`) gets no
  advice and no listing. A declaration the edit adds is not a new function: an edit's text, read
  out of its file, puts every statement at file scope, where `x.call(y);` would read as one.

Why a hook: over 2026-11-09 to 2026-12-08 this repository's sessions (`forge retro --tools --since 30d`,
5,143 shell calls) started `grep` 3,084 times, `sed` 1,743, `head` 1,696 and `tail` 1,154, against 41
uses of `forge grep` and 29 of `forge lines`, with the preference already written in the agent
instructions. Whether the hook changes that is not measured yet; the same command over a later
window is the measurement.

Cost per call (i5-1035G4, Windows 11, from Git Bash, minimum of 7): 88 ms for a shell call, against
84 ms for `forge --version`. For an edit that defines a function, in this repository (136 files,
3,000 functions), 145 ms with a warm `forge similar` function index against 216 ms before the
index existed (2026-12-08, interleaved; same advice). Files edited since the index was written are
re-read and the index rewritten, as for `forge similar --find`. With the thesaurus, filler words
and test code last (2026-12-08, same machine, interleaved, minimum of 9), an edit adding
`parseUnsignedNumber` ("Parses an unsigned decimal integer.") to `ps.cpp` took 112 ms against 109
ms before, and the advice changed from `parseDecimal`, `upperNumber` (a JSON number writer),
`parseCountArg` to `parseSize`, `parseCountArg`, `parseDecimal`: three parsers. With declarations
indexed and their comments searched (`forge similar`, "Declarations"), the advice is
`parseUnsignedInt64` (its comment, "Parses an unsigned base-10 integer ...", is on its declaration
in `forge.h`), `parseSize`, `parseCountArg`, and the edit took 124 ms against 110 ms before (same
machine, interleaved, minimum of 9, 2026-12-08).

The functions listed are not filtered by `forge similar --find`'s `coverage` or `missing`: no rule
without a tuned cutoff tells a weak result ("Measured: weak results" under `forge similar`), and
nudge's query, the new function's name and comment, does not meet the threshold-free ones: no
listed function below has every word of the comment, and the new name scored whole is in no
function unless the name exists already (`unmatched` in nine of the ten edits below). Ten synthetic edits, each adding one
function to this repository at the commit before the signal was added (2026-12-08), with the
`coverage` of each function listed for nudge's own query:

| New function (comment) | Repeats one here | Listed (coverage) |
| --- | --- | --- |
| `parseUnsignedNumber` (Parses an unsigned decimal integer.) | yes | `parseUnsignedInt64` 0.46, `parseSize` 0.46, `parseCountArg` 0.46 |
| `readWholeFile` (Reads the whole contents of the file at path into a string.) | yes | `readFile` 0.55, `replaceFileContentsIfUnchanged` 0.40, `hashFile` 0.40 |
| `toLowerAscii` (Returns text with its ASCII capital letters made lower case.) | yes | `toLowerAscii` (`ps.cpp`) 0.34, `toLowerAscii` (`watch.cpp`) 0.34, `lowered` 0.47 |
| `splitIntoLines` (Splits text into lines at each newline.) | yes | `splitLines` 0.42, `splitShellCommand` 0.31, `splitPath` 0.31 |
| `joinDirectoryAndName` (Joins a directory and a file name with one separator.) | yes | `joinPath` 0.48, `joinPath` 0.54, `hashDirectoriesOf` 0.27 |
| `sendEmail` (Sends an email message through an SMTP server.) | no | `isEmailLocalChar`, `isEmailDomainChar`, `matchEmailAt`, 0.12 each |
| `resizeImage` (Scales an image to the given width and height.) | no | `renderPsTopFrame` 0.31, `computeHeight` 0.18, `readImage` 0.18 |
| `playSound` (Plays a WAV file on the default audio device.) | no | three d3 rounding functions, 0.11 each |
| `renderMesh` (Draws a triangle mesh with OpenGL.) | no | `writeCloneTriage` 0.14, `methods` 0.12, `calls` 0.12 |
| a new test of `--find` (says of each result which of the query's concepts it matches) | no | `searchFunctionsByIntent` 0.24, `jsonQuery` 0.22, `resolveNeeded` 0.19 |

The advice is the same before and after the signal was added. On these ten, the right helper is
listed first for every edit that repeats one, and every listing for an edit that repeats nothing
is noise. Only a cutoff above 0.31 and at most 0.34 keeps every right helper (the two existing
`toLowerAscii`, same name, are at 0.34: the new comment's words are not theirs) and silences the five
noisy listings; it is read off ten synthetic edits. What a filter would need: a labelled set
of real edits from sessions (new functions that did and did not repeat a helper), a cutoff
measured on part of it and checked on the rest.

Exit 0 with or without advice, 1 when stdin is not a JSON object (Claude Code then runs the call
anyway), 2 on bad arguments. Copilot CLI's `preToolUse` hook has no documented way to add context
without denying the call, so it is not wired. Tests run under `bash toolkit/build.sh --seek`.
