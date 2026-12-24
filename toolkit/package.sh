#!/usr/bin/env bash
# Packs the forge that build.sh made into the archive a release ships, for the platform it runs on.
# The archive holds one folder, named as the archive is: the executable, LICENSE, THIRD-PARTY-NOTICES,
# the README.md below and, on Windows, the headers the pinned clang ships with their licences. CI
# runs it after build.sh on a tag push or workflow_dispatch (.github/workflows/build.yml); it
# builds nothing.
set -euo pipefail
case "$0" in */*) cd "${0%/*}" ;; esac
usage() {
    cat <<'EOF'
usage: bash toolkit/package.sh

Pack build/forge.exe (Windows, Git Bash) or build/forge (Linux), LICENSE, THIRD-PARTY-NOTICES, a
README and the files forge reads at run time into build/package/forge-<version>-windows-x64.zip or
build/package/forge-<version>-linux-x64.tar.xz, <version> as forge --version prints it.
Run after build.sh. Prints the archive's path on stdout.

  -h, --help   Show this help.
EOF
}
case "$#:${1:-}" in
0:) ;;
1:-h | 1:--help)
    usage
    exit 0
    ;;
*)
    usage >&2
    exit 2
    ;;
esac

# As build.sh tells the platform.
case "$OSTYPE" in
msys* | cygwin*)
    platform=windows
    executable=forge.exe
    ;;
linux*)
    platform=linux
    executable=forge
    ;;
*)
    echo "error: package.sh packs on Windows (Git Bash) and Linux, not $OSTYPE" >&2
    exit 1
    ;;
esac
if [ ! -f "build/$executable" ]; then
    echo "error: no build/$executable; run build.sh first" >&2
    exit 1
fi
version="$("build/$executable" --version)"
version="${version#forge }"
name="forge-$version-$platform-x64"
folder="build/package/$name"

# THIRD-PARTY-NOTICES holds the licences of the two works compiled into forge, english.txt's header
# and unicode.txt's licence, word for word; a file whose licence text it does not hold stops here.
notices="$(cat ../THIRD-PARTY-NOTICES)"
for file in english.txt unicode.txt; do
    if [ "$file" = english.txt ]; then
        text="$(sed -n '1,/^---$/p' english.txt | sed '$d')"
    else
        text="$(sed -n '/^UNICODE LICENSE V3$/,/^\[/p' unicode.txt | sed '$d')"
    fi
    if [ -z "$text" ] || [[ "$notices" != *"$text"* ]]; then
        echo "error: ../THIRD-PARTY-NOTICES does not hold the licence text of $file word for word" >&2
        exit 1
    fi
done

rm -rf build/package
mkdir -p "$folder"
cp "build/$executable" ../LICENSE ../THIRD-PARTY-NOTICES "$folder/"
if [ "$platform" = windows ]; then
    # What `forge similar --source` reads at run time on Windows that the executable does not hold:
    # the pinned LLVM's lib/clang/<major>/include, the folder build.sh compiled with, put beside
    # forge.exe as an LLVM has it beside clang's bin, where forge reads it when no pinned LLVM is in
    # the toolchain cache (`installedHeaderDirectories`). With the pinned LLVM hidden, `forge
    # similar --source` gave the output it gives with the LLVM only when they were there (measured).
    # Of its 322 files, 296 are clang's own (stddef.h, intrin.h, cpuid.h and the rest); 24 are
    # compiler-rt's (sanitizer/, fuzzer/, profile/, xray/) and 2 openmp's (omp.h, ompx.h). Each
    # project's LICENSE.TXT at the pinned release's tag goes beside the folder, checked by its
    # sha256. Forge on Linux reads gcc's headers in their place, so the Linux package has none.
    llvm="$(sed -n 's/.*clangFormatVersion = "\([0-9.]*\)".*/\1/p' forge.h)"
    if [ "$llvm" != 23.1.1 ]; then
        echo "error: forge.h pins LLVM $llvm, but this script and clangHeaders.sha256 hold the sha256s of 23.1.1 only" >&2
        exit 1
    fi
    resource="lib/clang/${llvm%%.*}"
    pinned="$(cygpath -u "$LOCALAPPDATA")/toolchains/llvm-$llvm/$resource/include"
    if [ ! -d "$pinned" ]; then
        echo "error: no $pinned; run fetchLlvm.sh first" >&2
        exit 1
    fi
    mkdir -p "$folder/$resource"
    cp -R "$pinned" "$folder/$resource/"
    # The toolchain cache is not checked once unpacked, and CI restores it from actions/cache, so
    # the copy is checked against clangHeaders.sha256: the sha256 of each member of
    # lib/clang/<major>/include in the pinned archive (fetchLlvm.sh checks the archive's own), and
    # no other file. Not the archive's sha256 on restore: the cache holds no archive, which
    # fetchLlvm.sh deletes once unpacked, and keeping it would cache 901 MB more. To write the list
    # for a new pin, from a cache unpacked from the archive just fetched, in a package folder:
    #     find lib/clang/<major>/include -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sed 's/ \*/  /'
    list="$PWD/clangHeaders.sha256"
    (cd "$folder" && sha256sum --quiet --strict -c "$list") >&2
    diff <(sed 's/^[0-9a-f]\{64\}  //' "$list") <(cd "$folder" && find "$resource/include" ! -type d | LC_ALL=C sort) >&2
    # <project>:<file it goes to>:<sha256 of its LICENSE.TXT at llvmorg-23.1.1>.
    for licence in clang:LICENSE.TXT:ebcd9bbf783a73d05c53ba4d586b8d5813dcdf3bbec50265860ccc885e606f47 \
        compiler-rt:compiler-rt-LICENSE.TXT:1a8f1058753f1ba890de984e48f0242a3a5c29a6a8f2ed9fd813f36985387e8d \
        openmp:openmp-LICENSE.TXT:fdad1758a9e1f9d5a81e18879b3406772115edc92c24bfa36b70c654f325e8e4; do
        IFS=: read -r project file sha256 <<<"$licence"
        curl -fsSL --retry 3 -o "$folder/$resource/$file" "https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-$llvm/$project/LICENSE.TXT"
        echo "$sha256  $folder/$resource/$file" | sha256sum -c - >&2
    done
    headers="those clang $llvm ships (stddef.h, intrin.h and the rest) in $resource/include in this folder
