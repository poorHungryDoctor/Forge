#!/usr/bin/env bash
# Builds the PE files `forge inspect`'s tests read (inspect design, "Tests, written first") from the
# sources beside this script, with two linkers: lld-link from the pinned LLVM, for x64 and ARM64, and
# MSVC's link.exe, for x64. The outputs are committed, so this runs only to change a fixture; the
# expected JSON beside them is then rewritten from llvm-readobj's view of the new files, never from
# forge's own output.
# Needs Git Bash on Windows; the pinned LLVM in %LOCALAPPDATA%\toolchains (bash toolkit/fetchLlvm.sh);
# Visual Studio or its Build Tools with the MSVC tools; a Windows SDK.
set -euo pipefail
cd "$(dirname "$0")"

# Git Bash rewrites arguments that look like paths, including /flags; the linkers must see them as written.
export MSYS2_ARG_CONV_EXCL="*"

pinned="$(sed -n 's/.*clangFormatVersion = "\([0-9.]*\)".*/\1/p' ../forge.h)"
bin="$(cygpath -u "$LOCALAPPDATA")/toolchains/llvm-$pinned/bin"
for tool in clang.exe lld-link.exe; do
    if [ ! -x "$bin/$tool" ]; then
        echo "error: $tool not found in $bin; bash toolkit/fetchLlvm.sh puts it there" >&2
        exit 1
    fi
done

# Objects, import libraries and the API set DLL are built here and not kept. The path is relative, so
# the Windows tools read it as written.
work=../build/fixtures
rm -rf "$work"

# main.dll imports depFunction by name and depOrdinal by ordinal (5) from dep.dll, apiSetFunction from an
# API set name, and lazyFunction from lazy.dll through a delay-load import. dep.dll and lazy.dll are
# kept beside it for the tests that resolve them. /Brepro puts a hash of the contents where the time
# of linking would go, so a rebuild gives the same bytes.
pe() { # $1: lld-link's /machine value. $2: clang's target. $3: the output directory.
    local machine=$1 target=$2 out=$3
    local objects="$work/$out"
    mkdir -p "$objects" "$out"
    for source in dep lazy apiSet main; do
        "$bin/clang.exe" --target="$target" -O1 -c "$source.c" -o "$objects/$source.o"
    done
    local link=("$bin/lld-link.exe" /nologo /dll /noentry /Brepro /machine:"$machine")
    "${link[@]}" /out:"$objects/dep.dll" "$objects/dep.o" /export:depFunction /export:depOrdinal,@5,NONAME
    "${link[@]}" /out:"$objects/lazy.dll" "$objects/lazy.o" /export:lazyFunction
    "${link[@]}" /out:"$objects/api-ms-win-core-fixture-l1-1-0.dll" "$objects/apiSet.o" /export:apiSetFunction
    "${link[@]}" /out:"$objects/main.dll" "$objects/main.o" "$objects/dep.lib" "$objects/lazy.lib" \
        "$objects/api-ms-win-core-fixture-l1-1-0.lib" /delayload:lazy.dll /export:namedExport \
        /export:ordinalExport,@7,NONAME /export:dataExport,DATA
    cp "$objects/main.dll" "$objects/dep.dll" "$objects/lazy.dll" "$out/"
}
pe x64 x86_64-pc-windows-msvc peX64
pe arm64 aarch64-pc-windows-msvc peArm64

# forwarded.dll, from link.exe: localFunction, and forwardedAlloc forwarded to kernel32.HeapAlloc.
# link.exe 14.39 refuses that export (LNK2001: unresolved external symbol HeapAlloc) unless the SDK's
# kernel32.lib is on its command line, whether the export is written in a .def file or as /EXPORT,
# with or without an ordinal (measured 2026-09-11).
vswhere="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
if [ ! -x "$vswhere" ]; then
    echo "error: vswhere.exe not found at $vswhere; install Visual Studio or its Build Tools" >&2
    exit 1
fi
vs="$("$vswhere" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | tr -d '\r')"
if [ -z "$vs" ]; then
    echo "error: no Visual Studio or Build Tools install has the MSVC tools" >&2
    exit 1
