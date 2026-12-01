#!/usr/bin/env bash
# Idempotent. Links a Claude Code plugin directory into ~/.claude/skills/<name>
# so it loads in place. No argument: this directory (Forge's harness/), which
# also imports PHILOSOPHY.md into ~/.claude/CLAUDE.md. With an argument: that
# plugin directory, e.g. `bootstrap.sh ../otherPlugin`.
set -u
SELF="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "${1:-$SELF}" 2>/dev/null && pwd)" || { echo "error: no such directory: $1" >&2; exit 1; }
MANIFEST="$REPO/.claude-plugin/plugin.json"
NAME="$(sed -n 's/^[[:space:]]*"name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$MANIFEST" 2>/dev/null | head -1)"
[ -n "$NAME" ] || { echo "error: $MANIFEST missing or has no \"name\"" >&2; exit 1; }
LINK="$HOME/.claude/skills/$NAME"
IS_WIN=0
case "$(uname -s 2>/dev/null)" in MINGW*|MSYS*|CYGWIN*) IS_WIN=1 ;; esac

if [ -e "$LINK" ]; then
  if [ -d "$LINK" ] && [ "$(cd "$LINK" && pwd -P)" = "$(cd "$REPO" && pwd -P)" ]; then
    echo "link already present: $LINK"
  else
    echo "error: $LINK already exists and is not $REPO" >&2
    exit 1
  fi
else
  mkdir -p "$(dirname "$LINK")"
  if [ "$IS_WIN" -eq 1 ]; then
    FORGE_SETUP_LINK="$(cygpath -w "$LINK")" FORGE_SETUP_TARGET="$(cygpath -w "$REPO")" \
      powershell.exe -NoProfile -NonInteractive -Command '
        $ErrorActionPreference = "Stop"
        New-Item -ItemType Junction -Path $env:FORGE_SETUP_LINK -Target $env:FORGE_SETUP_TARGET | Out-Null
      ' || exit 1
  else
    ln -s "$REPO" "$LINK"
  fi
  echo "linked $LINK -> $REPO"
fi

if [ "$REPO" = "$SELF" ]; then
  MD="$HOME/.claude/CLAUDE.md"
  LINE='@~/.claude/skills/forge/PHILOSOPHY.md'
  [ -f "$MD" ] || touch "$MD"
  grep -qxF "$LINE" "$MD" || echo "$LINE" >> "$MD"
fi

echo "Restart Claude Code. Skills load as $NAME:<skill>."
