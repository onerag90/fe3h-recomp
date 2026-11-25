# Upscaling: SDKs, DLLs, how DLSS is reached, fallback and licences

This answers four things that matter before the temporal upscalers (NVIDIA DLSS, AMD FSR 3, AMD FSR 4) ship:

1. [Which SDKs and versions, where they came from, and which DLLs sit next to the exe](#1-sdks-versions-and-dlls)
2. [How FSR 4 is reached](#12-how-fsr-4-is-reached)
3. [How DLSS is reached: NVIDIA's own library, in a bridge each PC builds](#2-how-dlss-is-reached)
4. [What happens on failure, the FSR 1 fallback and the crash guard, and what was tested](#3-failure-and-fallback)
5. [Whether the DLSS SDK licence allows this](#4-licences)
6. [Requirements, build and run, settings, switches, and the line-endings pitfall](#5-building-running-and-settings)

What is verified against the code or the files on disk is stated as fact. What is not verified is marked **unverified**. The licence section is a reading of the licence texts shipped with the SDKs, not legal advice.

The code is in `runtime/nvn/vulkan/upscale.c`; `runtime/nvn/vulkan/upscale.h` is its interface. Written by Jack
(ImJacksLackOfBeetus) with the upscalers; section 2 and the fetch scripts were changed afterwards to follow the way
other recompilation projects handle NVIDIA's and AMD's files: **neither vendor's files are in the repository or the
releases.** Each player (the menu's Get AMD FSR / Get NVIDIA DLSS) or person building fetches them, after accepting
that vendor's licence, and nothing made with NVIDIA's SDK is ever shared: the game contains no NVIDIA code, and the
small DLL that does (`fe3h-dlss.dll`) is built on each PC.

---

## 1. SDKs, versions and DLLs

### 1.1 What is used

| | NVIDIA DLSS | AMD FSR 3 (and FSR 4) |
|---|---|---|
| SDK | NVIDIA DLSS SDK, release **v310.9.16** | AMD FidelityFX SDK (the "FSR SDK"), release **v2.4.0** "Redstone" |
| Source | `https://github.com/NVIDIA/DLSS`, tag `v310.9.16` | `https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK`, tag `v2.4.0` |
| How to get it | [§1.4](#14-getting-the-sdk-files): a shallow, sparse clone of that tag | [§1.4](#14-getting-the-sdk-files): a shallow, sparse clone of that tag |
| Goes in | `third_party/DLSS/` (**not in git**, `tools/fetch_dlss_sdk.sh`) | the DLL: `third_party/FidelityFX-SDK/` (**not in git**, `tools/fetch_ffx_sdk.sh`); the MIT API headers: `third_party/fidelityfx/` (in git) |
| Headers used | `third_party/DLSS/include/nvsdk_ngx*.h` (NGX API version 1.5.0, `NVSDK_NGX_Version_API`) | `third_party/fidelityfx/api/include`, `third_party/fidelityfx/upscalers/include` (AMD's, MIT, unchanged) |
| Library linked | `third_party/DLSS/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib`, NVIDIA's NGX library (MSVC; [§2](#2-how-dlss-is-reached)) | none: the DLL is loaded at run time |
| Binary used | `third_party/DLSS/lib/Windows_x86_64/rel/nvngx_dlss.dll`, file version **310.9.16.0**, 56.2 MB | `Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll`, file version **4.1.2.4555** (product 4.1.2), 34.5 MB |
| What it provides | NVIDIA's library loads the driver's NGX core and the DLSS model (`nvngx_dlss.dll`). The core is part of the NVIDIA **driver**, not the SDK. | The FidelityFX API (`ffxCreateContext`, `ffxQuery`, `ffxDispatch`, `ffxDestroyContext`) with the upscaler providers inside |
| Licence file (comes with the SDK) | `third_party/DLSS/LICENSE.txt` ("NVIDIA RTX SDKs LICENSE" plus the RTX supplement, both v. March 14, 2024) | `third_party/FidelityFX-SDK/docs/license.md` |

Only part of each repository is needed. `third_party/DLSS/` holds the headers, the licence, NVIDIA's NGX library and the one DLL. From the FidelityFX repository only the DLL and AMD's licence are fetched; the API headers are in this repository.

The FSR providers the shipped Vulkan DLL reports (`ffxQuery`, logged as `[fsr] provider ...` on first use; taken from the first FSR run of this work, not re-queried for this document) are:

| Provider | What it is |
|---|---|
| **3.1.6** | The FSR 3 upscaler, used for "AMD FSR 3" |
| 2.3.4 | The older temporal upscaler (FSR 2), never selected |

The SDK's own readme also lists an "AMD FSR Upscaling (ML-Upscaler)" at 4.1.2, which is the FSR 4 technique. **The Vulkan DLL we ship did not report a 4.x provider**, so FSR 4 cannot run from it. See the next section.

Tested with: driver 621.14 (`_nvngx.dll` 32.0.16.2114) on a GeForce RTX 4090. FSR was only exercised on that NVIDIA machine; **no AMD GPU was available**.

### 1.2 How FSR 4 is reached

Through the **FidelityFX API**, not through the AMD driver directly. FSR 4 and FSR 3 are two *providers* behind the same `ffxCreateContext` call. The code lists the providers the DLL offers and picks the one whose version name starts with the wanted major version (`ffx_version()`), then forces it with an override-version descriptor:

```c
    uint64_t id = ffx_version(kind == UPSCALE_FSR4 ? 4 : 3, name, sizeof name);
    if (!id) { LOG("[fsr] no FSR %d provider in the DLL\n", kind == UPSCALE_FSR4 ? 4 : 3); return false; }
    struct ffxOverrideVersion ov = {.header = {.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION}, .versionId = id};
```

If no 4.x provider exists, or its context or dispatch fails, the first FSR 4 attempt logs `FSR 4 unavailable: FSR 3 instead` and every later frame uses FSR 3:

```c
            if (!fx.fsr4_checked) { fx.fsr4_checked = true; fx.fsr4_ok = ok; if (!ok) LOG("[fsr] FSR 4 unavailable: FSR 3 instead\n"); }
            if (!ok) kind = UPSCALE_FSR3;
```

What this means for shipping:

- AMD's Vulkan DLL (FidelityFX SDK 2.4) offers FSR 4.1.2, 3.1.6 and 2.3.4 on Radeon GPUs: FSR 4 ran on an RX 9070
  (driver 26.8.1) and also on an RX 6800 XT (RDNA 2, driver 26.10.1), both 2026-11-14. Which GPUs get the 4.x
  provider is the driver's and DLL's choice, not ours; the menu says "recent Radeon GPUs".
- **Not tested:** the FSR 4 -> FSR 3 fallback itself (none of the test GPUs lacked FSR 4). A GeForce with the same DLL
  is the likely way to see it.

### 1.3 DLLs that must sit next to the exe

| DLL | Must be next to `fe3hrecomp.exe` | Loaded by | If missing |
|---|---|---|---|
| `fe3h-dlss.dll` | Yes, for DLSS | `upscale.c` at start-up (`ngx_bridge`, under the crash guard), on an NVIDIA driver | DLSS unavailable; the menu offers Get NVIDIA DLSS. One from another version of the bridge (`FE3H_DLSS_API_VERSION`) is not used: the menu offers it again |
| `nvngx_dlss.dll` | Yes, for DLSS | NGX, from the folder handed in `PathListInfo` (the exe's folder) | Feature creation is expected to fail, which switches DLSS off and shows "NVIDIA DLSS couldn't start on this GPU" (**unverified**: not tried with the DLL deleted) |
| `amd_fidelityfx_upscaler_vk.dll` | Yes, for FSR 3 / FSR 4 | `LoadLibraryA` of a path built from the exe's folder (`load_next_to_exe`) | FSR 3 / FSR 4 are unavailable; the menu offers Get AMD FSR (tried again as soon as it is in) |
| `_nvngx.dll` (the NGX core) | **No.** It is part of the NVIDIA driver. | NVIDIA's NGX library | Not an NVIDIA driver: DLSS is unavailable ("needs an NVIDIA RTX GPU and driver") |

With NVIDIA's or AMD's SDK fetched (§1.4), the Makefile builds `fe3h-dlss.dll` and copies the vendor DLLs next to
the exe. `make dist` copies none of them: a release has no NVIDIA or AMD files and no NVIDIA code (it checks both).

NGX also gets a data folder, `<exe folder>\cache`, for its own files.

### 1.4 Getting the SDK files

The vendors' files are **not part of this repository** and are never shipped: each one is fetched by the player or
the person building, after accepting its licence.

**Players (releases, Windows).** In Settings > Video, pick AMD FSR 3 / 4, NVIDIA DLSS or Intel XeSS. The **Get AMD FSR**,
**Get NVIDIA DLSS** or **Get Intel XeSS** row appears under the Upscaler row when setup is needed (`runtime/addons.c`, `menu.mm`
`addon_rows`). It first downloads only the vendor's licence and shows it (scrollable, or "Read it in a browser");
nothing else happens unless they accept. Then:

- the same pinned files as the scripts below come from the vendor's GitHub (`raw.githubusercontent.com`, at the pinned
  commit), with Windows' own `curl.exe` (as the updater), into `<data root>\cache\addon-fsr`, `addon-dlss` or `addon-xess`. Each is
  checked against its size and SHA-256 (in `addons.c`) before it's used, and a retry keeps the ones already right;
- AMD: `amd_fidelityfx_upscaler_vk.dll` (36 MB) goes next to the exe and is used right away (`ffx_retry_check`);
- NVIDIA: the five NGX headers, `nvsdk_ngx_d.lib` and `nvngx_dlss.dll` (63 MB in all); `fe3h-dlss.dll` is compiled
  from `dlss-src/` (our bridge, shipped as source) with the shipped zig and linked like the game code
  (`zig lld-link @zig/rt/link.rsp`), then `nvngx_dlss.dll` and it go next to the exe (the bridge last: a failure
  part-way leaves nothing the game takes as set up) and the DLSS crash guard's file is cleared, so a new bridge gets a
  new try. Used from the next start, which loads it under the crash guard and checks its interface version (NGX's
  Vulkan extensions are chosen when the device is made);
- Intel: `libxess.dll` (78 MB), `intel_xess_license.txt` and `intel_xess_third_party.txt` go next to the exe. The
  XeSS runtime loads at startup when Intel XeSS is selected. If the Upscaler row says restart required, AMD FSR 1
  runs until you restart with Intel XeSS selected, so Vulkan can enable the runtime's features and extensions.
- a copy of the licence goes next to them (`amd_fidelityfx_license.md`, `nvidia_dlss_license.txt`), the work folder
  is deleted. Files are written beside their final name and renamed over it; a DLL in use is moved to `.old` first.
- Cancel stops the download or the build within a tenth of a second; what was fetched stays for the next try. Once
  the files start going in, Cancel is too late. Updates of the game
  leave these files alone (they aren't in `files.txt`).

**Building from source,** from the MSYS2 shell, in the repository root:

```bash
tools/fetch_ffx_sdk.sh     # AMD's upscaler DLL (FSR 3 / FSR 4): shows AMD's licence, asks you to accept it
tools/fetch_dlss_sdk.sh    # NVIDIA's DLSS SDK: shows NVIDIA's licence, asks you to accept it
tools/fetch_xess_sdk.sh    # Intel's XeSS Super Resolution DLL and notices, after you accept Intel's licence
make -j$(nproc)
```

- The AMD and NVIDIA scripts clone only the files they need from the vendor's GitHub repository, at a pinned commit (the release
  tag's: FidelityFX SDK v2.4.0 `7539ae8b`, DLSS SDK v310.9.16 `9981c635`); git checks every file against it. It
  shows the licence with your pager and downloads nothing unless you type `yes`. `--accept-amd-license` /
  `--accept-nvidia-license` accept it without asking (for scripts). Each writes `ACCEPTED.txt` with the date.
- Without NVIDIA's SDK the build makes no `fe3h-dlss.dll` (the menu offers Get NVIDIA DLSS only in releases, which
  ship the compiler). With it, `make` builds `fe3h-dlss.dll` with MSYS2's clang; `make DLSS=0` skips it.
- **Builds made with NVIDIA's SDK are for you:** don't share or post them (NVIDIA's terms).
- The Intel script checks the size and SHA-256 of each file from the [XeSS SDK v3.0.2 commit](https://github.com/intel/xess/tree/8fe81bdbbaf00b3c1b733fd0d830c333dc84e6f0).
  `make xess-files` copies the verified files next to an existing build. `make dist` excludes the Intel DLL and
  its software licence and includes the MIT notice for the public headers. The headers come from
  [Intel's subsequent MIT licensing commit](https://github.com/intel/xess/commit/de0fb9c1c510661c571164e1418ceca8101dab69),
  which kept the v3.0.2 declarations intact.

---

## 2. How DLSS is reached

Through **NVIDIA's own NGX library**, `nvsdk_ngx_d.lib` from the DLSS SDK, as NVIDIA documents it, linked into
**`fe3h-dlss.dll`**, a small bridge of ours (`runtime/dlss/`): `fe3h_dlss.c` calls the SDK's public C functions (`NVSDK_NGX_VULKAN_Init_with_ProjectID`, `GetCapabilityParameters`,
`AllocateParameters`, `CreateFeature1`, `EvaluateFeature_C`, `ReleaseFeature`, `RequiredExtensions`, and
`NVSDK_NGX_Parameter_Set*` / `Get*` for the parameters). NVIDIA's library finds and loads the driver's NGX core and
keeps the core's interface its own business, so a driver update is NVIDIA's to keep compatible.

- **The bridge's interface** (`fe3h_dlss.h`) is ours and has only plain C types: init, required extensions, create,
  evaluate, release, plus `fe3h_dlss_api()` (`FE3H_DLSS_API_VERSION`: a bridge from another version is not used) and
  `fe3h_dlss_sdk()`. `upscale.c` loads it with `LoadLibrary` and `GetProcAddress`, so **`fe3hrecomp.exe` contains no
  NVIDIA code** and needs none of NVIDIA's headers to build (`make dist` checks for NGX symbols). The bridge's
  sources include no Windows or Vulkan SDK headers (the few Vulkan types NGX's headers use are declared in
  `fe3h_dlss.c`, the Windows functions the shim uses in `msvc_shim.c`), so the zig shipped with the game only needs the
  C headers `sys.h` names (`tools/zig_slim.sh` keeps them).
- **Where it's built:** on each player's PC by Get NVIDIA DLSS (§1.4), or by `make` where NVIDIA's SDK was fetched.
  Never in a release, never shared.

(The first version of this work called the core's exports directly, with argument lists found by trying them, because
NVIDIA's library is an MSVC library and the project builds with clang for MinGW. It turned out to link with a small
shim, and that path was replaced before release.)

- **The MSVC shim**, `runtime/dlss/msvc_shim.c` (part of the bridge): the library expects 13 pieces of Microsoft's C / C++ runtime
  that MinGW doesn't have under those names: `operator new` / `delete`, `std::_Xbad_alloc` / `_Xlength_error`, the
  `/GS` stack cookie and its exception-handler wrappers, MSVC's thread-safe-static helpers (`_Init_thread_*`),
  `_fltused` and Control Flow Guard's dispatch thunk. All are weak, so the MinGW runtime's own win where it has them.
  The library also names the MSVC-only libraries `msvcprt` and `oldnames` (and `MSVCRT`, `uuid`); the Makefile gives
  MSYS2's linker empty stand-ins for the first two (`build/ngx-stub`), and Get NVIDIA DLSS tells zig's linker to skip
  all four (`-NODEFAULTLIB`). The objects and NVIDIA's library come before zig's runtime on its link line, so MSVC's
  inline `__local_stdio_printf_options` in NVIDIA's library is used instead of clashing with MinGW's. MSVC's C++ exception handling (`__CxxFrameHandler3`,
  `_CxxThrowException`) comes from the Universal CRT that MinGW-UCRT builds use anyway; an exception NVIDIA's code
  doesn't catch travels on to `seh_call` (§3.2), which switches DLSS off.
- **The project id:** `NVSDK_NGX_VULKAN_Init_with_ProjectID` with a GUID of this project and the custom engine type,
  as NVIDIA asks of projects without an NVIDIA-issued application id.
- **The core's fingerprint** (its file size and write time, from the registry path NVIDIA's loader also reads) is
  still taken, for the crash guard (§3.2) only. On a machine without an NVIDIA driver, NGX is never called.
- **Control Flow Guard pointers:** the library calls through `__guard_check_icall_fptr` /
  `__guard_dispatch_icall_fptr`, which MinGW's runtime defines; with MSYS2's runtime one pointed into `.rdata`, so
  NGX's init faulted executing there. `ngx_guard_pointers_fix()` (`fe3h_dlss_guard_fix`, called before NGX is first
  used) points any whose target isn't executable at no-op code of ours. The log says when it did. Where the runtime
  has no such pointers (zig's: **unverified**), the shim's own weak ones are used, already pointing at code.
- **Tested** on an RTX 3050 Ti laptop (driver 621.01): every quality level and DLAA, with NGX linked into the exe
  (before the bridge). The first DLSS frame takes about 6.5 s (NGX creating the feature). **The bridge (built by
  `make`, and by Get NVIDIA DLSS with zig) is not tested yet**; with zig it links (checked by cross-linking, and by
  `tools/zig_slim.sh` where the SDK was fetched).

---

## 3. Failure and fallback

### 3.1 What happens now

When DLSS, FSR 3 or FSR 4 can't be used, the image is scaled by **AMD FSR 1** at the chosen quality level's render size. This is `ups_effective_upscaler()` in `upscale.c`: it returns the chosen upscaler, or `UPSCALE_FSR1` when a temporal one is chosen but unavailable. `exec.c` `post_process()` uses it for the FSR 1 path:

```c
    bool fsr = up && ups_effective_upscaler() == UPSCALE_FSR1;  // (also when a temporal upscaler is chosen but unavailable)
```

`output_scale.c` needed no change: it keeps the quality level's render size (it looks at the *setting*), and FSR 1 then scales that up. The first fallback frame logs `[upscale] fallback: AMD FSR 1 (...)`.

What triggers the fallback:

| Situation | Result | Menu / overlay text |
|---|---|---|
| Not an NVIDIA driver, `_nvngx.dll` or an export missing | Fallback | "NVIDIA DLSS needs an NVIDIA RTX GPU and driver. AMD FSR 1 is used instead." |
| Init or feature creation returns an error, super sampling unavailable | Fallback | "NVIDIA DLSS couldn't start on this GPU (see fe3hrecomp.log). AMD FSR 1 is used instead." |
| `LARECOMP_NO_DLSS=1` | Fallback | "NVIDIA DLSS is turned off (LARECOMP_NO_DLSS). AMD FSR 1 is used instead." |
| A hardware or C++ exception inside the NGX core (caught) | Fallback for the rest of the run, DLSS blocked for this driver | "NVIDIA DLSS failed inside the driver and was switched off ... AMD FSR 1 is used instead." |
| The last start died inside the NGX core (not caught: a hang, a corrupted stack, an abort) | Fallback, DLSS blocked for this driver | "NVIDIA DLSS crashed the last time it started with this driver, so it is off. AMD FSR 1 is used instead. It is tried again after a driver update, or when cache\dlss_guard.txt is deleted." |
| `amd_fidelityfx_upscaler_vk.dll` missing | Fallback | "... is missing next to fe3hrecomp.exe. AMD FSR 1 is used instead." |
| A hardware or C++ exception inside the FidelityFX DLL (caught) | Fallback for the rest of the run | "AMD FSR 3 / 4 failed inside its DLL and was switched off ... AMD FSR 1 is used instead." |
| FSR 4 unavailable | FSR 3 (not FSR 1) | "AMD FSR 4 needs a supported AMD Radeon GPU: FSR 3 is used instead." |

The `--upscaler-overlay` window shows it too: **Upscaler** reads "AMD FSR 1 (fallback)", **Chosen** shows what was selected, and **Running** says "fallback: AMD FSR 1 (DLSS off)". A frame with no 3D scene still reads "idle".

### 3.2 The crash guard

Two layers (the comment block above `seh_filter()` in `upscale.c` says the same):

1. **Structured exception handling.** Every call into the NGX core (init, capabilities, create, evaluate, release, required extensions) and every call into the FidelityFX DLL runs inside `seh_call()`, a `__try` / `__except` wrapper. It catches access violations, illegal instructions, divide-by-zero, array-bounds, misalignment, in-page errors and C++ exceptions thrown out of the library. A caught fault switches that upscaler off for the rest of the run and the library is never called again. `upscale.c` is compiled with `-fms-extensions` for this (a per-file flag in the Makefile).
2. **A marker file**, `<data root>\cache\dlss_guard.txt`, for what SEH can't catch. It holds a state and a fingerprint of the NGX core (its file size and last write time, which a driver update changes):

| State | Written | Meaning on the next start |
|---|---|---|
| `running <fingerprint>` | Before the first call into a core this machine hasn't proved yet (init; also around the required-extensions call, then put back as it was) | The last start died inside NGX: the file becomes `blocked`, and DLSS stays off |
| `ok <fingerprint>` | After the first frame DLSS completes | Trusted: no marker is written on later starts |
| `blocked <fingerprint>` | After a caught fault, or after finding `running` | DLSS stays off while the core's fingerprint is the same. A driver update changes it, and DLSS is tried again (once, under the same guard). Deleting the file also resets it. |

The required-extensions call happens at every start, DLSS chosen or not, so its marker is only held while the call is in flight. A machine that never uses DLSS never ends up marked as crashed.

**Limits:**
- After a *caught* fault inside `EvaluateFeature`, the command buffer the core was recording into may hold half a command. The test below went on to render correctly, but nothing guarantees that for every driver.
- SEH does not help with a hang. The marker file does, but only after a restart.
- There is no version allowlist. The core's fingerprint is logged at every start (`[dlss] NGX core <path> (<fingerprint>)`) and used only for the block.
- The only kill switch is `LARECOMP_NO_DLSS`; there is no ini key or menu entry for it.
- A blocked DLSS stays shown as chosen in the menu, with the reason under it.

**Test hooks** (for the cases below; they do nothing unless set): `LARECOMP_NGX_FAULT_TEST=init|create|eval|ffx` raises an access violation at that call, and `=hard` ends the process inside init, which is what a crash SEH can't catch leaves behind.

### 3.3 What was tested

Run in a fresh install folder, never against an existing data folder, on one machine (RTX 4090, driver 621.14, `_nvngx.dll` 32.0.16.2114), DLSS Quality, 1280×720 → 1920×1080:

| Case | Result |
|---|---|
| Normal DLSS | Runs; guard file ends as `ok` |
| Fault at init (caught) | Game keeps running with FSR 1; guard `blocked` |
| Next start, same driver | DLSS stays off, logs why, FSR 1 |
| Hard end inside init (not caught) | Process ends (exit code 87); guard left as `running` |
| Next start after that | Logs "the last start died inside the NGX core"; guard `blocked`; FSR 1 |
| `LARECOMP_NO_DLSS=1` | FSR 1, no guard file written |
| Fault inside FSR 3 (caught) | One log line, FSR 1 |
| Fault inside `EvaluateFeature` (caught) | DLSS was running, then FSR 1; guard `blocked` |
| Normal DLSS again after clearing the guard | Runs; guard `ok` |

**Not tested:** a fault at feature creation (the hook exists), a different or older driver, a non-NVIDIA GPU, an AMD GPU (FSR 3 / FSR 4), the DLLs deleted, `_nvngx.dll` replaced by a stub, and fullscreen.

### 3.4 Still to do before shipping

- Test the NGX library path ([§2](#2-how-dlss-is-reached)) on a GeForce RTX: normal DLSS, the guard cases of §3.3.
- ~~Test FSR 3 and FSR 4 on Radeon GPUs~~ (done: RX 9070, RX 6800 XT). The FSR 4 -> FSR 3 fallback: not seen yet.
- An ini key or menu entry for the DLSS kill switch (only `LARECOMP_NO_DLSS` today).

---

## 4. Licences

The texts read are `third_party/DLSS/LICENSE.txt` (NVIDIA RTX SDKs LICENSE v. March 14, 2024, with the RTX supplement) and `third_party/FidelityFX-SDK/docs/license.md`. This is a plain-language reading by an engineer, not legal advice. **The questions marked "ask" need a lawyer or a written answer from NVIDIA** (`nvidia-rtx-license-questions@nvidia.com` is the contact in section 19 of the licence).

### 4.1 NVIDIA: clause by clause

| Clause | What it says (summary) | Where the project stands |
|---|---|---|
| 1c, 2 | You may distribute SDK materials "as incorporated in object code format" in an application, if the application has material additional functionality, you pass the licence on under at least as protective terms, and you report known non-compliant use | **Not used: nothing of NVIDIA's is distributed.** Releases contain no NVIDIA files or code; each player's PC fetches the SDK from NVIDIA after the player accepts the licence and builds `fe3h-dlss.dll` for itself (Get NVIDIA DLSS); people building from source do the same with the script, and are asked not to share builds made with it. Whether NVIDIA's developer licence is the right one for a player accepting it this way is a **question to ask** (other recompilation projects do the same). |
| 4b | Apart from what 1c allows, you may not copy or distribute any part of the SDK. The grant covers object code and sample source, not the headers. | **The SDK headers (`third_party/DLSS/include`) and the DLL must not be committed to the public repository.** That distributes them in source / as a stand-alone file. Fetch them from NVIDIA's repository ([§1.4](#14-getting-the-sdk-files)) and keep `third_party/DLSS` out of git. |
| 4e | You may not use the SDK in a way that makes it subject to an open source licence | The project is MIT. Shipping the DLL next to an MIT program is not by itself that, but the SDK files must stay outside the MIT-licensed tree, and the release's licence text must say the DLL is NVIDIA's, under NVIDIA's terms. |
| 4a | No reverse engineering, decompiling or disassembling any portion of **the SDK**; no removing proprietary notices | The SDK is used through its public headers and library. The shim (§2) supplies runtime functions the library imports by name; nothing of NVIDIA's is disassembled or changed. |
| 4d | You may not bypass or circumvent any technical limitation or authentication mechanism in the SDK | NVIDIA's own library is used, as documented; nothing is bypassed. (The first version's direct calls to the core are gone.) |
| Supplement 1 | DLSS / NGX are licensed for applications used on systems with NVIDIA GPUs | The code only enables DLSS when the NVIDIA core loads and reports super sampling. Satisfied. |
| Supplement 4 | You must notify NVIDIA before the **commercial** release of an application that incorporates the DLSS or NGX SDK | Applies if the release is commercial. Not done. The project is free; whether "commercial release" covers a free release is a **question to ask**. |
| Supplement 7.1(b) | Applications that incorporate the DLSS or NGX SDK must attribute it and show the NVIDIA marks on splash screens, in the about box and in credits | **Not done.** There is no NVIDIA attribution anywhere in the app; this must be added before shipping. |
| Supplement 6.2 | If a public DLSS integration has material problems and they are not fixed, NVIDIA may, as a last resort, temporarily disable the integration | This is a direct reason the fallback in [§3](#3-failure-and-fallback) has to work without the user doing anything. |
| Project ID | `NVSDK_NGX_VULKAN_Init_ProjectID` is given a GUID generated for this project | Not registered with NVIDIA (**unverified** whether registration is expected). |

**Net reading:** the project uses the SDK the way NVIDIA documents it, never commits or ships NVIDIA's files or code, and leaves fetching them (and accepting the licence) to each player's PC (Get NVIDIA DLSS) or person building from source, whose builds stay private. The attribution and notification clauses (Supplement 4, 7.1(b)) concern applications that incorporate the SDK and are released; builds with DLSS are not released. If that ever changes, those clauses and clause 1c's conditions apply first.

### 4.2 AMD

The FidelityFX SDK licence allows installing, copying and distributing the Software **in binary form only**, provided the licence notice and disclaimers are reproduced in the documentation shipped with it, and it forbids reverse engineering, decompiling or disassembling it. The project could therefore ship the DLL, but follows the same rule as for NVIDIA: **the DLL is not in the repository or the releases**; the menu's Get AMD FSR (players) or `tools/fetch_ffx_sdk.sh` (building) fetches it from AMD's GitHub with AMD's licence after you accept it, and puts the licence next to it. The API headers the code is built with (`third_party/fidelityfx`) are under the MIT licence printed at the top of each, and are in the repository with that licence (`third_party/fidelityfx/LICENSE.txt`). Nothing in the project reverse-engineers the AMD DLL: it is called through the public FidelityFX API.

### 4.3 Checklist before a public release

- [x] `third_party/DLSS` and `third_party/FidelityFX-SDK` kept out of git (`.gitignore`), fetched by scripts after the licence is accepted
- [x] Releases (`make dist`) without NVIDIA's or AMD's files and with no NVIDIA code in the exe (checked by `make dist`)
- [x] DLSS through NVIDIA's own library, not the driver's exports
- [x] Credits name both vendors' technologies and trademarks (README)
- [x] The NGX library path run on a GeForce RTX (RTX 3050 Ti laptop, driver 621.01: every quality level and DLAA; the CFG pointer fix in the MSVC shim was needed; NGX was still linked into the exe then)
- [ ] The guard cases of [§3.3](#33-what-was-tested) on the library path
- [x] FSR 3 and FSR 4 tested on a Radeon RX 9070 (driver 26.8.1): AMD's Vulkan DLL offers FSR 4.1.2 there; every quality level, quality changes (context per render size)
- [x] FSR 4 on an older Radeon: the RX 6800 XT (driver 26.10.1) gets FSR 4.1.2 itself, so no fallback (2026-11-14)
- [ ] The FSR 4 -> FSR 3 fallback (a GPU without FSR 4: likely any GeForce)
- [x] Get AMD FSR from a release folder on the RX 9070 (2026-11-14): licence, download, FSR 4.1.2 running without a restart
- [x] Get NVIDIA DLSS from a release folder on the RTX 3050 Ti laptop (2026-11-14): licence, download, the bridge built with the shipped zig, DLSS 1280x720 -> 1920x1080 after a restart. Needed 0044: the shipped zig's runtime had been built for the build machine's CPU (illegal instruction inside the bridge on the laptop)
- [ ] The bridge built by `make` (MSYS2 clang, 0043) run on a GeForce RTX
- [ ] Cancel, offline, a read-only game folder

---

## 5. Building, running and settings

### 5.1 Requirements

| Upscaler | Needs | Tested |
|---|---|---|
| NVIDIA DLSS | A GeForce RTX GPU, an NVIDIA driver that provides the NGX core, and `fe3h-dlss.dll` + `nvngx_dlss.dll` next to the exe (Get NVIDIA DLSS, or `make` with the SDK: [§1.4](#14-getting-the-sdk-files)) | RTX 4090 (Jack, direct-call version); RTX 3050 Ti laptop, driver 621.01 (NGX library, then the bridge built by Get NVIDIA DLSS) |
| AMD FSR 3 | A Vulkan 1.3 GPU; `amd_fidelityfx_upscaler_vk.dll` next to the exe (Get AMD FSR, or `tools/fetch_ffx_sdk.sh`) | RTX 4090 (Jack); RX 9070 |
| AMD FSR 4 | A Radeon GPU and driver for which AMD's DLL offers the 4.x provider; else FSR 3 ([§1.2](#12-how-fsr-4-is-reached)) | RX 9070 (driver 26.8.1); RX 6800 XT (driver 26.10.1) |
| Intel XeSS Super Resolution | Windows, a Vulkan device that supports the SDK's requested features and extensions, and `libxess.dll` next to the exe | GeForce RTX 3070, Prologue (Vulkan) |
| AMD FSR 1 (the fallback, and an upscaler of its own) | Nothing extra | Yes |

The optional Intel XeSS-SR add-on requires the x64 Microsoft Visual C++ Redistributable 14.40.33810 or later.
If the runtime is missing on a fresh Windows installation, install Microsoft's x64 package.
[Intel XeSS SDK v3.0.2 deployment guide](https://github.com/intel/xess/blob/8fe81bdbbaf00b3c1b733fd0d830c333dc84e6f0/doc/xess_sr_developer_guide_english.md#deployment) ·
[Microsoft Visual C++ Redistributable downloads](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist#latest-supported-redistributable-version)

With XeSS-SR 2.0.2 at 2560×1440 output, the Prologue ran with 1506×848 input at Quality, 854×480 at Ultra Performance,
and 2560×1440 at AA. XeSS gameplay on Intel Arc and AMD Radeon remains unverified.

Everything else is the game's own requirement (the README: Windows 10+ x86-64, a CPU with AVX2, a GPU with Vulkan 1.3).

### 5.2 Build and run

1. Fetch the vendors' files you want: [§1.4](#14-getting-the-sdk-files). Without them the build works, with FSR 1 and bilinear only (and the menu says why).
2. Build as the README says (setup script, game files, `make`). `upscale.c` is compiled with `-fms-extensions` (a per-file flag in the Makefile) for the crash guard.
3. After a build, `build/` holds `fe3hrecomp.exe` and, next to it, the fetched `amd_fidelityfx_upscaler_vk.dll` and (with NVIDIA's SDK) `nvngx_dlss.dll`. They must stay next to the exe ([§1.3](#13-dlls-that-must-sit-next-to-the-exe)).
4. Start the game, open the settings (F1) and choose the upscaler on the Video tab ([§5.3](#53-settings)).

A player with a release can use FSR 3 / FSR 4 by putting `amd_fidelityfx_upscaler_vk.dll` (FidelityFX SDK v2.4.0, `Kits/FidelityFX/signedbin`, under AMD's licence) next to `fe3hrecomp.exe`.

### 5.3 Settings

Video tab (Windows):

| Row | What it does with a temporal upscaler chosen |
|---|---|
| Upscaler | None - Bilinear, Integer Scaling, AMD FSR 1, AMD FSR 3, AMD FSR 4, NVIDIA DLSS, Intel XeSS |
| Upscaler quality | Native (DLAA with DLSS, Native AA with FSR, AA with XeSS), Quality, Balanced, Performance, Ultra Performance. Greyed out unless a temporal upscaler is chosen |
| Internal resolution | Greyed out: Upscaler quality sets the render size instead |
| Anti-aliasing | Greyed out: the upscalers anti-alias the image themselves |
| Sharpening | RCAS after the upscaler. Default leaves a Native image alone; Low and High sharpen it too |

The same settings in `fe3hrecomp.ini`:

| Key | Values | Default |
|---|---|---|
| `upscaler` | `bilinear`, `integer`, `fsr1`, `fsr3`, `fsr4`, `dlss`, `xess` | `fsr1` (Windows) |
| `upscaler_quality` | `native`, `quality`, `balanced`, `performance`, `ultra_performance` | `quality` |
| `xess_quality` | `aa`, `quality`, `balanced`, `performance`, `ultra_performance` | `quality` |

For FSR 3 / 4 and DLSS, Quality uses 67% of the output size, Balanced 59%, Performance 50%, Ultra Performance 33%,
and Native 100%. XeSS uses the input size recommended by the runtime when available. Its nominal divisors are
1 for AA, 1.7 for Quality, 2 for Balanced, 2.3 for Performance, and 3 for Ultra Performance. Temporal upscalers
take their render size from the quality setting in place of `resolution`. XeSS has its own saved quality choice.

Integer Scaling centers the picture at the largest whole-number scale that fits, with black borders where needed. Dynamic resolution and pictures larger than the available viewport use smooth fitting. The old `nearest` value loads as Integer Scaling and is saved as `integer`.

### 5.4 Switches

| Switch | Effect |
|---|---|
| `--upscaler-overlay` (command line) | A window with the target and render sizes, the upscaler in use (and the one chosen, if it fell back) and what ran on the last frame |
| `LARECOMP_NO_DLSS=1` | DLSS off; falls back to FSR 1 ([§3](#3-failure-and-fallback)) |
| `LARECOMP_NO_XESS=1` | Disable XeSS for this launch |
| `make DLSS=0` (build) | Build without DLSS although NVIDIA's SDK is there |
| `LARECOMP_NGX_FAULT_TEST=init\|create\|eval\|ffx\|hard` | Test hook for the crash guard: faults on purpose at that call |
| `LARECOMP_UPS_TRACE=1` | Logs each frame's reset flag, jitter, jittered draw count and the draw order into the presented image |
| `LARECOMP_UPS_SHIFT=x,y` | A fixed viewport offset in render pixels, upscaler off: checks that the jitter moves the image |
| `LARECOMP_UPS_JFLIP=x\|y\|xy`, `LARECOMP_DLSS_JITTER_FLIP=1` | Hand FSR or DLSS the jitter negated |
| `LARECOMP_DLSS_LOG=1` | Verbose NGX log |
| `LARECOMP_WINDOW_SHOT=<frame>[+<n>[*<stride>]]`, `LARECOMP_EXIT_AFTER_SHOT=1` | Save window frames as `build/window_N.png`, then exit |
| `LARECOMP_SETTINGS=<file>` | Read the settings from another ini |

### 5.5 Line endings and the game code id

The game code (`extracted/fe3hgame.dll`) is stamped with an id, `GAMELIB_ID`: a hash of the generator sources and compiler flags, computed in the Makefile and stored next to the DLL in `fe3hgame.dll.id`. An exe only accepts game code with its own id.

The Makefile hashes the source files **as they are on disk**. In a Windows checkout with `core.autocrlf=true` (the Git for Windows default) the files have CRLF line endings, so the id differs from the one a checkout with LF endings (Linux, CI, the release builds) produces. The same sources gave `9d3dff7813ae1386` from a CRLF tree and `cb99265e422a32dc` from an LF tree.

What that does: an exe whose id differs from your game code's treats the game code as out of date. The launcher replaces it, which takes about 12 minutes on a 16-core machine, needs about 2 GB free, and needs the builder folders `lasgen` and `zig` next to the exe. Here it removed the existing game code first, and where the builder was missing the setup ended with "The game code didn't build".

How to avoid it:
- Build from LF sources: `git -c core.autocrlf=false clone ...`, or convert the tree before building.
- Compare before you run: the id an exe expects is `make -pn | grep GAMELIB_ID` (the `GAMELIB_ID :=` line), and the id of your game code is in `extracted/fe3hgame.dll.id`.
- Test a new build in a copy of your data folder, not in the one with your game code.

The `Makefile` in this repository does not strip CR when it computes the id. A one-line change would make the id the same for both kinds of checkout; it is not part of this work.
