# Forge Branch Review

Review your current branch's committed changes in VS Code, using a local branch,
cached remote branch, tag, or commit as the base. A native **Branch Review** view in
the Source Control sidebar lists changed files; selecting a text file opens a
read-only native diff with the base snapshot on the left and branch snapshot on
the right.

## Start a review

1. Download `forge-branch-review.vsix` from a
   [Forge release](https://github.com/poorHungryDoctor/Forge/releases/latest), check it
   against the release's `SHA256SUMS`, and install it with
   `code --install-extension forge-branch-review.vsix` or **Extensions: Install from VSIX...**;
   or package it from a Forge checkout with Node.js 22
   (`cd vscode/branch-review && npm ci && npm run package`) and install that VSIX the same
   way. Reload VS Code. Git and the built-in Git extension must be available. Open a trusted
   repository folder.
2. Run **Forge Branch Review: Compare Current Branch...** from the Command Palette.
   For multiple repositories, select the repository to review.
3. Select a base from local branches, remote branches marked **local cache**, or
   tags. Choose **Enter ref or commit...** for another ref or a commit SHA.
4. Select a file in **Source Control > Branch Review** to open its diff. Use the
   tree's keyboard navigation or the **Previous File** and **Next File** commands.

The branch icon selects another base; the refresh icon rereads refs and the current
`HEAD`; the repository icon switches repositories. The base is remembered separately
for each repository in this workspace. Refresh after commits, external branch
switches, or an explicit fetch. Open diffs stay pinned to their original snapshots;
select the file again after refreshing to open the updated comparison.
After reloading VS Code, reopen snapshots from the tree rather than a restored diff
tab; only snapshots issued during the current extension session can be loaded.

The native editor uses VS Code's diff layout. With inline diffs configured, opening
a file offers to enable side-by-side diffs in **user settings**, never in repository
settings. On narrow editor panes VS Code may adapt to inline display; select
**Side by Side** in the diff editor's layout menu, or disable
`diffEditor.useInlineViewWhenSpaceIsLimited` in user settings.

## What is compared

This is a GitHub-style three-dot comparison: changes from the base and current
`HEAD`'s common ancestor (merge-base) to committed `HEAD`, equivalent to
`git diff base...HEAD`. It is **not** a direct comparison of both branch tips.
Changes committed only on the base branch are not shown. The view displays the
merge-base and `HEAD` commit IDs. Staged edits, unstaged edits, and untracked files
are excluded. A detached `HEAD` is supported and labeled with its commit ID.

The extension never checks out, fetches, stages, stashes, or writes repository
files. It disables external diff helpers, text conversion, optional Git locks,
and Git's lazy fetching. Partial clones require a Git version supporting
`--no-lazy-fetch`; older Git versions can review full local clones only.
Remote refs are only locally cached
`refs/remotes/...` refs, which may be stale. To obtain or update one, fetch it
yourself using Git, then refresh. No network access is required for review.

## Find similar code

The **Similar Code** view sits beside **Branch Review** in Source Control.
Use its toolbar or run these **Forge Branch Review** commands from the Command
Palette. Opening or refreshing a branch comparison does **not** run Forge.

| Command | What it searches |
| --- | --- |
| **Find Branch Clones** | Runs `forge similar --base` against the loaded comparison's resolved base. Commit your tracked changes or run the scan in a clean checkout: staged and unstaged tracked changes prevent this scan. If the returned base, merge-base, or `HEAD` differs from the comparison, refresh and rerun. |
| **Find Working-Tree Clones** | Runs `forge similar --all` across the selected repository's saved working tree. It does not depend on the comparison base or use unsaved editor changes. |
| **Find Clones of Current File** | Runs the same repository-wide scan, but only shows groups involving the active working-tree file in the selected repository. This is a result filter, not a faster single-file scan. The active file is on the right. |
| **Find Existing Helpers...** | Runs `forge similar --find` with a description, symbol, or behavior. It ranks saved C/C++ (including headers), JavaScript/TypeScript, and Python helpers without compiling. Select a result to open its read-only source excerpt. |

Build the [Forge CLI](https://github.com/poorHungryDoctor/Forge#build-the-cli) from the same
checkout, so that it supports the requested `similar` mode. Forge must be on the extension
host's `PATH`, or set `forgeReview.forgePath` in **User** or **Remote** settings to
an absolute executable outside the workspace (a `.exe` on Windows). Workspace
settings cannot choose the executable. Git and Forge must both be installed
where the workspace extension host runs. Clone scans use Forge's C/C++
IR scanner, which needs a root `compile_commands.json` and Forge's matching
Clang toolchain. It compiles from the project's build configuration and may
populate `build/similar/` caches; only scan repositories and configurations you trust.

Select a clone group and, when there is a choice, select which copy to show on
each side. Branch mode shows **existing** code on the left and **branch-changed**
code on the right. Both are read-only line ranges from the pinned `HEAD` commit,
not editor buffers or the merge-base. Working-tree previews use saved files and
reject files that have changed since the results were loaded. To stop a scan use
**Cancel** in the progress notification. Refreshing or switching the comparison
clears results without rescanning.

Groups report matched bits and tokens, with file and line ranges in the diff.
Those are clone evidence, not extractability, a confidence percentage, or an
estimate of savings. Use the native source diff to inspect what differs and
whether a shared helper makes sense. For a CLI distillation brief, run
`forge similar --explain old.cpp:14-33 new.cpp:48-68` using the displayed ranges
in the matching checkout. Helper searches report a BM25 ranking score and
signature, not clone evidence.

Scans time out after five minutes and accept up to 8 MiB each of CLI stdout and
stderr. Source previews have a 400-line and 128 KiB limit per excerpt;
working-tree reads also have a 2 MiB file limit. Invalid ranges, unsafe paths,
links, non-regular files, and unsupported text are skipped or refused. Open
excerpts are read-only; rerun the scan if a restored tab is no longer available.

## File states and limits

| State | Diff behavior |
| --- | --- |
| Added | Empty left side; committed file on the right. |
| Modified | Both committed snapshots, unaffected by working-tree edits. |
| Deleted | Committed file on the left; empty right side. |
| Renamed | Old path on the left, new path on the right; both names in the tooltip. Git's similarity detection decides whether a change is a rename. |
| Binary | Listed and labeled; clicking explains that a text diff is unavailable. |
| Type or mode changed | Mode transition shown in the tooltip; submodules display commit IDs. |

Git attributes can mark a file as binary. Text snapshots support UTF-8 and
BOM-marked UTF-16; other encodings are rejected rather than silently replacing
bytes. UTF-16 files that Git classifies as binary remain labeled binary. Git LFS
files show committed pointer text, not downloaded payloads. Each Git command's
output is limited to 32 MiB, including each loaded file; oversized output reports
an error rather than truncating the comparison.

Missing refs or an unborn `HEAD` show an explanation. Unrelated or shallow
histories without a local common ancestor cannot be reviewed; obtain history
explicitly and refresh. Multiple merge bases are rejected as ambiguous. Failed
refreshes clear the file list so stale results cannot look current. Virtual
repositories and untrusted workspaces are not supported.