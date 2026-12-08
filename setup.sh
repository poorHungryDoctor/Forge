#!/usr/bin/env bash
# Unified setup for Forge: builds the native CLI, adds toolkit/build to PATH,
# and configures Claude Code, GitHub Copilot skills, and VS Code extensions.
# Idempotent; safe to re-run after `git pull`.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$ROOT/toolkit/build"

usage() {
    cat <<'EOF'
usage: bash setup.sh [options]

Without options, builds the forge CLI, adds toolkit/build to PATH, and sets up
any detected integrations (Claude Code, GitHub Copilot skills, VS Code extensions).

Options:
  --cli-only   Skip auto-detected integrations; still honor explicit flags below
  --claude     Require and configure Claude Code harness (needs uv)
  --copilot    Link skills into ~/.copilot/skills/
  --vscode     Require and install VS Code extensions (needs Node 22+ and code)
  --no-path    Do not modify User PATH or shell rc files
  -h, --help   Show this help
EOF
}

cliOnly=0
wantClaude=auto
wantCopilot=auto
wantVscode=auto
updatePath=1

while [ "$#" -gt 0 ]; do
    case "$1" in
        --cli-only) cliOnly=1 ;;
        --claude)   wantClaude=1 ;;
        --copilot)  wantCopilot=1 ;;
        --vscode)   wantVscode=1 ;;
        --no-path)  updatePath=0 ;;
        -h|--help)  usage; exit 0 ;;
        *)
            echo "error: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

if [ "$cliOnly" -eq 1 ]; then
    [ "$wantClaude" = auto ] && wantClaude=0
    [ "$wantCopilot" = auto ] && wantCopilot=0
    [ "$wantVscode" = auto ] && wantVscode=0
fi

IS_WIN=0
case "$(uname -s 2>/dev/null)" in MINGW*|MSYS*|CYGWIN*) IS_WIN=1 ;; esac

linkDir() {
    local link="$1" target="$2"
    if [ -e "$link" ] || [ -L "$link" ]; then
        if [ -d "$link" ] && [ "$(cd "$link" && pwd -P)" = "$(cd "$target" && pwd -P)" ]; then
            return 0
        fi
        echo "error: $link already exists and does not point to $target" >&2
        return 1
    fi
    mkdir -p "$(dirname "$link")"
    if [ "$IS_WIN" -eq 1 ]; then
        FORGE_SETUP_LINK="$(cygpath -w "$link")" FORGE_SETUP_TARGET="$(cygpath -w "$target")" \
            powershell.exe -NoProfile -NonInteractive -Command '
                $ErrorActionPreference = "Stop"
                New-Item -ItemType Junction -Path $env:FORGE_SETUP_LINK -Target $env:FORGE_SETUP_TARGET | Out-Null
            '
    else
        ln -s "$target" "$link"
    fi
    echo "linked $link -> $target" >&2
}

