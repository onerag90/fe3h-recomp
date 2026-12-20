#!/bin/bash
# Build native MIT-licensed AMD FSR 3.1.6 (Vulkan) as a static library on Linux.
# Fetches ONLY the MIT-licensed source files from AMD FidelityFX SDK v2.4.0 (never any signedbin DLLs)
# and compiles its HLSL compute shaders to SPIR-V with pinned Microsoft DXC (build-time tool only).
#
# Usage:
#   tools/linux/build_fsr3.sh [x86_64|aarch64] [output_lib_path]
# Default output: build/linux/fsr3/libffx_fsr3_vk.a (or $DEPS/lib/libffx_fsr3_vk.a when invoked by build_deps.sh).
set -euo pipefail
cd "$(dirname "$0")/../.."

ARCH=${1:-$(uname -m)}
OUT=${2:-$PWD/build/linux/fsr3/libffx_fsr3_vk.a}
if [ -f "$OUT" ]; then
    exit 0
fi

S=$PWD/build/linux/src
W=$PWD/build/linux/$ARCH/fsr3-build
SHIM=$PWD/tools/linux/fsr3
JOBS=$(nproc)

FFX_REPO=https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK
FFX_TAG=v2.4.0
FFX_COMMIT=7539ae8b6568ad29ed78a753404351daf3b5cca7

# Pinned v1.8.2505.1 runs on glibc 2.35+ (matches tools/linux/Containerfile Ubuntu 22.04)
DXC_URL=https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.8.2505.1/linux_dxc_2025_07_14.x86_64.tar.gz
DXC_SHA256=f2213da1fc99dc8778c8823078e16ba97c7f80f86a1d4520ab1adf4b462bc48c
DXC_FILE=linux_dxc_2025_07_14.x86_64.tar.gz

mkdir -p "$S" "$W" "$(dirname "$OUT")"

# 1. Obtain DXC (host tool to compile HLSL -> SPIR-V; not shipped in binaries or AppImages)
DXC_BIN=${DXC:-}
DXC_LIB=""
if [ -z "$DXC_BIN" ]; then
    if command -v dxc >/dev/null 2>&1; then
        DXC_BIN=$(command -v dxc)
    else
        if [ "$(uname -m)" != "x86_64" ]; then
            echo "build_fsr3: prebuilt DXC tarball is x86_64-only; install dxc or set DXC=/path/to/dxc" >&2
            exit 1
        fi
        [ -f "$S/$DXC_FILE" ] || { curl -fsSL -o "$S/$DXC_FILE.part" "$DXC_URL" && mv "$S/$DXC_FILE.part" "$S/$DXC_FILE"; }
        echo "$DXC_SHA256  $S/$DXC_FILE" | sha256sum -c --quiet
        if [ ! -f "$S/dxc-host/.ver-$DXC_SHA256" ] || [ ! -x "$S/dxc-host/bin/dxc" ]; then
            rm -rf "$S/dxc-host" && mkdir -p "$S/dxc-host"
            tar -xf "$S/$DXC_FILE" -C "$S/dxc-host"
            touch "$S/dxc-host/.ver-$DXC_SHA256"
        fi
        DXC_BIN="$S/dxc-host/bin/dxc"
        DXC_LIB="$S/dxc-host/lib"
    fi
fi

# 2. Sparse-fetch ONLY the MIT-licensed FidelityFX SDK v2.4.0 source paths (verified by pinned commit SHA)
FFX_SRC=$S/ffx-fsr3-mit-$FFX_TAG
if [ ! -f "$FFX_SRC/.ready-$FFX_COMMIT" ]; then
    rm -rf "$FFX_SRC"
    git clone -q --depth 1 --branch "$FFX_TAG" --filter=blob:none --sparse --no-checkout "$FFX_REPO" "$FFX_SRC"
    [ "$(git -C "$FFX_SRC" rev-parse HEAD)" = "$FFX_COMMIT" ] || { echo "build_fsr3: $FFX_TAG commit mismatch"; exit 1; }
    git -C "$FFX_SRC" sparse-checkout set --no-cone \
        /Kits/FidelityFX/api \
        /Kits/FidelityFX/backend/vk \
        /Kits/FidelityFX/upscalers/include \
        /Kits/FidelityFX/upscalers/fsr3 \
        /Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_resources.h
    git -C "$FFX_SRC" checkout -q "$FFX_COMMIT"
    touch "$FFX_SRC/.ready-$FFX_COMMIT"
fi

