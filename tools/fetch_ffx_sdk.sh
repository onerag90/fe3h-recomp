#!/bin/bash
# AMD's FSR 3 / FSR 4 upscaler DLL (amd_fidelityfx_upscaler_vk.dll, runtime/nvn/vulkan/upscale.c, upscaling.md) from
# AMD's FidelityFX SDK, into third_party/FidelityFX-SDK - not part of this repository (the API headers the code is
# built with are: third_party/fidelityfx, MIT). The DLL is AMD's, under AMD's FSR SDK licence: this asks you to accept
# it first (or pass --accept-amd-license). The next `make` copies the DLL next to the exe.
# Fetched with git at a pinned commit of AMD's repository (git checks every file against it).
set -euo pipefail
export MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'  # (MSYS2 / Git Bash: keep the /paths below for git as they are)
REPO=https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK
TAG=v2.4.0
COMMIT=7539ae8b6568ad29ed78a753404351daf3b5cca7
DEST=third_party/FidelityFX-SDK
LICENSE=/Kits/FidelityFX/docs/license.md
FILES=("$LICENSE" /Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll)
if [ "$#" -gt 1 ] || { [ "$#" -eq 1 ] && [ "$1" != --accept-amd-license ]; }; then
    echo 'Usage: fetch_ffx_sdk.sh [--accept-amd-license]' >&2
    exit 1
fi

cd -P -- "$(dirname "$0")/.."
mkdir -p build
build_dir=$(cd build && pwd -P)
scratch=$(mktemp -d "$build_dir/ffx-sdk-dl.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
git clone -q --depth 1 --branch "$TAG" --filter=blob:none --sparse --no-checkout "$REPO" "$scratch"
[ "$(git -C "$scratch" rev-parse HEAD)" = "$COMMIT" ] || { echo "$REPO $TAG is not commit $COMMIT any more: not used"; exit 1; }
git -C "$scratch" sparse-checkout set --no-cone "$LICENSE"
git -C "$scratch" checkout -q "$COMMIT"
if [ "$#" -eq 0 ]; then
    ${PAGER:-less} "$scratch$LICENSE" || cat "$scratch$LICENSE"
    echo
    echo "That is AMD's licence for the FidelityFX SDK's DLLs (also in $scratch$LICENSE)."
    if ! read -r -p "Type yes to accept it and download AMD's upscaler DLL: " answer || [ "$answer" != yes ]; then
        echo 'Not accepted: no runtime installed.'
        exit 1
    fi
fi
git -C "$scratch" sparse-checkout set --no-cone "${FILES[@]}"
git -C "$scratch" checkout -q "$COMMIT"
echo "AMD FidelityFX SDK $TAG ($COMMIT), licence accepted $(date -u +%Y-%m-%d)" > "$scratch/ACCEPTED.txt"
for path in "${FILES[@]}"; do
    f=${path#/}
    mkdir -p "$DEST/$(dirname "$f")"
    mv -f -- "$scratch/$f" "$DEST/$f"
done
mv -f -- "$scratch/ACCEPTED.txt" "$DEST/ACCEPTED.txt"
echo "$DEST: AMD's upscaler DLL from FidelityFX SDK $TAG. The next make copies it next to the exe."
