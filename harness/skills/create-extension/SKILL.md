---
name: create-extension
description: >-
  Create, scaffold, or add a Forge VS Code extension with native VS Code UI,
  focused tests, a real extension-host check, user-facing documentation, and
  Forge CI integration. Use when building a new Forge extension. Creation
  alone does not authorize commits, pushes, or Marketplace publishing.
---

# Create a Forge Extension

## Scope and Local Evidence

Work in the target Forge checkout, not the installed skill directory. Read its
contribution rules. Establish the smallest actual user
workflow, supported VS Code version, platforms, local/remote execution location,
and safety boundaries. Ask only about decisions that materially change that
workflow; otherwise choose the neighboring extension's conventions.

Start from `vscode/branch-review` or `vscode/metrics`, whichever is nearest to the
behavior needed. Read its manifest, controlling implementation, focused test,
and packaging exclusions. State one falsifiable hypothesis and cheap check,
then implement the smallest useful slice. Run that check before expanding.
Do not copy an entire extension or introduce a generic framework.

## Implementation

1. Create `vscode/<folder>` with a stable `forge-<name>` package identity, the
   existing publisher, explicit `engines.vscode`, and the repo's current license.
   Set contributions, activation, trust/virtual workspace support, and
   `extensionKind` to the real execution model; do not claim unsupported hosts.
2. Follow the existing plain CommonJS implementation and npm lockfile convention
   unless the feature needs another toolchain. Default to no runtime dependency;
   explain any necessary dependency before adding it. Reuse the team's existing
   `@vscode/test-electron`, `@vscode/vsce`, and Node built-in test patterns.
3. Prefer native commands, pickers, trees, status bars, and diff editors over a
   webview. Use a webview only when the experience needs it, with appropriate CSP,
   escaped/untrusted content, lifecycle cleanup, and narrow message validation.
   Dispose registrations/subscriptions, handle cancellation and stale async
   results, and surface meaningful failures.
4. Honor workspace APIs and configured tools instead of hardcoded executables
   or shell-concatenated user input. Keep subprocess arguments structured and
   output bounded. Define explicit consent for state-changing actions; no
   surprise fetches, checkouts, settings writes, or worktree mutations.
5. For Git-backed features, reuse the built-in `vscode.git` discovery pattern.
   Repository API wrappers can be fresh objects: compare root paths, subscribe
   once, and handle repository close/switch. Pin immutable snapshots for review;
   capability-probe flags rather than assume the machine's Git version.

## Checks and Documentation

1. Add a failing focused behavior test before its implementation. Keep each
   regression test discriminating; break the covered behavior deliberately and
   confirm the check fails. Use disposable fixtures, never the user's repository.
2. Mock controller APIs for cancellation, errors, disposal, and relevant races;
   use real domain tools for parsing/safety behavior. Add `test:integration` using
   the neighboring isolated VS Code host harness. Exercise the user workflow and
   contributed UI through the real API, not merely module import/activation.
3. Supply `test` and `package` scripts and an npm lockfile. Run `npm ci`,
   `npm test`, `npm run test:integration`, and `npm run package`; inspect the VSIX.
   If a host/platform is unavailable, report that precise gap rather than imply
   unit tests establish it. Never kill the user's editor or updater for testing.
4. Make the packaged `README.md` user-only: how to package and install from
   source (`npm ci && npm run package`, then **Extensions: Install from VSIX...**),
   requirements, commands, behavior, and limitations. Put debugging and design
   notes in `internal/docs/<folder>-development.md`.
5. Add packaging exclusions for tests, dev/debug configuration, downloaded host,
   dependencies that are not runtime assets, lockfiles, and previous VSIX files.
   Ignore generated local files. Inspect exact archive contents, runtime source,
   license, and metadata; reject development docs or secrets.

## CI Integration

Read `.github/workflows/build.yml`. A new package must be added to the
`extensions` matrix (folder, package name, the exact VSIX contents allowlist)
and the `extensions-host` matrix. If runtime needs extra files, explicitly
review/update the allowlist rather than replace it with a wildcard. Update the
docs indexes (`docs/README.md`, `internal/README.md`) and user-facing product
descriptions as needed.

## Finish

Creation ends with a tested, packaged extension. Report paths, checks, and
unsupported platforms. Do not commit or push merely because the extension is
ready.