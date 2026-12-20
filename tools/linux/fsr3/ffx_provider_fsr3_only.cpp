// Registers only the MIT-licensed FSR 3.1.6 upscaler provider for native Linux builds.
#include "ffx_provider_fsr3upscale.h"

#include <array>

ffxProvider *GetProvider(ffxStructType_t descType, uint64_t overrideId, void *device,
                         std::optional<ffxProviderExternal> &extProviderSlot) {
    static const std::array<ffxProvider *, 1> providers = {&ffxProvider_FSR3Upscale::GetInstance()};
    return GetProvider(descType, overrideId, device, extProviderSlot, providers);
}

uint64_t GetProviderVersions(ffxStructType_t descType, void *device, uint64_t capacity, uint64_t *versionIds,
                             const char **versionNames, std::optional<ffxProviderExternal> &extProviderSlot) {
    static const std::array<ffxProvider *, 1> providers = {&ffxProvider_FSR3Upscale::GetInstance()};
    return GetProviderVersions(descType, device, capacity, versionIds, versionNames, extProviderSlot, providers);
}