# 3. Copy the MIT sources into the build workdir and apply minimal Linux build-copy shims:
#   - ffx_provider.h: FidelityFX SDK v2.4.0 omits the closed Windows driver-override header defining ffxProviderExternal.
#   - ffx_internal_types.h: Linux has 4-byte wchar_t (vs 2-byte on Windows), so internal pipeline name buffers
#     exceed the default 512 KiB opaque context slot (requires ~838 KiB); double FFX_SDK_DEFAULT_CONTEXT_SIZE to 1 MiB.
#   - ffx_vk.cpp: findMemoryTypeIndex skips HOST_VISIBLE heaps when DEVICE_LOCAL is requested without falling back,
#     which fails on UMA GPUs (Steam Deck, APUs, Intel iGPUs, ARM SoCs, llvmpipe) where all DEVICE_LOCAL heaps are
#     also HOST_VISIBLE; keep preferring non-HOST_VISIBLE heaps while falling back when none exists.
#   - ffx_fsr3upscaler_callbacks_hlsl.h: annotate RWTexture2D declarations with their exact Vulkan storage-image
#     formats (and "unknown" for write-only rw_upscaled_output) so emitted SPIR-V matches the bound VkImageViews
#     without Undefined-Value-StorageImage-FormatMismatch-ImageView validation warnings.
rm -rf "$W/src" && mkdir -p "$W/src"
cp -R "$FFX_SRC/Kits" "$W/src/"
python3 - \
    "$W/src/Kits/FidelityFX/api/internal/ffx_provider.h" \
    "$W/src/Kits/FidelityFX/api/internal/ffx_internal_types.h" \
    "$W/src/Kits/FidelityFX/backend/vk/ffx_vk.cpp" \
    "$W/src/Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_hlsl.h" << 'PYEOF'
import sys
p = sys.argv[1]
txt = open(p, encoding="utf-8").read()
stub = """class ffxProviderExternal : public ffxProvider {
public:
    ffxProviderExternal(void* = nullptr, ffxStructType_t = 0) : ffxProvider(0, 0, "") {}
    bool Valid() const { return false; }
    ffxReturnCode_t CreateContext(ffxContext*, ffxCreateContextDescHeader*, Allocator&) override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t DestroyContext(ffxContext*, Allocator&) override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Configure(ffxContext*, const ffxConfigureDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Query(ffxContext*, ffxQueryDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
    ffxReturnCode_t Dispatch(ffxContext*, const ffxDispatchDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }
};

"""
needle = "ffxProvider* GetProvider("
assert needle in txt, "expected GetProvider declaration in ffx_provider.h"
open(p, "w", encoding="utf-8", newline="\n").write(txt.replace(needle, stub + needle, 1))

t = sys.argv[2]
ttxt = open(t, encoding="utf-8").read()
old_sz = "#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 128)"
new_sz = "#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 256)"
assert old_sz in ttxt, "expected FFX_SDK_DEFAULT_CONTEXT_SIZE in ffx_internal_types.h"
open(t, "w", encoding="utf-8", newline="\n").write(ttxt.replace(old_sz, new_sz, 1))

v = sys.argv[3]
vtxt = open(v, encoding="utf-8").read()
old_mem = (
    "            if (requestedProperties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))\n"
    "                continue;"
)
new_mem = (
    "            if (requestedProperties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {\n"
    "                if (bestCandidate == UINT32_MAX) {\n"
    "                    bestCandidate = i;\n"
    "                    outProperties = memProperties.memoryTypes[i].propertyFlags;\n"
    "                }\n"
    "                continue;\n"
    "            }"
)
assert old_mem in vtxt, "expected findMemoryTypeIndex DEVICE_LOCAL filter in ffx_vk.cpp"
open(v, "w", encoding="utf-8", newline="\n").write(vtxt.replace(old_mem, new_mem, 1))

h = sys.argv[4]
htxt = open(h, encoding="utf-8").read()
uav_formats = [
    ("RWTexture2D<FfxFloat32x4> rw_luma_history", "rgba16f"),
    ("RWTexture2D<FfxFloat32x4> rw_internal_upscaled_color", "rgba16f"),
    ("RWTexture2D<FfxFloat32x4> rw_upscaled_output", "unknown"),
    ("RWTexture2D<FfxFloat32> rw_accumulation", "r8"),
    ("RWTexture2D<FfxFloat32> rw_shading_change", "r8"),
    ("RWTexture2D<FfxFloat32> rw_farthest_depth ", "r16f"),
    ("RWTexture2D<FfxFloat32> rw_farthest_depth_mip1", "r16f"),
    ("RWTexture2D<FfxFloat32> rw_current_luma", "r16f"),
    ("RWTexture2D<FfxFloat32> rw_luma_instability", "r16f"),
    ("RWTexture2D<unorm FfxFloat32> rw_new_locks", "r8"),
    ("RWTexture2D<FfxFloat32x2> rw_dilated_motion_vectors", "rg16f"),
    ("RWTexture2D<unorm FfxFloat32x4> rw_dilated_reactive_masks", "rgba8"),
    ("RWTexture2D<float> rw_output_autoreactive", "r8"),
    ("RWTexture2D<float> rw_output_autocomposition", "r8"),
    ("RWTexture2D<float3> rw_output_prev_color_pre_alpha", "rgba8"),
    ("RWTexture2D<float3> rw_output_prev_color_post_alpha", "rgba8"),
    ("RWTexture2D<FfxFloat32x2>                   rw_spd_mip0", "rg16f"),
    ("RWTexture2D<FfxFloat32x2>                   rw_spd_mip1", "rg16f"),
    ("RWTexture2D<FfxFloat32x2>                   rw_spd_mip2", "rg16f"),
    ("RWTexture2D<FfxFloat32x2>                   rw_spd_mip3", "rg16f"),
    ("RWTexture2D<FfxFloat32x2>                   rw_spd_mip4", "rg16f"),
    ("globallycoherent RWTexture2D<FfxFloat32x2>  rw_spd_mip5", "rg16f"),
]
for decl, fmt in uav_formats:
    assert decl in htxt, f"expected UAV declaration in callbacks HLSL: {decl}"
    htxt = htxt.replace(decl, f'[[vk::image_format("{fmt}")]] {decl}', 1)
