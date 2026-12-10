#!/usr/bin/env bash
# For a Windows machine with no Visual Studio: downloads the MSVC C/C++ runtime and standard library
# and the Windows SDK headers and x64 libraries that clang-cl and lld-link from the pinned LLVM need
# (forge.h's msvcToolsVersion and windowsSdkVersion), and unpacks them, laid out as clang's /winsysroot
# expects, into the per-user toolchain cache: %LOCALAPPDATA%\toolchains\msvc-<msvcToolsVersion>, where
# build.sh and forge look. The location is fixed so every tool finds it; the script names it and asks
# before downloading (--yes answers for a script). Does nothing when the files are already there, when
# Visual Studio or a Windows SDK is installed (unless --force: a machine that builds with the pinned
# standard library rather than its own, so a header the pinned one does not include fails there too), or
# on Linux. The files are Microsoft's, from the Visual Studio 2022 17.14 release manifest, and their use
# is under the Visual Studio licence terms.
set -euo pipefail
cd "$(dirname "$0")"

version=14.44.35207
sdk=10.0.26100.0
if [ -f forge.h ]; then
    pinned="$(sed -n 's/.*msvcToolsVersion = "\([0-9.]*\)".*/\1/p' forge.h) $(sed -n 's/.*windowsSdkVersion = "\([0-9.]*\)".*/\1/p' forge.h)"
    if [ "$pinned" != "$version $sdk" ]; then
        echo "error: forge.h pins MSVC and SDK $pinned, but this script holds the downloads of $version $sdk only" >&2
        exit 1
    fi
fi
yes=0
force=0
for arg in "$@"; do
    case "$arg" in
    --yes) yes=1 ;;
    --force) force=1 ;;
    *)
        echo "usage: bash fetchMsvc.sh [--yes] [--force]" >&2
        exit 1
        ;;
    esac
done

case "$(uname -s)" in
MINGW* | MSYS*) ;;
*)
    echo "fetchMsvc.sh: nothing to fetch on this platform" >&2
    exit 0
    ;;
esac
if [ -z "${LOCALAPPDATA:-}" ]; then
    echo "error: LOCALAPPDATA is not set" >&2
    exit 1
fi
toolchains="$(cygpath -u "$LOCALAPPDATA")/toolchains"
target="$toolchains/msvc-$version"
vc="VC/Tools/MSVC/$version"
kit="Windows Kits/10"
# One file from each package group; all present means an earlier run finished (the unpack is moved
# into place whole, below).
required=("$vc/include/vcruntime.h" "$vc/lib/x64/libcmt.lib" "$vc/lib/x64/delayimp.lib" "$kit/Include/$sdk/ucrt/stdio.h"
    "$kit/Include/$sdk/um/Windows.h" "$kit/Include/$sdk/shared/winapifamily.h" "$kit/Lib/$sdk/ucrt/x64/libucrt.lib"
    "$kit/Lib/$sdk/um/x64/kernel32.Lib")
present=1
for file in "${required[@]}"; do
    [ -f "$target/$file" ] || present=0
done
if [ "$present" -eq 1 ]; then
    echo "MSVC $version and Windows SDK $sdk are already in $target" >&2
    exit 0
fi
# What clang-cl finds by itself: a developer prompt's variables, a Visual Studio install, a Windows SDK.
installed=""
if [ -n "${VCToolsInstallDir:-}" ] || [ -n "${INCLUDE:-}" ]; then installed="a developer prompt's environment"; fi
for place in "/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe" "/c/Program Files (x86)/Windows Kits/10/Include"; do
    if [ -z "$installed" ] && [ -e "$place" ]; then installed="$place"; fi
done
if [ -n "$installed" ] && [ "$force" -eq 0 ]; then
    echo "fetchMsvc.sh: found $installed; nothing fetched" >&2
    exit 0
fi

