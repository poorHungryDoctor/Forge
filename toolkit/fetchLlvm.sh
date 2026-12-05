#!/usr/bin/env bash
# Downloads the LLVM release forge pins (forge.h's clangFormatVersion) and unpacks the tools forge and
# the owner's other C/C++ builds use into the per-user toolchain cache:
# %LOCALAPPDATA%\toolchains\llvm-<version> on Windows (uname -s MINGW*/MSYS*),
# ${XDG_CACHE_HOME:-$HOME/.cache}/toolchains/llvm-<version> on Linux; where build.sh and forge look
# first. Checks free disk space before the download and the archive's sha256
# after it. Does nothing when the tools are already there. Used by CI and on a new machine.
set -euo pipefail
cd "$(dirname "$0")"

version=23.1.1
if [ -f forge.h ]; then
    pinned="$(sed -n 's/.*clangFormatVersion = "\([0-9.]*\)".*/\1/p' forge.h)"
    if [ "$pinned" != "$version" ]; then
        echo "error: forge.h pins LLVM $pinned, but this script holds the archive details of $version only" >&2
        exit 1
    fi
fi
formatOnly=0
if [ "$#" -eq 1 ] && [ "$1" = --format-only ]; then
    formatOnly=1
elif [ "$#" -ne 0 ]; then
    echo "usage: bash fetchLlvm.sh [--format-only]" >&2
    exit 1
fi

case "$(uname -s)" in
MINGW* | MSYS*) platform=windows ;;
*) platform=linux ;;
esac

if [ "$platform" = windows ]; then
    archive="clang+llvm-$version-x86_64-pc-windows-msvc.tar.xz"
    # Size and sha256 as GitHub's release asset digest gives them; the unpacked size is that of the
    # members below.
    size=901304424
    sha256=c54ac8146b420fe72e11e6fdd56498d6818011ad23267196b6ab37b5ac9264c3
    unpacked=693174511
    # clang.exe and its copies (clang-cl, clang++, clang-cpp) are 113 MB each, and the whole archive
    # unpacks to 4.3 GB, so only the tools those builds run are unpacked, with clang's own headers
    # and runtimes, and libclang (89 MB) with its C headers (14 files, 289 KB) for forge keys (keys
    # design, "Cost"). clang-query (37 MB), llvm-cov (5.7 MB) and llvm-profdata (6.6 MB) are for
    # the owner's other builds (AST matching, source-based coverage), so they share this one set.
    # libomp.dll (869 KB) and its import library libomp.lib (190 KB) are the OpenMP runtime
    # clang-cl /openmp emits calls into; Windows' own vcomp140.dll has a different ABI. Without
    # them the link finds the MSVC sysroot's libomp.lib, which imports libomp140.x86_64.dll, a DLL
    # only Visual Studio ships: the binary links and exits 127 at start (seen 2026-12-05). A build
    # links this libomp.lib by its full path. omp.h is in lib/clang already.
    members=(bin/clang-cl.exe bin/clang.exe bin/clang-format.exe bin/clang-tidy.exe bin/clangd.exe bin/lld-link.exe
        bin/ld.lld.exe bin/llvm-readobj.exe bin/libclang.dll bin/clang-query.exe bin/llvm-cov.exe bin/llvm-profdata.exe
        bin/libomp.dll lib/libomp.lib)
    directories=("lib/clang/${version%%.*}" include/clang-c)

    if [ -z "${LOCALAPPDATA:-}" ]; then
        echo "error: LOCALAPPDATA is not set" >&2
        exit 1
    fi
    toolchains="$(cygpath -u "$LOCALAPPDATA")/toolchains"
