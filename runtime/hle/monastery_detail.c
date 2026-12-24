#ifdef _WIN32
#include <windows.h>
#include <stdatomic.h>
#include <stdlib.h>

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

// (test, LARECOMP_NPC_DETAIL_LOG=1) every 10 s: how many distance checks were a Monastery character's (kept on the most
// detailed mesh), and how many models looked like a character's but weren't recognised as an active one
static void log_check(uint64_t model, bool kept) {
    static _Atomic uint32_t checks, npcs, others;
    static _Atomic uint64_t next;
    uint32_t type = 0;
    atomic_fetch_add(&checks, 1);
    if (kept) atomic_fetch_add(&npcs, 1);
    else if (model > 0xf10 && read_guest(model - 0xf10, &type, sizeof type) && type == 9 &&
             guest_value(model - 0xf10 + 64, 8) == model) atomic_fetch_add(&others, 1);
    uint64_t now = GetTickCount64(), due = atomic_load(&next);
    if (now < due || !atomic_compare_exchange_strong(&next, &due, now + 10000)) return;
    LOG("[npc detail] %u distance checks: %u of Monastery characters (full detail), %u of characters not recognised\n",
        atomic_exchange(&checks, 0), atomic_exchange(&npcs, 0), atomic_exchange(&others, 0));
}

uint32_t rt_monastery_npc_lod_distance(uint64_t model, uint32_t bits) {
    static _Atomic int log = -1;
    if (!settings_monastery_npc_detail_at_startup() || bits == 0 || bits >= UINT32_C(0x7f800000))
        return bits;
    bool kept = is_monastery_npc_model(model);
    if (log < 0) {
        const char *e = getenv("LARECOMP_NPC_DETAIL_LOG");
        log = e && atoi(e) != 0;
    }
    if (log) log_check(model, kept);
    return kept ? 0 : bits;
}
#endif
