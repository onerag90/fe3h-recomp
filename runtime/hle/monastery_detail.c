#ifdef _WIN32
#include <windows.h>

#include "../rt.h"
#include "../settings.h"

static bool read_guest(uint64_t address, void *value, size_t size) {
    if (address < GUEST_LO || address >= GUEST_HI || size > GUEST_HI - address)
        return false;
    SIZE_T read = 0;
    return ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)address, value, size, &read)
        && read == size;
}

static uint64_t guest_value(uint64_t address, size_t size) {
    uint64_t value = 0;
    return read_guest(address, &value, size) ? value : 0;
}

// The selector is shared by other meshes. Require an embedded field actor model,
// its live scene slot and generation, and its active Monastery field registration.
static bool is_monastery_npc_model(uint64_t model) {
    enum { MODEL_OFFSET = 0xf10, FIELD_ACTOR_TYPE = 9, SCENE_SLOTS = 1442, FIELD_ROWS = 500 };
    if (model < GUEST_LO + MODEL_OFFSET || model >= GUEST_HI)
        return false;

    uint64_t wrapper = model - MODEL_OFFSET;
    uint64_t header[9];
    if (!read_guest(wrapper, header, sizeof header) || (uint32_t)header[0] != FIELD_ACTOR_TYPE ||
        header[8] != model || !header[4])
        return false;

    unsigned slot = (unsigned)(header[0] >> 32);
    unsigned row = (unsigned)(header[1] >> 32);
    if (slot >= SCENE_SLOTS || row >= FIELD_ROWS)
        return false;

    uint64_t scene = guest_value(guest_value(0x7001aa7798ull, 8), 8);
    if (!scene || guest_value(scene + 0x118 + 8 * slot, 8) != wrapper)
        return false;

    uint64_t info = guest_value(header[4] + 8, 8);
    uint32_t handle;
    uint16_t generation;
    if (!info || !read_guest(info + 4, &handle, sizeof handle) || (handle & 0xffff) != slot ||
        !read_guest(scene + 0x14508 + 2 * slot, &generation, sizeof generation) ||
        (handle >> 16) != generation)
        return false;

    uint64_t world = guest_value(guest_value(0x7001aa9298ull, 8), 8);
    if (!world || row >= guest_value(world + 0xfa8, 4))
        return false;

    uint64_t record = guest_value(world + 8 + 8 * row, 8);
    uint64_t descriptor = guest_value(record, 8);
    if (!descriptor || !guest_value(record + 8, 1) || !(guest_value(record + 0xd2, 1) & 8))
        return false;

    uint8_t alternate;
    uint16_t registered_slot;
    return read_guest(descriptor + 0x6c, &alternate, sizeof alternate) &&
           read_guest(descriptor + (alternate ? 0x1e : 0x1c), &registered_slot, sizeof registered_slot) &&
           registered_slot == slot;
}

uint32_t rt_monastery_npc_lod_distance(uint64_t model, uint32_t bits) {
    if (!settings_monastery_npc_detail_at_startup() || bits == 0 || bits >= UINT32_C(0x7f800000))
        return bits;
    return is_monastery_npc_model(model) ? 0 : bits;
}
#endif