else
    archive="LLVM-$version-Linux-X64.tar.xz"
    # Size and sha256 as GitHub's release asset digest gives them; the top directory inside the
    # archive is LLVM-$version-Linux-X64/.
    size=2014958380
    sha256=832aeb58d105de1cabc7b982dd2c65de0610f7377df48ae8fc2dd8e97420a15c
    # Measured: du -sb of the members below after unpacking on the ubuntu-24.04 runner
    # (2026-10-28), plus the sizes in the archive of clang-query (77 MB), llvm-cov (8.7 MB) and
    # llvm-profdata (11 MB), added 2026-12-04; the size printed after unpacking shows when the
    # members change. Those three need only the libraries clang-format needs (libz, libstdc++, glibc).
    unpacked=1231032089
    # The archive holds symlinks (seen: bin/nvptx-arch -> offload-arch); clang, clang++ and ld.lld may
    # be links too, so both a link's own name and the real file it can point to are listed, and every
    # name is checked to resolve to a file, not a dangling link, after unpacking.
    tools=(clang clang++ clang-23 clang-format clang-tidy clangd lld ld.lld llvm-readobj llvm-readelf clang-query llvm-cov
        llvm-profdata)
    # libclang.so and libclang.so.23.1 are links to this file, which forge opens by its full name; it
    # is not executable (mode 644 in the archive), so it is checked with -f, not -x.
    library="lib/libclang.so.$version"
    members=("${tools[@]/#/bin/}" "$library")
    directories=("lib/clang/${version%%.*}" include/clang-c)

    toolchains="${XDG_CACHE_HOME:-$HOME/.cache}/toolchains"
fi
target="$toolchains/llvm-$version"
if [ "$formatOnly" -eq 1 ]; then
    directories=()
    if [ "$platform" = windows ]; then members=(bin/clang-format.exe); else members=(bin/clang-format); fi
fi
# A member is present: a file on Windows; on Linux an executable (resolving a symlink to a real
# file), except libclang, which is a plain file.
memberPresent() {
    if [ "$platform" = windows ] || [ "$1" = "${library:-}" ]; then
        [ -f "$target/$1" ]
    else
        [ -x "$target/$1" ]
    fi
}
present=1
for member in "${members[@]}"; do
    memberPresent "$member" || present=0
done
if [ "$formatOnly" -eq 1 ] && [ "$present" -eq 1 ]; then
    "$target/${members[0]}" --version | grep -Eq "version ${version//./\\.}([^0-9.]|$)" || present=0
fi
for directory in "${directories[@]}"; do
    [ -d "$target/$directory" ] || present=0
done
if [ "$present" -eq 1 ]; then
    echo "LLVM $version is already in $target" >&2
    exit 0
fi

downloads="$toolchains/downloads"
mkdir -p "$downloads"
free="$(df -B1 --output=avail "$downloads" | tail -1 | tr -d ' ')"
needed=$((size + unpacked)) # the archive and the unpacked tools exist together until the archive is deleted
if [ "$free" -lt "$needed" ]; then
    echo "error: $free B free in $downloads; the download and unpacking need $needed B" >&2
    exit 1
fi

url="https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/$archive"
echo "downloading $url ($size B)" >&2
curl -fL --retry 3 -o "$downloads/$archive" "$url"
echo "$sha256  $downloads/$archive" | sha256sum -c - >&2
echo "unpacking into $target" >&2
mkdir -p "$target"
patterns=("${members[@]/#/*/}")
for directory in "${directories[@]}"; do
    patterns+=("*/$directory/*")
done
tar -xJf "$downloads/$archive" -C "$target" --strip-components=1 --wildcards "${patterns[@]}"
rm "$downloads/$archive"

if [ "$platform" = linux ]; then
    echo "unpacked size: $(du -sb "$target" | cut -f1) B" >&2
    dangling=()
    for member in "${members[@]}"; do
        memberPresent "$member" || dangling+=("$member")
    done
    if [ "${#dangling[@]}" -gt 0 ]; then
        echo "error: dangling or missing after unpacking: ${dangling[*]}" >&2
        exit 1
    fi
fi
echo "LLVM $version is ready in $target" >&2
