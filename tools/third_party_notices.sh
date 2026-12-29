#!/bin/sh
# Writes the licence notices of the third-party code built into the program (MIT notices must ship with every
# copy): tools/third_party_notices.sh <output file>. make dist and tools/linux/package.sh call it.
set -e
out=$1
{
    echo "FE3H Recomp includes code from the projects below, under their own licences."
    echo "(Fonts: their OFL files ship next to them. Libraries shipped as DLLs and the code generator's parts:"
    echo "licenses/README.txt in the Windows release.)"
    for n in "Ryujinx (audio renderer: reverb, I3DL2 reverb, auxiliary send / return):third_party/ryujinx/LICENSE.txt" \
             "AMD FidelityFX Super Resolution 1 (EASU / RCAS shaders):third_party/fsr/LICENSE.txt" \
             "AMD FidelityFX SDK (FSR 3.1.6 / API headers):third_party/fidelityfx/LICENSE.txt" \
             "libdeflate (zlib decompression):third_party/libdeflate/COPYING" \
             "SMAA:third_party/smaa/LICENSE.txt" \
             "Dear ImGui:third_party/imgui/LICENSE.txt" \
             "Vulkan Memory Allocator:third_party/vma/LICENSE.txt" \
             "Intel XeSS public API headers:third_party/xess/LICENSE.txt"; do
        printf '\n==============================================================================\n%s\n\n' "${n%%:*}"
        cat "${n##*:}"
    done
} > "$out"
