#!/usr/bin/env python3
"""Compile AMD FidelityFX SDK v2.4.0 MIT FSR 3.1.6 HLSL passes to SPIR-V and emit fsr3_shaderblobs.cpp."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
import struct
import subprocess
import sys

PASSES = [
    ("FFX_FSR3UPSCALER_PASS_PREPARE_INPUTS", "prepare_inputs", False),
    ("FFX_FSR3UPSCALER_PASS_LUMA_PYRAMID", "luma_pyramid", False),
    ("FFX_FSR3UPSCALER_PASS_SHADING_CHANGE_PYRAMID", "shading_change_pyramid", False),
    ("FFX_FSR3UPSCALER_PASS_SHADING_CHANGE", "shading_change", False),
    ("FFX_FSR3UPSCALER_PASS_PREPARE_REACTIVITY", "prepare_reactivity", False),
    ("FFX_FSR3UPSCALER_PASS_LUMA_INSTABILITY", "luma_instability", False),
    ("FFX_FSR3UPSCALER_PASS_ACCUMULATE", "accumulate", False),
    ("FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN", "accumulate", True),
    ("FFX_FSR3UPSCALER_PASS_RCAS", "rcas", False),
    ("FFX_FSR3UPSCALER_PASS_DEBUG_VIEW", "debug_view", False),
    ("FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE", "autogen_reactive", False),
]


def reflect_spv(data):
    """Extract Vulkan descriptor bindings from a SPIR-V compute module."""
    words = struct.unpack(f"<{len(data) // 4}I", data)
    if len(words) < 5 or words[0] != 0x07230203:
        raise ValueError("invalid SPIR-V header")

    names = {}
    decorations = {}
    types = {}
    variables = {}

    i = 5
    while i < len(words):
        wc = words[i] >> 16
        op = words[i] & 0xFFFF
        ops = words[i + 1 : i + wc]
        i += wc

        if op == 5:  # OpName
            tid = ops[0]
            raw = b"".join(struct.pack("<I", w) for w in ops[1:])
            names[tid] = raw.split(b"\x00", 1)[0].decode("utf-8", "replace")
        elif op == 71:  # OpDecorate
            tid, dec = ops[0], ops[1]
            decorations.setdefault(tid, {})[dec] = ops[2:]
        elif op == 25:  # OpTypeImage: result, sampled_type, dim, depth, arrayed, ms, sampled, fmt
            types[ops[0]] = ("image", ops[6], ops[2])
        elif op == 26:  # OpTypeSampler
            types[ops[0]] = ("sampler",)
        elif op == 28:  # OpTypeArray: result, elem_type, len_id
            types[ops[0]] = ("array", ops[1], ops[2])
        elif op == 29:  # OpTypeRuntimeArray
            types[ops[0]] = ("rarray", ops[1])
        elif op == 30:  # OpTypeStruct
            types[ops[0]] = ("struct", ops[0])
        elif op == 32:  # OpTypePointer: result, storage_class, pointee
            types[ops[0]] = ("ptr", ops[1], ops[2])
        elif op == 43:  # OpConstant: type, result, value...
            types[ops[1]] = ("const", ops[2])
        elif op == 59:  # OpVariable: type, result, storage_class
            if ops[2] in (0, 2, 12):  # UniformConstant=0, Uniform=2, StorageBuffer=12
                variables[ops[1]] = (ops[0], ops[2])

    cbvs, srvs, uavs, sbufs, ubufs, samps = [], [], [], [], [], []
    for vid, (pty, sc) in variables.items():
        dec = decorations.get(vid, {})
        if 33 not in dec:  # Binding
            continue
        binding = dec[33][0]
        dset = dec.get(34, (0,))[0]  # DescriptorSet
        name = names.get(vid, f"var_{vid}")
        if pty not in types or types[pty][0] != "ptr":
            continue
        ty = types[types[pty][2]]
        count = 1
        if ty[0] == "array":
            count = types[ty[2]][1]
            ty = types[ty[1]]

        if ty[0] == "image":
            # sampled == 1 -> SRV (sampled image), sampled == 2 -> UAV (storage image)
            if ty[1] == 1:
                srvs.append((name, binding, count, dset))
            elif ty[1] == 2:
                uavs.append((name, binding, count, dset))
        elif ty[0] == "sampler":
            samps.append((name, binding, count, dset))
        elif ty[0] == "struct":
            sdec = decorations.get(ty[1], {})
            is_ssbo = (sc == 12) or (3 in sdec)  # StorageBuffer or BufferBlock
            if is_ssbo:
                if 24 in dec:  # NonWritable
                    sbufs.append((name, binding, count, dset))
                else:
                    ubufs.append((name, binding, count, dset))
            else:
                cbvs.append((name, binding, count, dset))

    key = lambda item: (item[3], item[1], item[0])
    return {
        "cbv": sorted(cbvs, key=key),
        "srv_tex": sorted(srvs, key=key),
        "uav_tex": sorted(uavs, key=key),
        "srv_buf": sorted(sbufs, key=key),
        "uav_buf": sorted(ubufs, key=key),
        "sampler": sorted(samps, key=key),
    }


def compile_one(args_tuple):
    dxc, dxc_env, shdir, inc1, inc2, outdir, pass_idx, stem, sharpen, lanczos, hdr, inv_depth, half = args_tuple
    src = os.path.join(shdir, f"ffx_fsr3upscaler_{stem}_pass.hlsl")
    tag = f"p{pass_idx}_{stem}_s{sharpen}_l{lanczos}_h{hdr}_d{inv_depth}_f{half}"
    out = os.path.join(outdir, f"{tag}.spv")
    cmd = [
        dxc,
        "-spirv",
        "-fspv-target-env=vulkan1.2",
        "-T",
        "cs_6_2",
        "-E",
        "CS",
        "-I",
        inc1,
        "-I",
        inc2,
        "-DFFX_GPU=1",
        "-DFFX_HLSL=1",
        "-DFFX_HLSL_SM=62",
        f"-DFFX_HALF={half}",
        "-DFFX_SPD_NO_WAVE_OPERATIONS=1",
        f"-DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE={lanczos}",
        f"-DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT={hdr}",
        "-DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1",
        "-DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0",
        f"-DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH={inv_depth}",
        f"-DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING={sharpen}",
        "-fvk-b-shift",
        "0",
        "0",
        "-fvk-t-shift",
        "100",
        "0",
        "-fvk-u-shift",
        "200",
        "0",
        "-fvk-s-shift",
        "320",
        "0",
        "-Fo",
        out,
        src,
    ]
    if half:
        cmd.append("-enable-16bit-types")

    res = subprocess.run(cmd, env=dxc_env, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"dxc failed for {tag}:\n{res.stderr}")
    with open(out, "rb") as f:
        spv = f.read()
    os.remove(out)
    return (pass_idx, lanczos, hdr, inv_depth, half), spv, reflect_spv(spv)


def c_str(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def emit_resource_arrays(lines, prefix, kind, items):
    if not items:
        return "nullptr", "nullptr", "nullptr", "nullptr"
    n_name = f"{prefix}_{kind}_names"
    b_name = f"{prefix}_{kind}_binds"
    c_name = f"{prefix}_{kind}_counts"
    s_name = f"{prefix}_{kind}_spaces"
    lines.append(f"static const char* {n_name}[] = {{{', '.join(c_str(x[0]) for x in items)}}};")
    lines.append(f"static const uint32_t {b_name}[] = {{{', '.join(str(x[1]) for x in items)}}};")
    lines.append(f"static const uint32_t {c_name}[] = {{{', '.join(str(x[2]) for x in items)}}};")
    lines.append(f"static const uint32_t {s_name}[] = {{{', '.join(str(x[3]) for x in items)}}};")
    return n_name, b_name, c_name, s_name


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxc", required=True)
    ap.add_argument("--dxc-lib", default="")
    ap.add_argument("--ffx-root", required=True)
    ap.add_argument("--workdir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()

    inc1 = os.path.join(args.ffx_root, "Kits/FidelityFX/upscalers/fsr3/include/gpu")
    inc2 = os.path.join(args.ffx_root, "Kits/FidelityFX/api/internal/gpu")
    shdir = os.path.join(args.ffx_root, "Kits/FidelityFX/upscalers/fsr3/internal/shaders")
    os.makedirs(args.workdir, exist_ok=True)

    dxc_env = dict(os.environ)
    if args.dxc_lib:
        prev = dxc_env.get("LD_LIBRARY_PATH", "")
        dxc_env["LD_LIBRARY_PATH"] = f"{args.dxc_lib}:{prev}" if prev else args.dxc_lib

    tasks = []
    for pass_idx, (_, stem, sharpen) in enumerate(PASSES):
        s_flag = 1 if sharpen else 0
        # RCAS is never requested with FP16 on non-Xbox platforms, but compiling both keeps lookup total.
        for lanczos in (0, 1):
            for hdr in (0, 1):
                for inv_depth in (0, 1):
                    for half in (0, 1):
                        tasks.append((args.dxc, dxc_env, shdir, inc1, inc2, args.workdir,
                                      pass_idx, stem, s_flag, lanczos, hdr, inv_depth, half))

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(compile_one, tasks))

    unique_blobs = []
    hash_to_idx = {}
    lookup = {}
    for key, spv, refl in results:
        digest = hashlib.sha256(spv).hexdigest()
        if digest not in hash_to_idx:
            hash_to_idx[digest] = len(unique_blobs)
            unique_blobs.append((spv, refl))
        lookup[key] = hash_to_idx[digest]

    lines = [
        "// Generated by tools/linux/fsr3/compile_shaders.py from AMD FidelityFX SDK v2.4.0 (MIT).",
        '#include "ffx_fsr3upscaler_shaderblobs.h"',
        '#include "ffx_fsr3upscaler_private.h"',
        "#include <cstring>",
        "",
    ]

    for idx, (spv, refl) in enumerate(unique_blobs):
        p = f"s_blob_{idx}"
        hex_bytes = ", ".join(f"0x{b:02x}" for b in spv)
        lines.append(f"static const uint8_t {p}_data[{len(spv)}] = {{{hex_bytes}}};")
        cbv = emit_resource_arrays(lines, p, "cbv", refl["cbv"])
        srv_t = emit_resource_arrays(lines, p, "srv_tex", refl["srv_tex"])
        uav_t = emit_resource_arrays(lines, p, "uav_tex", refl["uav_tex"])
        srv_b = emit_resource_arrays(lines, p, "srv_buf", refl["srv_buf"])
        uav_b = emit_resource_arrays(lines, p, "uav_buf", refl["uav_buf"])
        lines.append(f"static const FfxShaderBlob {p} = {{")
        lines.append(f"    {p}_data, {len(spv)}u, \"CS\",")
        lines.append(f"    {len(refl['cbv'])}u, {len(refl['srv_tex'])}u, {len(refl['uav_tex'])}u, "
                     f"{len(refl['srv_buf'])}u, {len(refl['uav_buf'])}u, 0u, 0u,")
        lines.append(f"    {cbv[0]}, {cbv[1]}, {cbv[2]}, {cbv[3]},")
        lines.append(f"    {srv_t[0]}, {srv_t[1]}, {srv_t[2]}, {srv_t[3]},")
        lines.append(f"    {uav_t[0]}, {uav_t[1]}, {uav_t[2]}, {uav_t[3]},")
        lines.append(f"    {srv_b[0]}, {srv_b[1]}, {srv_b[2]}, {srv_b[3]},")
        lines.append(f"    {uav_b[0]}, {uav_b[1]}, {uav_b[2]}, {uav_b[3]},")
        lines.append("    nullptr, nullptr, nullptr, nullptr,")
        lines.append("    nullptr, nullptr, nullptr, nullptr")
        lines.append("};")
        lines.append("")

    lines.append(f"static const FfxShaderBlob* const s_blobs[{len(unique_blobs)}] = {{")
    lines.append("    " + ", ".join(f"&s_blob_{i}" for i in range(len(unique_blobs))))
    lines.append("};")
    lines.append("")

    # Table indexed by [pass_idx][ (lanczos<<3) | (hdr<<2) | (inv_depth<<1) | half ]
    lines.append(f"static const uint16_t s_table[{len(PASSES)}][16] = {{")
    for pass_idx in range(len(PASSES)):
        row = []
        for idx16 in range(16):
            lanczos = (idx16 >> 3) & 1
            hdr = (idx16 >> 2) & 1
            inv_depth = (idx16 >> 1) & 1
            half = idx16 & 1
            row.append(str(lookup[(pass_idx, lanczos, hdr, inv_depth, half)]))
        lines.append(f"    {{{', '.join(row)}}},")
    lines.append("};")
    lines.append("")

    lines.append("FfxErrorCode fsr3UpscalerGetPermutationBlobByIndex(FfxFsr3UpscalerPass passId, uint32_t permutationOptions, FfxShaderBlob* outBlob) {")
    lines.append("    int slot = -1;")
    lines.append("    switch (passId) {")
    for pass_idx, (enum_name, _, _) in enumerate(PASSES):
        lines.append(f"    case {enum_name}: slot = {pass_idx}; break;")
    lines.append("    default: std::memset(outBlob, 0, sizeof(*outBlob)); return FFX_ERROR_INVALID_ARGUMENT;")
    lines.append("    }")
    lines.append("    uint32_t idx = 0;")
    lines.append("    if (permutationOptions & FSR3UPSCALER_SHADER_PERMUTATION_USE_LANCZOS_TYPE) idx |= 8u;")
    lines.append("    if (permutationOptions & FSR3UPSCALER_SHADER_PERMUTATION_HDR_COLOR_INPUT) idx |= 4u;")
    lines.append("    if (permutationOptions & FSR3UPSCALER_SHADER_PERMUTATION_DEPTH_INVERTED) idx |= 2u;")
    lines.append("    if (permutationOptions & FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16) idx |= 1u;")
    lines.append("    *outBlob = *s_blobs[s_table[slot][idx]];")
    lines.append("    return FFX_OK;")
    lines.append("}")
    lines.append("")
    lines.append("FfxErrorCode fsr3UpscalerIsWave64(uint32_t permutationOptions, bool& isWave64) {")
    lines.append("    (void)permutationOptions;")
    lines.append("    isWave64 = false;")
    lines.append("    return FFX_OK;")
    lines.append("}")
    lines.append("")

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))

    total_bytes = sum(len(spv) for spv, _ in unique_blobs)
    print(f"[fsr3] compiled {len(results)} shader permutations -> {len(unique_blobs)} unique SPIR-V blobs ({total_bytes // 1024} KiB)")


if __name__ == "__main__":
    main()
