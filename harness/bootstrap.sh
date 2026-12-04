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

cleanBrokenLink() {
  local link="$1"
  if [ "$IS_WIN" -eq 1 ]; then
    FORGE_SETUP_LINK="$(cygpath -w "$link")" powershell.exe -NoProfile -NonInteractive -Command '
      $ErrorActionPreference = "Stop"
      $link = $env:FORGE_SETUP_LINK
      $item = Get-Item -LiteralPath $link -Force -ErrorAction SilentlyContinue
      if ($item -and (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0)) {
          $target = $item.Target
          if ($target -is [array]) { $target = $target[0] }
          if ($target -and -not (Test-Path -LiteralPath ([IO.Path]::GetFullPath($target)))) {
              Remove-Item -LiteralPath $link -Force
          }
      }
    '
  elif [ -L "$link" ] && [ ! -e "$link" ]; then
    rm -f -- "$link"
  fi
}

linkDir() {
  local link="$1" target="$2"
  cleanBrokenLink "$link"
  if [ -e "$link" ] || [ -L "$link" ]; then
    if [ -d "$link" ] && [ "$(cd "$link" && pwd -P)" = "$(cd "$target" && pwd -P)" ]; then
      echo "link already present: $link"
      return 0
    fi
    echo "error: $link already exists and is not $target" >&2
    return 1
  fi
  mkdir -p "$(dirname "$link")"
  if [ "$IS_WIN" -eq 1 ]; then
    FORGE_SETUP_LINK="$(cygpath -w "$link")" FORGE_SETUP_TARGET="$(cygpath -w "$target")" \
      powershell.exe -NoProfile -NonInteractive -Command '
        $ErrorActionPreference = "Stop"
        New-Item -ItemType Junction -Path $env:FORGE_SETUP_LINK -Target $env:FORGE_SETUP_TARGET | Out-Null
      ' || return 1
  else
    ln -s "$target" "$link"
  fi
  echo "linked $link -> $target"
}

linkDir "$LINK" "$REPO" || exit 1

for skillDir in "$REPO"/skills/*/; do
  [ -d "$skillDir" ] || continue
  skillName="$(basename "$skillDir")"
  linkDir "$HOME/.claude/skills/$skillName" "${skillDir%/}" || exit 1
done

if [ "$REPO" = "$SELF" ]; then
  MD="$HOME/.claude/CLAUDE.md"
  LINE='@~/.claude/skills/forge/PHILOSOPHY.md'
  [ -f "$MD" ] || touch "$MD"
  grep -qxF "$LINE" "$MD" || echo "$LINE" >> "$MD"
fi

echo "Restart Claude Code. Skills load as $NAME:<skill>."