# sha256, size in bytes and URL of each download, as the manifest gives them (2026-12-05): three MSVC
# packages (.vsix), eight Windows SDK installers (.msi) and the cabinets those installers name.
downloads=(
    "852382a9aa73502b7849c1bcadfb603ba7175c4e8b60e6aba03c7de711d4ece5 2128977 https://download.visualstudio.microsoft.com/download/pr/c610cd8c-801b-44b8-a80a-82cc382aeb43/852382a9aa73502b7849c1bcadfb603ba7175c4e8b60e6aba03c7de711d4ece5/Microsoft.VC.14.44.17.14.CRT.Headers.base.vsix"
    "9135b03c0df53c7a0aa9bef7230a1c2ff4263a0ee7baa7e419d034f484f6bb56 28032384 https://download.visualstudio.microsoft.com/download/pr/67cf767c-5e71-47c2-a54a-cd5631e28942/9135b03c0df53c7a0aa9bef7230a1c2ff4263a0ee7baa7e419d034f484f6bb56/Microsoft.VC.14.44.17.14.CRT.x64.Store.base.vsix"
    "f01f701a7bcd9587a340898c851424f6a52bb913a70c185ff0d5bf0288c5831a 51521199 https://download.visualstudio.microsoft.com/download/pr/67cf767c-5e71-47c2-a54a-cd5631e28942/f01f701a7bcd9587a340898c851424f6a52bb913a70c185ff0d5bf0288c5831a/Microsoft.VC.14.44.17.14.CRT.x64.Desktop.base.vsix"
    "73da9b2dba27bdcc4dc3edb93c6d3b2d9105507628a941e4566f9d7fd68a9d85 230446 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/05047a45609f311645eebcac2739fc4c.cab"
    "1ce4cd97ce82e7b00882deb7b0e1e57399ec6f432ed08d84ae3caca1945aeccd 103865 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/07a57cdb41ba28cced14005f087267be.cab"
    "e748753d8a519dab087464334f029faead4529ae76e6a83bf9bcf19b551b5321 390633 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/13d68b8a7b6678a368e2d13ff4027521.cab"
    "9b49efdb7fe24454098c42ed8547fd64a0aa6962619e804aee4569056603317b 667037 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/16ab2ea2187acffa6435e334796c8c89.cab"
    "e1b42d05fb550f843ef12767dacea7e4c1056de690202cf645d28b5b1ffdb352 9232917 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/2e876dd22fa5e6785f137e3422dd50ec.cab"
    "a3f558196dced66916937dd4011780ebf066027a29e2263750b205e550be6dfa 218203 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/463ad1b0783ebda908fd6c16a4abfe93.cab"
    "10f4d14676576f731cd9841be48b7dd1a468f087399c84da22fcf4d011aa35aa 26751 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/4fe4c8b88812f5339018c0eef95acdb9.cab"
    "5af04452d9edf7222379c4e4c921c8fb5b44432768ee6250160b817efe151a79 16641906 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/58314d0646d7e1a25e97c902166c3155.cab"
    "a145dbce9edf79f6028bf58e67d0f9680be1c080df49a26cea0cc695f8ce8d74 15636921 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/5a22e5cde814b041749fb271547f4dd5.cab"
    "1b75f12d004a8c92616da346228a695bfc9b60fa9dde41b70b34827dbdf8f133 26135595 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/6ee7bbee8435130a869cf971694fd9e2.cab"
    "b48082170e255d12da08a2ad924cbc0ad165e748bf0ff3f294760ef0f7c02499 8206855 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/766c0ffd568bbb31bf7fb6793383e24a.cab"
    "d4f4d76ef6f4c3cbe146c623ff9f0a7ee5ba42fab85b11a9736b84c5b1520d06 54998327 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/78fa3c824c2c48bd4a49ab5969adaaf7.cab"
    "73e568693e2f78aebc2aed1cf07eb2f7a241ea25ad7785d2014793cefa1cfd74 1054000 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/7afc7b670accd8e3cc94cfffd516f5cb.cab"
    "651a4af712b84feb5ed1e6d49e2e5e7ab24cc4e1395922840a950c21a90dcd7b 5798683 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/8125ee239710f33ea485965f76fae646.cab"
    "a1f598e2d2f3a88dfa26670c3b401eff22c07e1463ad7f4243e33dd47e149940 678853 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/96076045170fe5db6d5dcf14b6f6688e.cab"
    "34d30c0dd185017dda4f1442bd0a67233feccabe733d9270f0a00e70fc4a497b 589824 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/Universal%20CRT%20Headers%20Libraries%20and%20Sources-x86_en-us.msi"
    "86b2ff056ac52d45cf66bed5989ec4093a495c3ff57de6bbf196ec44d93cbee0 450560 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/Windows%20SDK%20Desktop%20Headers%20x64-x86_en-us.msi"
    "a5eb35e4e836294000a72d92d18bb974de35441b1ba6ef6ff3e6a35fb39c702f 790528 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/Windows%20SDK%20Desktop%20Headers%20x86-x86_en-us.msi"
    "07b8711bd09a5d393b44acd893c5a4fb22fb5b209b537fe955d9e4eaa78e1cb5 528384 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/Windows%20SDK%20Desktop%20Libs%20x64-x86_en-us.msi"
    "32592494e62b3dea15a0f1a66084dc2a3b06cb1ad06b9bcb3af2f8b3f69151da 495616 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/Windows%20SDK%20OnecoreUap%20Headers%20x86-x86_en-us.msi"
    "000706c5007e2427b9b1b6ced1fa21851e17ee53434bdb9897aa46565d172eed 471040 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/Windows%20SDK%20for%20Windows%20Store%20Apps%20Headers%20OnecoreUap-x86_en-us.msi"
    "f03974f3b8ab3539b7242a8b97b2b75faf777685eb507c0bf26b5e45638e65e1 1064960 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/Windows%20SDK%20for%20Windows%20Store%20Apps%20Headers-x86_en-us.msi"
    "6e178ba010e8217ec34bedd636190e2b1eacc17c49029989a447b1a1cbc7ac72 528384 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/Windows%20SDK%20for%20Windows%20Store%20Apps%20Libs-x86_en-us.msi"
    "16b0e2c193ca1f6ec10659081b492af23188c5389a167f5dd516e8d5190ef7b1 27745069 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/a1e2a83aa8a71c48c742eeaff6e71928.cab"
    "9055eb364ff4d90354454c5a1e2f174aebb37a8710d79bbee90921071be38588 157078 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/b2f03f34ff83ec013b9e45c7cd8e8a73.cab"
    "1cc6dbdbd3635ca74e4397303bb8a4a43f26489626c8e4ff158b5a8f8faa9c05 609502 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/beb5360d2daaa3167dea7ad16c28f996.cab"
    "ef6463de6a8620229c66a6d31437cdf881efc6e4862a1f9da0976268e4e89436 4969229 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/c0aa6d435b0851bf34365aadabd0c20f.cab"
    "974ff1a4a295a18de7f1e17f86ee8fbd0ee2873370a71ce560e221814e6121ab 47095 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/d1de88680a8e53fe75e01e94dc0ed767.cab"
    "ac61c185604455e0b9ca383ffb934166ae7d31d995f8612ad5f19b9309db2ba7 42168 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/d95da93904819b1f7e68adb98b49a9c7.cab"
    "6dd0a318402f912c017f6916c33db4eb82d508b718e30e1ae23987d5db1b6a12 7367057 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/e10768bb6e9d0ea730280336b697da66.cab"
    "7981480b62cab7b75f8827cc92e4a53ecb39fe2abbde30fd76ac24a7f80c4bb6 922291 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/e89e3dcbb016928c7e426238337d69eb.cab"
    "3486309241c13db31e35815c7ee4c594cefe677d3b0dad74f27ad8754339db38 42314 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/eca0aa33de85194cd50ed6e0aae0156f.cab"
    "ea067294bf3e4a9ec59520831235a74897210d70ed892f2c5bcf24e2cca6ad8a 1247366 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/f2e05dfd38ed343d3de77209cf3ecdae.cab"
    "e5254718441412b551fc53efb164dce9e8d0ed9eed356e22d02482d6bb786513 7284850 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/f9b24c8280986c0683fbceca5326d806.cab"
    "010e8f95a24715732467bb1d4f1c5450fa1b6d38b9a69dc6059655078fdc5d00 19297 https://download.visualstudio.microsoft.com/download/pr/8d9439fc-b60d-44e9-88b6-bae33b111f88/Win11Sdk/Sept2026Servicing26100/WindowsSDK261009457/Installers/f9ff50431335056fb4fbac05b8268204.cab"
)
size=0
for entry in "${downloads[@]}"; do
    read -r _ bytes _ <<<"$entry"
    size=$((size + bytes))