fi
tools="$(ls -d "$(cygpath -u "$vs")"/VC/Tools/MSVC/* | sort -V | tail -1)"
link="$tools/bin/Hostx64/x64/link.exe"
kernel32="$(ls "/c/Program Files (x86)/Windows Kits/10/Lib"/*/um/x64/kernel32.lib 2>/dev/null | sort -V | tail -1)"
if [ -z "$kernel32" ]; then
    echo "error: kernel32.lib not found under C:/Program Files (x86)/Windows Kits/10/Lib; install a Windows SDK" >&2
    exit 1
fi
objects="$work/peMsvc"
mkdir -p "$objects" peMsvc
"$bin/clang.exe" --target=x86_64-pc-windows-msvc -O1 -c forward.c -o "$objects/forward.o"
"$link" /NOLOGO /DLL /NOENTRY /NODEFAULTLIB /Brepro /MACHINE:X64 /DEF:forward.def /OUT:"$objects/forwarded.dll" \
    "$objects/forward.o" "$(cygpath -w "$kernel32")"
cp "$objects/forwarded.dll" peMsvc/

# The ELF fixtures, cross-built with the same clang and lld: a library with a soname, a version script,
# a versioned dependency on libdep.so and weak, hidden and protected symbols; the same library with
# DT_RPATH instead of DT_RUNPATH (--disable-new-dtags, since a linker writes DT_RUNPATH by default and
# the loader ignores DT_RPATH when both are present); and a position-independent executable, which the
# linker marks DF_1_PIE -- that flag, or ET_EXEC, is what tells an executable from a library, since a
# position-independent executable is ET_DYN like any shared library.
elf() { # $1: clang's target. $2: the output directory.
    local target=$1 out=$2
    local objects="$work/$out"
    mkdir -p "$objects" "$out"
    local cc=("$bin/clang.exe" --target="$target" -fuse-ld=lld -nostdlib -fPIC -O1)
    "${cc[@]}" -shared -Wl,-soname,libdep.so -Wl,--version-script=dep.map dep.c -o "$objects/libdep.so"
    "${cc[@]}" -shared -Wl,-soname,libfixture.so -Wl,-rpath,'$ORIGIN/lib' -Wl,--version-script=fixture.map elf.c \
        -L"$objects" -ldep -o "$objects/libfixture.so"
    "${cc[@]}" -shared -Wl,-soname,libfixtureRpath.so -Wl,--disable-new-dtags -Wl,-rpath,'$ORIGIN' \
        -Wl,--version-script=fixture.map elf.c -L"$objects" -ldep -o "$objects/libfixtureRpath.so"
    "${cc[@]}" -pie -Wl,-e,entry entry.c -L"$objects" -ldep -o "$objects/executable"
    cp "$objects/libdep.so" "$objects/libfixture.so" "$objects/libfixtureRpath.so" "$objects/executable" "$out/"
}
elf x86_64-linux-gnu elfX64
elf aarch64-linux-gnu elfArm64

# A statically linked executable: no SHT_DYNAMIC section, so none of the dynamic-only fields. forge itself
# links glibc dynamically on Linux (libclang cannot be loaded into a static binary), so this is the only
# static file the tests read.
mkdir -p elfStatic
"$bin/clang.exe" --target=x86_64-linux-gnu -fuse-ld=lld -nostdlib -static -O1 -Wl,-e,entry static.c -o elfStatic/executable

# The GNU fixtures need a real glibc, so they are built in WSL here; makeGnu.sh runs the same commands
# on any Linux machine.
if ! command -v wsl.exe >/dev/null 2>&1; then
    echo "error: wsl.exe not found; run makeGnu.sh on a Linux machine to rebuild the GNU fixtures" >&2
    exit 1
fi
wsl.exe --cd "$(cygpath -w "$PWD")" --exec bash makeGnu.sh

rm -rf "$work"
echo "fixtures written: peX64, peArm64 (lld-link), peMsvc (link.exe at $link), elfX64, elfArm64, elfStatic (lld), elfGnu (gcc)" >&2
