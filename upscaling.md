# Upscaling: SDKs, DLLs, the DLSS driver path, fallback and licences

This answers four things that matter before the temporal upscalers (NVIDIA DLSS, AMD FSR 3, AMD FSR 4) ship:

1. [Which SDKs and versions, where they came from, and which DLLs sit next to the exe](#1-sdks-versions-and-dlls)
2. [How FSR 4 is reached](#12-how-fsr-4-is-reached)
3. [How the DLSS path talks to the driver, and what a driver update can do to it](#2-how-the-dlss-path-talks-to-the-driver)
4. [What happens on failure, the FSR 1 fallback and the crash guard, and what was tested](#3-failure-and-fallback)
5. [Whether the DLSS SDK licence allows this](#4-licences)
6. [Requirements, build and run, settings, switches, and the line-endings pitfall](#5-building-running-and-settings)

What is verified against the code or the files on disk is stated as fact. What is not verified is marked **unverified**. The licence section is a reading of the licence texts shipped with the SDKs, not legal advice.

The code is in `runtime/nvn/vulkan/upscale.c`; `runtime/nvn/vulkan/upscale.h` is its interface.

---

## 1. SDKs, versions and DLLs

### 1.1 What is used

| | NVIDIA DLSS | AMD FSR 3 (and FSR 4) |
|---|---|---|
| SDK | NVIDIA DLSS SDK, release **v310.9.16** | AMD FidelityFX SDK (the "FSR SDK"), release **v2.4.0** "Redstone" |
| Source | `https://github.com/NVIDIA/DLSS`, tag `v310.9.16` | `https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK`, tag `v2.4.0` |
| How to get it | [§1.4](#14-getting-the-sdk-files): a shallow, sparse clone of that tag | [§1.4](#14-getting-the-sdk-files): a shallow, sparse clone of that tag |
| Goes in | `third_party/DLSS/` (**not in git**) | `third_party/FidelityFX-SDK/` (**not in git**) |
| Headers used | `third_party/DLSS/include/nvsdk_ngx*.h` (NGX API version 1.5.0, `NVSDK_NGX_Version_API`) | `Kits/FidelityFX/api/include`, `Kits/FidelityFX/upscalers/include` |
| Binary used | `third_party/DLSS/lib/Windows_x86_64/rel/nvngx_dlss.dll`, file version **310.9.16.0**, 56.2 MB | `Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll`, file version **4.1.2.4555** (product 4.1.2), 34.5 MB |
| What it provides | The DLSS model (`nvngx_dlss.dll`). The NGX core that loads it is part of the NVIDIA **driver**, not the SDK. | The FidelityFX API (`ffxCreateContext`, `ffxQuery`, `ffxDispatch`, `ffxDestroyContext`) with the upscaler providers inside |
| Licence file (comes with the SDK) | `third_party/DLSS/LICENSE.txt` ("NVIDIA RTX SDKs LICENSE" plus the RTX supplement, both v. March 14, 2024) | `third_party/FidelityFX-SDK/docs/license.md` |

Only part of each repository is needed. `third_party/DLSS/` holds the headers, the licence and the one DLL; no static libraries from the SDK are used (see [§2.5](#25-why-the-sdks-static-library-isnt-used)). The full FidelityFX repository is much larger (about 140 MB checked out); the build needs only the two include folders and the DLL.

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

- With the DLL we ship, "AMD FSR 4" always ends up as FSR 3. That is the fallback working, not an FSR 4 result.
- **Unverified:** whether a real FSR 4 provider for Vulkan exists in a newer FidelityFX DLL, and whether it needs a component from the AMD driver (as the DirectX 12 FSR 4 path does). The SDK's FSR 4 documentation is not in the partial checkout, and nothing here could be tested on Radeon hardware. Before the menu keeps advertising FSR 4 ("Radeon RX 9000"), test on one.

### 1.3 DLLs that must sit next to the exe

| DLL | Must be next to `fe3hrecomp.exe` | Loaded by | If missing |
|---|---|---|---|
| `nvngx_dlss.dll` | Yes, for DLSS | NGX core, from the folder handed in `PathListInfo` (the exe's folder) | Feature creation is expected to fail, which switches DLSS off and shows "NVIDIA DLSS couldn't start on this GPU" (**unverified**: not tried with the DLL deleted) |
| `amd_fidelityfx_upscaler_vk.dll` | Yes, for FSR 3 / FSR 4 | `LoadLibraryA` of a path built from the exe's folder (`load_next_to_exe`) | FSR 3 / FSR 4 are unavailable; the menu says the DLL is missing next to the exe |
| `_nvngx.dll` (the NGX core) | **No.** It is part of the NVIDIA driver. | `LoadLibraryW` from the folder named in the registry (see [§2.1](#21-finding-and-loading-the-core)) | Not an NVIDIA driver: DLSS is unavailable ("needs an NVIDIA RTX GPU and driver") |

The Makefile copies the first two next to the exe on every build and into the release folder:

```make
UPS_DLLS := $(FFX_DIR)/signedbin/amd_fidelityfx_upscaler_vk.dll third_party/DLSS/lib/Windows_x86_64/rel/nvngx_dlss.dll
```

NGX also gets a data folder, `<exe folder>\cache`, for its own files.

### 1.4 Getting the SDK files

The SDK files are **not part of this repository** (the NVIDIA licence does not clearly allow redistributing them here; see [§4](#4-licences)). They have to be put under `third_party/` before building. Without them the build fails: `upscale.c` can't find the DLSS and FidelityFX headers, and the Makefile has nothing to copy next to the exe (expected; not tried on a clean clone).

Run this from the repository root. It fetches exactly the files the build uses: 26 for DLSS (the 23 headers, the licence, the readme, `nvngx_dlss.dll`) and 15 for FidelityFX (the API and upscaler headers, the licence, the readme, `amd_fidelityfx_upscaler_vk.dll`), about 95 MB of downloads. It needs `git` 2.25 or newer.

```bash
export MSYS_NO_PATHCONV=1   # Git Bash / MSYS2 only: stops it rewriting the /paths below
cd third_party

# NVIDIA DLSS SDK v310.9.16
git clone --depth 1 --branch v310.9.16 --filter=blob:none --sparse https://github.com/NVIDIA/DLSS.git DLSS
git -C DLSS sparse-checkout set --no-cone /LICENSE.txt /README.md /include /lib/Windows_x86_64/rel/nvngx_dlss.dll

# AMD FidelityFX SDK v2.4.0
git clone --depth 1 --branch v2.4.0 --filter=blob:none --sparse https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git FidelityFX-SDK
git -C FidelityFX-SDK sparse-checkout set --no-cone /readme.md /docs/license.md /Kits/FidelityFX/api/include /Kits/FidelityFX/upscalers/include /Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll
```

Notes:
- Git prints "detached HEAD" advice and, for DLSS, a warning about the tag; both are harmless.
- The two folders keep their own `.git`, so they are separate repositories nested in this one. A `git add` on them from here makes git warn about an embedded repository and record a single entry for each instead of the files. Leave them untracked.
- The result was compared with the copies used while developing this: both folders are byte-identical (same file list and contents). The two DLLs are `nvngx_dlss.dll` 58,956,912 bytes and `amd_fidelityfx_upscaler_vk.dll` 36,135,696 bytes.
- To use a different version, change the tag, then rebuild and run the cases in [§3.3](#33-what-was-tested): the DLSS path is tied to the core's exports (see [§2](#2-how-the-dlss-path-talks-to-the-driver)), and the FidelityFX provider list can differ.
- An end user needs none of this: a release folder just contains the two DLLs next to the exe (`make dist` copies them).

---

## 2. How the DLSS path talks to the driver

### 2.1 Finding and loading the core

The DLSS SDK normally links a static library that finds the NGX core in the driver store and calls into it. This project does **not** use that library. It finds the core itself, the way NVIDIA's loader does, from three registry values (the first that exists and is a string wins):

| Key (under `HKLM`) | Value |
|---|---|
| `System\CurrentControlSet\Services\nvlddmkm\Parameters\NGXCore` | `NGXPath` |
| `System\CurrentControlSet\Services\nvlddmkm\NGXCore` | `NGXPath` |
| `SOFTWARE\NVIDIA Corporation\Global\NGXCore` | `FullPath` |

It loads `_nvngx.dll` from that folder (or `nvngx.dll` if that is missing). On the test machine the folder was `...\DriverStore\FileRepository\nvmdi.inf_amd64_c8fe3aa22cae8673`, and `_nvngx.dll` was 32.0.16.2114.

### 2.2 The exports that are called

Eight exports are looked up by name with `GetProcAddress`:

| Export | Used for |
|---|---|
| `NVSDK_NGX_VULKAN_Init_ProjectID` | Initialisation (tried first) |
| `NVSDK_NGX_VULKAN_Init` | Initialisation (tried if the first returns an error) |
| `NVSDK_NGX_VULKAN_GetCapabilityParameters` | Gets the parameter object, and the "super sampling available" answers |
| `NVSDK_NGX_VULKAN_CreateFeature1` | Creates the DLSS feature for a render size, output size and quality |
| `NVSDK_NGX_VULKAN_EvaluateFeature` | Runs DLSS each frame on the game's command buffer |
| `NVSDK_NGX_VULKAN_ReleaseFeature` | Releases the feature (on resize, and when quality changes) |
| `NVSDK_NGX_VULKAN_Shutdown1` | Resolved, not currently called |
| `NVSDK_NGX_VULKAN_RequiredExtensions` | Asks which Vulkan instance and device extensions DLSS needs; `device.c` adds them |

The loader accepts the core only if either init function plus `GetCapabilityParameters`, `CreateFeature1`, `EvaluateFeature` and `ReleaseFeature` are all present:

```c
    ng.ok = (ng.init_pid || ng.init) && ng.get_caps && ng.create && ng.eval && ng.release;
```

### 2.3 What differs from the SDK header, and how that was found

The exports have the *same names* as the functions in the public header `nvsdk_ngx_vk.h`, but the core's parameter lists are not the header's. Following the header made `NVSDK_NGX_VULKAN_Init_ProjectID` crash inside `_nvngx.dll` (an access violation, in `ngx_init`). Two differences were found:

- the core's init functions take **no** `vkGetInstanceProcAddr` / `vkGetDeviceProcAddr` arguments;
- the SDK version integer comes **before** the feature-info pointer.

The signatures the code uses:

```c
typedef int (*PfnInitPid)(const char *, int, const char *, const wchar_t *, VkInstance, VkPhysicalDevice, VkDevice, int,
                          const NVSDK_NGX_FeatureCommonInfo *);
typedef int (*PfnInit)(unsigned long long, const wchar_t *, VkInstance, VkPhysicalDevice, VkDevice, int, const NVSDK_NGX_FeatureCommonInfo *);
```

**How they were found, precisely.** This was done once, at development time, with a small standalone program (`ngxprobe/probe.c`) that loaded the core and called the init export with candidate argument lists, watching which ones returned success and which crashed. That program lived in the session's scratch folder and **is not in the repository**. No disassembly or decompilation of `_nvngx.dll` was done in that session; the signatures were found by trying candidate argument lists against the live core and observing the results. Everything else about the core's behaviour is unverified.

**What is probed at run time**, and what is not:

| Checked on every start | Not checked at all |
|---|---|
| Each export exists (`GetProcAddress`) | The init / create / evaluate **argument layouts**: they are fixed in the code |
| The parameter object's vtable order (see below) | The core's version |
| The init return code (`Init_ProjectID`, then `Init` if that fails) | Whether a call will crash |
| `SuperSampling_Available` from the capability parameters | |

The parameter object (`NVSDK_NGX_Parameter`) is a C++ interface built by MSVC, and the code calls its virtual `Set` / `Get` functions through the vtable by index. MSVC puts overloaded virtual functions in reverse declaration order. The code does not assume that: `ngx_layout_check()` sets a float, an int and a pointer under test names, reads them back, and compares, first assuming MSVC order and then declaration order. If neither round-trips it returns false and DLSS is switched off. On the test driver the log line is `[dlss] parameter interface: MSVC order`.

### 2.4 What a driver update can do

Four cases, in order of how bad they are:

| What changes | Result today |
|---|---|
| An export is renamed or removed | `ng.ok` is false: DLSS is unavailable, `[dlss] NGX core missing entry points`. **Clean.** |
| The core returns an error from init, create or evaluate | Init or create failure: DLSS is disabled for the rest of the run (`ng.init_ok = false`, never retried). Evaluate failure: that frame is not upscaled; the first five are logged. **Clean.** |
| The parameter object's vtable layout changes | The round-trip check fails and DLSS is off. **Mostly clean**: the check itself calls through slots before it knows they are right, so a layout change that makes a wrong slot do something harmful is not covered. |
| A function keeps its name but takes different arguments | **Undefined behaviour inside the driver.** Nothing checks the arguments beforehand. If it raises an exception, the crash guard (§3.2) catches it and falls back to FSR 1; if it hangs or corrupts memory, the marker file blocks DLSS on the next start. This is the failure that crashed the first attempt, before the guard existed. |

The last row is the one that matters. NVIDIA does not document the core's exports as a stable interface, and a driver update can change them without notice. Nothing in the code detects that before the call is made; the guard in §3.2 contains the damage afterwards.

### 2.5 Why the SDK's static library isn't used

**Unverified.** There is no written record of why. The likely reason is the toolchain: the project builds with clang for MinGW, and the SDK's static libraries are MSVC libraries. Calling the core directly avoids needing one. The cost is exactly the risk in the table above: the project, not NVIDIA's own library, now decides which signatures the core is called with.

NVIDIA's own library is also the thing that would absorb a driver change. That is the strongest technical argument for revisiting this (see [§3.4](#34-still-to-do-before-shipping)).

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
- The core is still called with signatures found once for driver 621.14 (§2.3). The guard contains a wrong-signature failure; it does not detect it beforehand.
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

- A driver-version policy (an allowlist, or "newer than tested" treated as unproven) and an ini key or menu entry for the kill switch.
- Run the cases in §3.3 that weren't run, on other drivers and on AMD hardware.
- Reconsider linking NVIDIA's own library (the DLSS SDK ships a loader header, `nvsdk_ngx_loader.h`, which is in `third_party/DLSS/include`; the SDK repository also has static libraries, which this partial copy does not include, and which of them would link with this toolchain is **unverified**). If it can be linked, a driver change becomes NVIDIA's problem to keep compatible, and most of §2.3 and §2.4 goes away. It also improves the licence position (next section).

---

## 4. Licences

The texts read are `third_party/DLSS/LICENSE.txt` (NVIDIA RTX SDKs LICENSE v. March 14, 2024, with the RTX supplement) and `third_party/FidelityFX-SDK/docs/license.md`. This is a plain-language reading by an engineer, not legal advice. **The questions marked "ask" need a lawyer or a written answer from NVIDIA** (`nvidia-rtx-license-questions@nvidia.com` is the contact in section 19 of the licence).

### 4.1 NVIDIA: clause by clause

| Clause | What it says (summary) | Where the project stands |
|---|---|---|
| 1c, 2 | You may distribute SDK materials "as incorporated in object code format" in an application, if the application has material additional functionality, you pass the licence on under at least as protective terms, and you report known non-compliant use | `nvngx_dlss.dll` can be shipped with the game. **Needs:** terms for end users that are at least as protective as NVIDIA's (the project's MIT licence is not), and a way to tell NVIDIA about non-compliant use. Not done. |
| 4b | Apart from what 1c allows, you may not copy or distribute any part of the SDK. The grant covers object code and sample source, not the headers. | **The SDK headers (`third_party/DLSS/include`) and the DLL must not be committed to the public repository.** That distributes them in source / as a stand-alone file. Fetch them from NVIDIA's repository ([§1.4](#14-getting-the-sdk-files)) and keep `third_party/DLSS` out of git. |
| 4e | You may not use the SDK in a way that makes it subject to an open source licence | The project is MIT. Shipping the DLL next to an MIT program is not by itself that, but the SDK files must stay outside the MIT-licensed tree, and the release's licence text must say the DLL is NVIDIA's, under NVIDIA's terms. |
| 4a | No reverse engineering, decompiling or disassembling any portion of **the SDK**; no removing proprietary notices | The core `_nvngx.dll` is part of the driver, not the SDK, and no disassembly was done (§2.3). The signatures were found by calling the exports in a test program. **Ask** whether black-box probing of driver exports is acceptable, and whether the answer changes for `nvngx_dlss.dll`, which *is* SDK. |
| 4d | You may not bypass or circumvent any technical limitation or authentication mechanism in the SDK | **Ask:** whether skipping NVIDIA's static library and calling the core's exports directly counts. The licence does not require using the library, but it does not address calling the core directly either. |
| Supplement 1 | DLSS / NGX are licensed for applications used on systems with NVIDIA GPUs | The code only enables DLSS when the NVIDIA core loads and reports super sampling. Satisfied. |
| Supplement 4 | You must notify NVIDIA before the **commercial** release of an application that incorporates the DLSS or NGX SDK | Applies if the release is commercial. Not done. The project is free; whether "commercial release" covers a free release is a **question to ask**. |
| Supplement 7.1(b) | Applications that incorporate the DLSS or NGX SDK must attribute it and show the NVIDIA marks on splash screens, in the about box and in credits | **Not done.** There is no NVIDIA attribution anywhere in the app; this must be added before shipping. |
| Supplement 6.2 | If a public DLSS integration has material problems and they are not fixed, NVIDIA may, as a last resort, temporarily disable the integration | This is a direct reason the fallback in [§3](#3-failure-and-fallback) has to work without the user doing anything. |
| Project ID | `NVSDK_NGX_VULKAN_Init_ProjectID` is given a GUID generated for this project | Not registered with NVIDIA (**unverified** whether registration is expected). |

**Net reading:** distributing `nvngx_dlss.dll` with the game is covered *if* the end-user terms, attribution and notification conditions are met, and *if* the SDK files stay out of the public repository. Calling the driver's NGX exports directly is **not clearly covered**: the licence is silent on it, and NVIDIA does not publish those exports as a stable interface. Get a written answer before release, and prefer linking NVIDIA's own library if that can be made to work.

### 4.2 AMD

The FidelityFX SDK licence allows installing, copying and distributing the Software **in binary form only**, provided the licence notice and disclaimers are reproduced in the documentation shipped with it, and it forbids reverse engineering, decompiling or disassembling it. The signed `amd_fidelityfx_upscaler_vk.dll` can therefore be shipped in the release folder, with AMD's notice in the release's licence text. The headers are listed in the licence under separate terms (the file list in `docs/license.md`); that list was not checked file by file, so confirm before committing any of them. Nothing in the project reverse-engineers the AMD DLL: it is called through the public FidelityFX API.

### 4.3 Checklist before a public release

- [x] `third_party/DLSS` and `third_party/FidelityFX-SDK` kept out of git; [§1.4](#14-getting-the-sdk-files) has the fetch commands; the Makefile copies the DLLs
- [ ] A fetch script and `.gitignore` entries for the two folders, so they can't be added by accident
- [ ] NVIDIA attribution and marks in the about / credits screen
- [ ] End-user terms for the NVIDIA DLL at least as protective as NVIDIA's, and AMD's notice reproduced
- [ ] NVIDIA notified before release, if the release counts as commercial
- [ ] Written answer from NVIDIA on direct use of the NGX core's exports (or switch to NVIDIA's own library)
- [ ] The remaining cases of [§3.3](#33-what-was-tested) run on other drivers and on AMD hardware, and the open items of [§3.4](#34-still-to-do-before-shipping) done
- [ ] FSR 4 tested on a Radeon, or removed from the menu until it is

---

## 5. Building, running and settings

### 5.1 Requirements

| Upscaler | Needs | Tested |
|---|---|---|
| NVIDIA DLSS | A GeForce RTX GPU and an NVIDIA driver that provides the NGX core (`_nvngx.dll`); `nvngx_dlss.dll` next to the exe | RTX 4090, driver 621.14 (`_nvngx.dll` 32.0.16.2114) |
| AMD FSR 3 | A Vulkan 1.3 GPU; `amd_fidelityfx_upscaler_vk.dll` next to the exe | Only on the RTX 4090 above; no AMD GPU |
| AMD FSR 4 | A Radeon RX 9000 and a FidelityFX DLL with a 4.x provider. The DLL shipped here has none, so this runs FSR 3 ([§1.2](#12-how-fsr-4-is-reached)) | Not tested on any AMD GPU |
| AMD FSR 1 (the fallback, and an upscaler of its own) | Nothing extra | Yes |

Everything else is the game's own requirement (the README: Windows 10+ x86-64, a CPU with AVX2, a GPU with Vulkan 1.3).

### 5.2 Build and run

1. Fetch the SDK files: [§1.4](#14-getting-the-sdk-files).
2. Build as the README says (setup script, game files, `make`). `upscale.c` is compiled with `-fms-extensions` (a per-file flag in the Makefile) for the crash guard; nothing else changes.
3. After a build, `build/` holds `fe3hrecomp.exe` and, next to it, `amd_fidelityfx_upscaler_vk.dll` and `nvngx_dlss.dll`. The Makefile copies them on every build, and `make dist` puts them in the release folder. They must stay next to the exe ([§1.3](#13-dlls-that-must-sit-next-to-the-exe)).
4. Start the game, open the settings (F1) and choose the upscaler on the Video tab ([§5.3](#53-settings)).

A build of this code from a copy of the source tree, with the SDK files fetched as in §1.4, gave an exe and the two DLLs, and ran DLSS and the fallback cases in [§3.3](#33-what-was-tested). **Not tried:** a build from a fresh clone of the repository itself.

### 5.3 Settings

Video tab (Windows):

| Row | What it does with a temporal upscaler chosen |
|---|---|
| Upscaler | Bilinear, AMD FSR 1, AMD FSR 3, AMD FSR 4, NVIDIA DLSS |
| Upscaler quality | Native (DLAA with DLSS, Native AA with FSR), Quality, Balanced, Performance, Ultra Performance: the render size as a share of the display. Greyed out unless a temporal upscaler is chosen |
| Internal resolution | Greyed out: Upscaler quality sets the render size instead |
| Anti-aliasing | Greyed out: the upscalers anti-alias the image themselves |
| Sharpening | RCAS after the upscaler. Default leaves a Native image alone; Low and High sharpen it too |

The same settings in `fe3hrecomp.ini`:

| Key | Values | Default |
|---|---|---|
| `upscaler` | `bilinear`, `fsr1`, `fsr3`, `fsr4`, `dlss` | `fsr1` (Windows) |
| `upscaler_quality` | `native`, `quality`, `balanced`, `performance`, `ultra_performance` | `quality` |

Render size as a share of the display: Quality 67%, Balanced 59%, Performance 50%, Ultra Performance 33%, Native 100%. At 4K those are 2560×1440, 2259×1271, 1920×1080, 1280×720 and 3840×2160. The `resolution` key has no effect while `upscaler` is `fsr3`, `fsr4` or `dlss`.

### 5.4 Switches

| Switch | Effect |
|---|---|
| `--upscaler-overlay` (command line) | A window with the target and render sizes, the upscaler in use (and the one chosen, if it fell back) and what ran on the last frame |
| `LARECOMP_NO_DLSS=1` | DLSS off; falls back to FSR 1 ([§3](#3-failure-and-fallback)) |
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
