#!/bin/bash
# AMD's FSR 3 / FSR 4 upscaler DLL (amd_fidelityfx_upscaler_vk.dll, runtime/nvn/vulkan/upscale.c, upscaling.md) from
# AMD's FidelityFX SDK, into third_party/FidelityFX-SDK - not part of this repository (the API headers the code is
# built with are: third_party/fidelityfx, MIT). The DLL is AMD's, under AMD's FSR SDK licence: this asks you to accept
# it first (or pass --accept-amd-license). The next `make` copies the DLL next to the exe.
# Fetched with git at a pinned commit of AMD's repository (git checks every file against it).
set -euo pipefail
export MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'  # (MSYS2 / Git Bash: keep the /paths below for git as they are)
cd "$(dirname "$0")/.."
REPO=https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK
TAG=v2.4.0
COMMIT=7539ae8b6568ad29ed78a753404351daf3b5cca7
DEST=third_party/FidelityFX-SDK
LICENSE=/Kits/FidelityFX/docs/license.md
FILES=("$LICENSE" /Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll)
ACCEPT=0
[ "${1:-}" = --accept-amd-license ] && ACCEPT=1

TMP=build/ffx-sdk-dl
rm -rf "$TMP"
mkdir -p build
git clone -q --depth 1 --branch "$TAG" --filter=blob:none --sparse --no-checkout "$REPO" "$TMP"
[ "$(git -C "$TMP" rev-parse HEAD)" = "$COMMIT" ] || { echo "$REPO $TAG is not commit $COMMIT any more: not used"; exit 1; }
git -C "$TMP" sparse-checkout set --no-cone "$LICENSE"
git -C "$TMP" checkout -q "$COMMIT"
if [ $ACCEPT = 0 ]; then
    ${PAGER:-less} "$TMP$LICENSE" || cat "$TMP$LICENSE"
    echo
    echo "That is AMD's licence for the FidelityFX SDK's DLLs (also in $TMP$LICENSE)."
    read -r -p "Type yes to accept it and download AMD's upscaler DLL: " a
    [ "$a" = yes ] || { echo "Not accepted: nothing downloaded."; rm -rf "$TMP"; exit 1; }
fi
git -C "$TMP" sparse-checkout set --no-cone "${FILES[@]}"
git -C "$TMP" checkout -q "$COMMIT"
rm -rf "$DEST" && mkdir -p "$DEST"
for f in "${FILES[@]}"; do f=${f#/}; mkdir -p "$DEST/$(dirname "$f")"; cp "$TMP/$f" "$DEST/$f"; done
echo "AMD FidelityFX SDK $TAG ($COMMIT), licence accepted $(date -u +%Y-%m-%d)" > "$DEST/ACCEPTED.txt"
rm -rf "$TMP"
echo "$DEST: AMD's upscaler DLL from FidelityFX SDK $TAG. The next make copies it next to the exe."
