#!/bin/bash
# NVIDIA's DLSS SDK, for building NVIDIA DLSS in (runtime/nvn/vulkan/upscale.c, upscaling.md): its headers, its static
# library (nvsdk_ngx_d.lib) and DLSS's runtime (nvngx_dlss.dll), into third_party/DLSS - not part of this repository.
# They are NVIDIA's, under NVIDIA's licence (the NVIDIA RTX SDKs licence): this asks you to accept it first (or pass
# --accept-nvidia-license). The next `make` builds fe3h-dlss.dll (runtime/dlss/) and copies it and nvngx_dlss.dll next
# to the exe. Builds made with it are for you: don't share or post them. Releases (make dist) never include DLSS: players
# get it with the menu's Get NVIDIA DLSS (runtime/addons.c), which fetches the same pinned files.
# Fetched with git at a pinned commit of NVIDIA's repository (git checks every file against it).
set -euo pipefail
export MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'  # (MSYS2 / Git Bash: keep the /paths below for git as they are)
cd "$(dirname "$0")/.."
REPO=https://github.com/NVIDIA/DLSS
TAG=v310.9.16
COMMIT=9981c6350dc58c0ce21f024fd65e31e851c31689
DEST=third_party/DLSS
FILES=(/LICENSE.txt /include/ /lib/Windows_x86_64/x64/nvsdk_ngx_d.lib /lib/Windows_x86_64/rel/nvngx_dlss.dll)
ACCEPT=0
[ "${1:-}" = --accept-nvidia-license ] && ACCEPT=1

TMP=build/dlss-sdk-dl
rm -rf "$TMP"
mkdir -p build
git clone -q --depth 1 --branch "$TAG" --filter=blob:none --sparse --no-checkout "$REPO" "$TMP"
[ "$(git -C "$TMP" rev-parse HEAD)" = "$COMMIT" ] || { echo "$REPO $TAG is not commit $COMMIT any more: not used"; exit 1; }
git -C "$TMP" sparse-checkout set --no-cone /LICENSE.txt
git -C "$TMP" checkout -q "$COMMIT"
if [ $ACCEPT = 0 ]; then
    ${PAGER:-less} "$TMP/LICENSE.txt" || cat "$TMP/LICENSE.txt"
    echo
    echo "That is NVIDIA's licence for the DLSS SDK (also in $TMP/LICENSE.txt)."
    read -r -p "Type yes to accept it and download the SDK: " a
    [ "$a" = yes ] || { echo "Not accepted: nothing downloaded."; rm -rf "$TMP"; exit 1; }
fi
git -C "$TMP" sparse-checkout set --no-cone "${FILES[@]}"
git -C "$TMP" checkout -q "$COMMIT"
rm -rf "$DEST" && mkdir -p "$DEST"
for f in "${FILES[@]}"; do f=${f#/}; f=${f%/}; mkdir -p "$DEST/$(dirname "$f")"; cp -R "$TMP/$f" "$DEST/$f"; done
echo "NVIDIA DLSS SDK $TAG ($COMMIT), licence accepted $(date -u +%Y-%m-%d)" > "$DEST/ACCEPTED.txt"
rm -rf "$TMP"
echo "$DEST: NVIDIA DLSS SDK $TAG. The next make builds fe3h-dlss.dll (DLSS=0: not). Don't share builds made with it."
