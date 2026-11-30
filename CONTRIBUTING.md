# Contributing to Forge

## Add a skill

Put it under `harness/skills/<name>/SKILL.md`. It is live immediately, through
the `~/.claude/skills/forge` junction — there is no separate install step. Must
pass `claude plugin validate --strict harness/skills`. Run harness Python as
`uv run --project ${CLAUDE_PLUGIN_ROOT} <command>`, never a hardcoded path. An
installed plugin is copied on its own and cannot reference files outside
`harness/`, so a skill calls toolkit commands by name on PATH.

Copilot discovers direct skill directories under `~/.copilot/skills/`. Link each
desired directory to `harness/skills/<name>` (a junction on Windows, a symlink
elsewhere); do not copy the skill or change the user's workspace launch settings.
The canonical files stay in this repo. Reopen skill discovery or start a new chat
after adding links; existing chats may retain their original skill list.

New VS Code extensions follow [create-extension](harness/skills/create-extension/SKILL.md);
its description enables natural-language discovery as well as slash invocation.
It stops at a tested, packaged extension.

Agents go in `harness/agents/`. MCP servers go in
`harness/.claude-plugin/mcp.json`, named by `mcpServers` in `plugin.json`,
never a `.mcp.json` at the plugin root: in a checkout whose root is the plugin
root, that file also loads as the project's MCP config with
`${CLAUDE_PLUGIN_ROOT}` unexpanded. Neither exists yet; add only when the first
one is needed.

## Conventions

- Harness Python is one `uv` project at `harness/` (`pyproject.toml`), holding
  only tests (`harness/tests/`: CLI help, the similar Stop hook); `requires-python >= 3.12`, no runtime dependencies. Every tool is a
  native `forge` subcommand in `toolkit/`.
- Keep `toolkit/README.md` and each native command's `--help` aligned with
  behavior and platform support. Update the root `README.md` capability
  overview when adding, removing, or materially changing a user-facing command
  or capability.
- Run tests from the repo root: `bash toolkit/build.sh` builds `forge` and runs
  the native tests; `uv run --project harness pytest harness/tests -v` runs the
  harness tests.
- What every tool owes its user (README, `--help`, progress on stderr) is in
  [`PHILOSOPHY.md`](harness/PHILOSOPHY.md), "Tools and builds".