open(h, "w", encoding="utf-8", newline="\n").write(htxt)
PYEOF
FFX_BUILD_SRC="$W/src"

# 3b. Compile FSR 3.1.6 HLSL passes -> SPIR-V shader blobs (architecture-independent)
python3 "$SHIM/compile_shaders.py" \
    --dxc "$DXC_BIN" \
    --dxc-lib "$DXC_LIB" \
    --ffx-root "$FFX_BUILD_SRC" \
    --workdir "$W/spv" \
    --out "$W/fsr3_shaderblobs.cpp" \
    -j "$JOBS"

# 4. Compile MIT C++ sources into static library
CXX=${CXX:-clang++}
AR=${AR:-llvm-ar}
command -v "$AR" >/dev/null 2>&1 || AR=ar

TARGET_FLAGS=()
if [ "$ARCH" != "$(uname -m)" ]; then
    : "${SYSROOT:?cross build: SYSROOT (the target root filesystem)}"
    TARGET_FLAGS=(--target="$ARCH-linux-gnu" --sysroot="$SYSROOT")
fi

VK_INC=()
[ -n "${DEPS:-}" ] && [ -d "$DEPS/include" ] && VK_INC=(-I"$DEPS/include")

CXXFLAGS=(
    -std=c++20 -O2 -fPIC -fms-extensions
    -DFFX_BACKEND_VK=1
    -Wno-deprecated-declarations -Wno-unused-function -Wno-unused-variable -Wno-switch
    -Wno-unknown-warning-option -Wno-unknown-pragmas -Wno-absolute-value
    -include "$SHIM/ffx_linux_compat.h"
    -I"$SHIM"
    -I"$FFX_BUILD_SRC/Kits/FidelityFX/api/include"
    -I"$FFX_BUILD_SRC/Kits/FidelityFX/api/internal"
    -I"$FFX_BUILD_SRC/Kits/FidelityFX/upscalers/include"
    -I"$FFX_BUILD_SRC/Kits/FidelityFX/upscalers/fsr3/include"
    -I"$FFX_BUILD_SRC/Kits/FidelityFX/upscalers/fsr3/internal"
    -I"$FFX_BUILD_SRC/Kits/FidelityFX/backend/vk"
    "${VK_INC[@]}"
    "${TARGET_FLAGS[@]}"
)

SRCS=(
    "$FFX_BUILD_SRC/Kits/FidelityFX/api/internal/ffx_api.cpp"
    "$FFX_BUILD_SRC/Kits/FidelityFX/api/internal/ffx_assert.cpp"
    "$FFX_BUILD_SRC/Kits/FidelityFX/api/internal/ffx_message.cpp"
    "$FFX_BUILD_SRC/Kits/FidelityFX/api/internal/ffx_object_management.cpp"
    "$FFX_BUILD_SRC/Kits/FidelityFX/api/internal/ffx_query_fallback.cpp"
    "$FFX_BUILD_SRC/Kits/FidelityFX/backend/vk/ffx_backends_vk.cpp"
    "$FFX_BUILD_SRC/Kits/FidelityFX/backend/vk/ffx_vk.cpp"
    "$FFX_BUILD_SRC/Kits/FidelityFX/upscalers/fsr3/internal/ffx_fsr3upscaler.cpp"
    "$FFX_BUILD_SRC/Kits/FidelityFX/upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp"
    "$SHIM/ffx_provider_fsr3_only.cpp"
    "$W/fsr3_shaderblobs.cpp"
)

mkdir -p "$W/obj"
OBJS=()
PIDS=()
for src in "${SRCS[@]}"; do
    obj="$W/obj/$(basename "$src").o"
    OBJS+=("$obj")
    "$CXX" "${CXXFLAGS[@]}" -c "$src" -o "$obj" &
    PIDS+=($!)
done
for p in "${PIDS[@]}"; do
    wait "$p"
done

rm -f "$OUT.tmp"
"$AR" rcs "$OUT.tmp" "${OBJS[@]}"
mv -f "$OUT.tmp" "$OUT"
ls -lh "$OUT"