done
# Measured on Windows 11 (2026-12-05): bytes on disk before the unused parts are removed below; the
# size printed at the end is what is kept.
unpacked=1300000000

staging="$toolchains/downloads/msvc-$version"
mkdir -p "$staging"
free="$(df -B1 --output=avail "$staging" | tail -1 | tr -d ' ')"
needed=$((size + unpacked))
if [ "$free" -lt "$needed" ]; then
    echo "error: $free B free in $staging; the download and unpacking need $needed B" >&2
    exit 1
fi
echo "No Visual Studio or Windows SDK found. clang-cl needs Microsoft's C/C++ runtime and Windows SDK" >&2
echo "headers and libraries: MSVC $version and Windows SDK $sdk, $size B from" >&2
echo "download.visualstudio.microsoft.com, under the Visual Studio licence terms, unpacked into" >&2
echo "  $(cygpath -w "$target")" >&2
if [ "$yes" -eq 0 ]; then
    if [ ! -t 0 ]; then
        echo "error: not a terminal, so nobody can be asked; pass --yes to download" >&2
        exit 1
    fi
    read -r -p "Download and unpack there? [y/N] " answer
    case "$answer" in
    y | Y | yes) ;;
    *)
        echo "nothing fetched" >&2
        exit 1
        ;;
    esac