(the pinned LLVM's in its place when a build from source has fetched it), then those of Visual
Studio or its Build Tools (or of the INCLUDE variable). Those need Visual Studio or the Build Tools
with the C++ workload, or the files toolkit/fetchMsvc.sh fetches from a clone of forge's repository;
without them forge says so on stderr, with how many units were read without them."
    licence="The headers in $resource/include are LLVM $llvm's, each under its project's LICENSE.TXT
at that release, beside the folder: $resource/LICENSE.TXT is clang's, for all but those below;
$resource/compiler-rt-LICENSE.TXT compiler-rt's, for sanitizer/, fuzzer/, profile/ and xray/;
$resource/openmp-LICENSE.TXT openmp's, for omp.h and ompx.h."
else
    # The one copy of the glibc this build needs: package-check reads it from the README written
    # here, and fails unless it is the highest GLIBC_ symbol version forge references and every
    # "needs glibc <x.y> or newer" in forge's docs says it too.
    headers="those of the gcc and g++ on PATH. This build needs glibc 2.38 or newer."
    licence=
fi
cat >"$folder/README.md" <<EOF
# forge $version

Forge finds copied C and C++ code in any repository, without building it, and holds a set of
developer tools in one executable. This is the $platform x64 build.

## Run

Unpack the archive anywhere. At the top of a C or C++ repository, run the forge in the unpacked
folder, or put that folder on PATH:

    cd your-repository
    forge similar --source --all --text

It reads every C and C++ file, headers too, with its own preprocessor and parser, and lists the code
that was copied, best first. No compile database and no build are needed. The files are those git
lists; without git, every file below the working directory that no .gitignore names, and the run
says so. Without a compile_commands.json, each file is read with the machine's C and C++ headers:
$headers
The first line on stderr counts the units with a header not found, and a further line names what
was not found.

\`forge help\` lists every command; those that compile or format code (\`format\`, \`tidy\`, \`similar\`
without \`--source\` and others) need the pinned LLVM that a build from source fetches.

## Docs

- forge similar --source: https://github.com/poorHungryDoctor/Forge/blob/main/docs/similar.md
- Every command: https://github.com/poorHungryDoctor/Forge/blob/main/toolkit/README.md
- Building from source: https://github.com/poorHungryDoctor/Forge#getting-started

## Licence

LICENSE is forge's. THIRD-PARTY-NOTICES holds the licences of the word list and the Unicode
character data compiled into forge.
$licence
EOF

cd build/package
if [ "$platform" = windows ]; then
    # Git Bash has no zip, so .NET writes it, an entry a file, each named with / between folders as
    # APPNOTE 4.4.17 requires. Not `ZipFile.CreateFromDirectory`: in Windows PowerShell 5.1 it named
    # all 326 entries with \ (measured). package-check fails a zip with any \ in an entry name.
    zipFrom="$(cygpath -w "$PWD/$name")" zipTo="$(cygpath -w "$PWD/$name.zip")" zipName="$name" \
        powershell.exe -NoProfile -NonInteractive -Command '
        $ErrorActionPreference = "Stop"
        Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
        $from = (Get-Item -LiteralPath $env:zipFrom).FullName.TrimEnd([char]92)
        $zip = [IO.Compression.ZipFile]::Open($env:zipTo, [IO.Compression.ZipArchiveMode]::Create)
        try {
            Get-ChildItem -LiteralPath $from -Recurse -File -Force | ForEach-Object {
                $entry = $env:zipName + "/" + $_.FullName.Substring($from.Length + 1).Replace([char]92, [char]47)
                [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $_.FullName, $entry, [IO.Compression.CompressionLevel]::Optimal)
            }
        } finally { $zip.Dispose() }'
    echo "$PWD/$name.zip"
else
    tar --owner=0 --group=0 --numeric-owner -cJf "$name.tar.xz" "$name"
    echo "$PWD/$name.tar.xz"
fi
