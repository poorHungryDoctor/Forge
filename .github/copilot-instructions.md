# Forge Repository Instructions

Read [`harness/PHILOSOPHY.md`](harness/PHILOSOPHY.md) and [`CONTRIBUTING.md`](CONTRIBUTING.md) before making non-trivial changes.

## Workflow Rules (derived from repo `forge retro` history)

- **No bare `python` or `pytest` on Windows:** bare `python` hits the Windows Store alias (exit `9009`). Use `uv run --project harness ...` for Python tests or `forge run <script.py>`.
- **Use Forge CLI instead of shell pipelines:** prefer `forge lines`, `forge grep`, `forge grep --replace`, `forge table`, `forge json`, and `forge ps` over `sed`/`head`/`tail`/`Select-Object`/`Get-Content`/`Set-Content` pipelines.
- **Keep edits unique:** include enough surrounding context in file-edit replacements so they never hit `"Multiple matches found"`.
- **Fast C++ iteration & hygiene:** run `bash toolkit/build.sh --<selector>` (`--seek` covers `seek` and `retro`) while iterating, then `bash toolkit/build.sh`, `forge format --changed --check`, and `forge spell --changed` before wrapping up. Wrap inline code identifiers in `//` comments with backticks so `forge spell` skips them.
- **No AI attribution in commits:** per `harness/PHILOSOPHY.md`, omit `Co-authored-by` trailers and session links in this repository.