fi

for entry in "${downloads[@]}"; do
    read -r sha256 _ url <<<"$entry"
    name="${url##*/}"
    name="${name//%20/ }"
    if ! echo "$sha256  $staging/$name" | sha256sum -c - >/dev/null 2>&1; then
        echo "downloading $name" >&2
        curl -fsSL --retry 3 -o "$staging/$name" "$url"
        echo "$sha256  $staging/$name" | sha256sum -c - >/dev/null
    fi
done

# Unpacked beside the target and renamed into place at the end, so a stopped run never looks complete.
partial="$target.partial"
rm -rf "$partial"
mkdir -p "$partial"
# Git Bash rewrites arguments that look like paths, including msiexec's /a; both tools must see them as written.
export MSYS2_ARG_CONV_EXCL="*"
echo "unpacking into $target" >&2
for package in "$staging"/*.vsix; do
    # A .vsix is a zip, which Windows' own tar reads and Git Bash's does not.
    "$(cygpath -u "$SYSTEMROOT")/System32/tar.exe" -xf "$(cygpath -w "$package")" -C "$(cygpath -w "$partial")" --strip-components=1 "Contents/*"
done
for package in "$staging"/*.msi; do
    # An administrative install only copies the files out (no elevation, nothing registered); the
    # cabinets are read from beside the installer.
    msiexec /a "$(cygpath -w "$package")" /qn "TARGETDIR=$(cygpath -w "$partial")"
done
# Not used by an x64 desktop build: other architectures, Store and enclave variants, sources, tools,
# C++/WinRT projections, and the installers' own copies.
rm -rf "$partial"/*.msi "$partial/VC/Auxiliary" "$partial/VC/Tools/MSVC/$version/crt" "$partial/$vc/lib/x64/store" \
    "$partial/$vc/lib/x64/uwp" "$partial/$vc/lib/x64/enclave" "$partial/$kit/bin" "$partial/$kit/Catalogs" \
    "$partial/$kit/DesignTime" "$partial/$kit/Source" "$partial/$kit/Include/$sdk/cppwinrt" "$partial/$kit/Lib/$sdk/ucrt_enclave"
for arch in arm arm64 x86; do
    rm -rf "$partial/$kit/Lib/$sdk/ucrt/$arch" "$partial/$kit/Lib/$sdk/um/$arch"
done
missing=()
for file in "${required[@]}"; do
    [ -f "$partial/$file" ] || missing+=("$file")
done
if [ "${#missing[@]}" -gt 0 ]; then
    echo "error: missing after unpacking: ${missing[*]}" >&2
    exit 1
fi
rm -rf "$target"
mv "$partial" "$target"
rm -rf "$staging"
echo "kept size: $(du -sb "$target" | cut -f1) B" >&2
echo "MSVC $version and Windows SDK $sdk are ready in $target" >&2
