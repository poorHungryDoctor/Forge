#!/usr/bin/env bash
# The ELF fixtures built by the GNU toolchain against a real glibc, so their version requirements are
# real (the lld fixtures beside them carry only versions this repository's own scripts invent).
# make.sh runs this through WSL; on a Linux machine, run it directly. Needs gcc and GNU ld.
set -euo pipefail
cd "$(dirname "$0")"

mkdir -p elfGnu
gcc -O1 -shared -fPIC -Wl,-soname,libglibcFixture.so -o elfGnu/libglibcFixture.so glibc.c
gcc -O1 -o elfGnu/executable exe.c
gcc -O1 -no-pie -o elfGnu/noPieExecutable exe.c
echo "fixtures written: elfGnu (gcc $(gcc -dumpversion), $(ld --version | head -1), $(ldd --version | head -1))" >&2
