AMD FidelityFX API headers (MIT, see LICENSE.txt), from the
[FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) v2.4.0, unchanged:
`api/include/ffx_api.h`, `ffx_api_types.h`, `vk/ffx_api_vk.h`, `upscalers/include/ffx_upscale.h`.

They are only the interface to AMD's upscaler DLL (`amd_fidelityfx_upscaler_vk.dll`, AMD FSR 3 / FSR 4), which is
not in this repository or the releases: it is AMD's, under AMD's own licence. `tools/fetch_ffx_sdk.sh` fetches it
after you accept that licence (upscaling.md).