cleanBrokenHarnessSkillLink() {
    local link="$1" skillsRoot="$2"
    if [ "$IS_WIN" -eq 1 ]; then
        FORGE_SETUP_LINK="$(cygpath -w "$link")" FORGE_SETUP_SKILLS="$(cygpath -w "$skillsRoot")" \
            powershell.exe -NoProfile -NonInteractive -Command '
                $ErrorActionPreference = "Stop"
                $link = $env:FORGE_SETUP_LINK
                $skillsRoot = [IO.Path]::GetFullPath($env:FORGE_SETUP_SKILLS).TrimEnd("\")
                $item = Get-Item -LiteralPath $link -Force -ErrorAction SilentlyContinue
                if ($item -and (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0)) {
                    $target = $item.Target
                    if ($target -is [array]) { $target = $target[0] }
                    if ($target) {
                        $target = [IO.Path]::GetFullPath($target)
                        if ($target.StartsWith($skillsRoot + "\", [StringComparison]::OrdinalIgnoreCase) -and
                            -not (Test-Path -LiteralPath $target)) {
                            Remove-Item -LiteralPath $link -Force
                        }
                    }
                }
            '
    elif [ -L "$link" ]; then
        local target resolved
        target="$(readlink "$link" 2>/dev/null)" || return 0
        case "$target" in
            /*) resolved="$target" ;;
            *) resolved="$(cd "$(dirname "$link")" 2>/dev/null && pwd -P)/$target" ;;
        esac
        case "$resolved" in
            "$skillsRoot"/*)
                [ -e "$resolved" ] || rm -f -- "$link"
                ;;
        esac
    fi
}

addToBashRc() {
    local rc="$1"
    local line
    printf -v line 'export PATH=%q:$PATH' "$BUILD_DIR"
    [ -f "$rc" ] || touch "$rc"
    if ! grep -qxF "$line" "$rc"; then
        printf '\n%s\n' "$line" >> "$rc"
        echo "added $BUILD_DIR to $rc" >&2
    fi
}

addToWindowsUserPath() {
    local winBuild
    winBuild="$(cygpath -w "$BUILD_DIR")"
    FORGE_SETUP_BUILD="$winBuild" powershell.exe -NoProfile -NonInteractive -Command '
        $ErrorActionPreference = "Stop"
        $target = $env:FORGE_SETUP_BUILD
        $current = [Environment]::GetEnvironmentVariable("Path", "User")
        $parts = @()
        if ($current) { $parts = $current -split ";" | Where-Object { $_ -ne "" } }
        $already = $parts | Where-Object { $_.TrimEnd("\") -ieq $target.TrimEnd("\") }
        if (-not $already) {
            $newPath = ((@($target) + $parts) -join ";")
            [Environment]::SetEnvironmentVariable("Path", $newPath, "User")
            Write-Host "added $target to Windows User PATH"
        }
    ' >&2
}

echo "==> Building forge CLI" >&2
bash "$ROOT/toolkit/fetchLlvm.sh"
bash "$ROOT/toolkit/fetchMsvc.sh"
bash "$ROOT/toolkit/build.sh"

export PATH="$BUILD_DIR:$PATH"
if [ "$updatePath" -eq 1 ]; then
    echo "==> Configuring PATH" >&2
    if [ "$IS_WIN" -eq 1 ]; then
        addToWindowsUserPath
    fi
    addToBashRc "$HOME/.bashrc"
    if [ "$IS_WIN" -eq 0 ] && [ -f "$HOME/.profile" ]; then
        addToBashRc "$HOME/.profile"
    fi
fi

binary="$BUILD_DIR/forge"
if [ "$IS_WIN" -eq 1 ]; then binary="$binary.exe"; fi
version="$("$binary" --version)"
echo "verified: $version" >&2

if [ "$wantClaude" != 0 ]; then
    hasUv=0; command -v uv >/dev/null 2>&1 && hasUv=1
    hasClaude=0; { command -v claude >/dev/null 2>&1 || [ -d "$HOME/.claude" ]; } && hasClaude=1
    if [ "$wantClaude" = 1 ] || { [ "$hasUv" -eq 1 ] && [ "$hasClaude" -eq 1 ]; }; then
        if [ "$hasUv" -eq 0 ]; then
            echo "error: --claude requires uv (https://docs.astral.sh/uv/)" >&2
            exit 1
        fi
        echo "==> Setting up Claude Code harness" >&2
        bash "$ROOT/harness/bootstrap.sh"
    else
        echo "skipped Claude Code harness (uv or claude not found; pass --claude to require)" >&2
    fi
fi

if [ "$wantCopilot" != 0 ]; then
    hasCopilot=0
    if command -v copilot >/dev/null 2>&1 || [ -d "$HOME/.copilot" ]; then
        hasCopilot=1
    fi
    if [ "$wantCopilot" = 1 ] || [ "$hasCopilot" -eq 1 ]; then
        echo "==> Linking GitHub Copilot skills" >&2
        if [ -d "$HOME/.copilot/skills" ]; then
            for staleLink in "$HOME"/.copilot/skills/*; do
                [ -e "$staleLink" ] || [ -L "$staleLink" ] || continue
                cleanBrokenHarnessSkillLink "$staleLink" "$ROOT/harness/skills"
            done
        fi
        for skillDir in "$ROOT"/harness/skills/*/; do
            [ -d "$skillDir" ] || continue
            skillName="$(basename "$skillDir")"
            linkDir "$HOME/.copilot/skills/$skillName" "${skillDir%/}"
        done
    else
        echo "skipped Copilot skills (~/.copilot not found; pass --copilot to link)" >&2
    fi
fi

if [ "$wantVscode" != 0 ]; then
    hasNode=0
    if nodeMajor="$(node -p "process.versions.node.split('.')[0]" 2>/dev/null)" &&
        [[ "$nodeMajor" =~ ^[0-9]+$ ]] && [ "$nodeMajor" -ge 22 ] && command -v npm >/dev/null 2>&1; then
        hasNode=1
    fi
    hasCode=0; command -v code >/dev/null 2>&1 && hasCode=1
    if [ "$wantVscode" = 1 ] || { [ "$hasNode" -eq 1 ] && [ "$hasCode" -eq 1 ]; }; then
        if [ "$hasNode" -eq 0 ] || [ "$hasCode" -eq 0 ]; then
            echo "error: --vscode requires Node.js 22+, npm, and the code CLI on PATH" >&2
            exit 1
        fi
        echo "==> Building and installing VS Code extensions" >&2
        for ext in metrics branch-review; do
            (
                cd "$ROOT/vscode/$ext"
                npm ci --silent
                vsix="$BUILD_DIR/forge-$ext.vsix"
                npm run package --silent -- --out "$vsix"
                code --install-extension "$vsix" --force
            )
        done
    else
        echo "skipped VS Code extensions (needs Node.js 22+, npm, and code; pass --vscode to require)" >&2
    fi
fi

if [ "$updatePath" -eq 1 ]; then
    echo "Setup complete. Open a new terminal or run 'source ~/.bashrc'." >&2
else
    echo "Setup complete. PATH was not changed; binaries are in $BUILD_DIR." >&2
fi
