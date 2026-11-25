#!/bin/bash
# Fetch the Windows XeSS Super Resolution runtime and notices after accepting Intel's licence.
set -euo pipefail
cd "$(dirname "$0")/.."
base=https://raw.githubusercontent.com/intel/xess/8fe81bdbbaf00b3c1b733fd0d830c333dc84e6f0
dest=third_party/XeSS-SDK
accept=${1:-}
if [ "$#" -gt 1 ] || { [ -n "$accept" ] && [ "$accept" != --accept-intel-license ]; }; then
    echo "Usage: $0 [--accept-intel-license]" >&2
    exit 2
fi
mkdir -p build
tmp=$(mktemp -d build/xess-sdk.XXXXXX)
trap 'rm -rf -- "$tmp"' EXIT

fetch() {
    local path=$1 out=$2 bytes=$3 sha=$4
    curl -fsSL --max-filesize "$bytes" "$base/$path" -o "$tmp/$out"
    [ "$(wc -c < "$tmp/$out")" -eq "$bytes" ] || { echo "Wrong size for $path" >&2; exit 1; }
    printf '%s  %s\n' "$sha" "$tmp/$out" | sha256sum -c -
}

fetch LICENSE.txt intel_xess_license.txt 4194 784be42c39a4a4d03cf85d88e15e59d75828fca773ce45b8dbfffbd7eaf208df
if [ "$accept" != --accept-intel-license ]; then
    ${PAGER:-cat} "$tmp/intel_xess_license.txt"
    printf '\nType yes to accept Intel’s licence and download XeSS Super Resolution: '
    read -r answer || answer=
    if [ "$answer" != yes ]; then
        echo "Licence declined. XeSS was not downloaded."
        exit 1
    fi
fi
fetch third-party-programs.txt intel_xess_third_party.txt 35788 e8d8899dbfc4de0e8ca25560be9358e03c1405d7c956d20a1838c3c709b9b51c
fetch bin/libxess.dll libxess.dll 77795704 251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7

mkdir -p "$dest"
mv -f "$tmp/intel_xess_license.txt" "$tmp/intel_xess_third_party.txt" "$dest/"
mv -f "$tmp/libxess.dll" "$dest/"
echo "Intel XeSS SDK v3.0.2 runtime is ready. Run make xess-files in UCRT64 to place it next to the executable."
