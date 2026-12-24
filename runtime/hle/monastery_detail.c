#ifdef _WIN32
#include <windows.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

// Why a model isn't taken for an active Monastery character (MODEL_OK: it is), in the order the checks are made
enum { MODEL_OK, NO_ACTOR, BAD_INDEX, NOT_IN_SCENE, WRONG_SLOT, NO_ROW, NO_RECORD, NOT_ACTIVE, OTHER_SLOT, N_WHY };
static const char *const why_name[N_WHY] = {"recognised", "not a character", "index out of range", "not in its scene slot",
                                            "other slot in its own data", "no such row", "no record", "not active", "row has another slot"};
typedef struct { unsigned slot, row, rows, active, flags, alternate, registered; } NpcInfo;  // (for the test log)

// The selector is shared by other meshes. Require an embedded field actor model,
// its live scene slot, and its active Monastery field registration.
static int monastery_npc_check(uint64_t model, NpcInfo *n) {
    enum { MODEL_OFFSET = 0xf10, FIELD_ACTOR_TYPE = 9, SCENE_SLOTS = 1442, FIELD_ROWS = 500 };
    if (model < GUEST_LO + MODEL_OFFSET || model >= GUEST_HI)
        return NO_ACTOR;

    uint64_t wrapper = model - MODEL_OFFSET;
    uint64_t header[9];
    if (!read_guest(wrapper, header, sizeof header) || (uint32_t)header[0] != FIELD_ACTOR_TYPE ||
        header[8] != model || !header[4])
        return NO_ACTOR;

    unsigned slot = n->slot = (unsigned)(header[0] >> 32);
    unsigned row = n->row = (unsigned)(header[1] >> 32);
    if (slot >= SCENE_SLOTS || row >= FIELD_ROWS)
        return BAD_INDEX;

    uint64_t scene = guest_value(guest_value(0x7001aa7798ull, 8), 8);
    if (!scene || guest_value(scene + 0x118 + 8 * slot, 8) != wrapper)
        return NOT_IN_SCENE;

    uint64_t info = guest_value(header[4] + 8, 8);
    uint16_t own_slot;
    // (The slot only. The 16 bits after it aren't the slot's generation: the game takes that from the scene's table when
    // it makes a handle. Comparing them held only while a slot was in its first use, so no character was recognised any
    // more after a while. The slot pointing back at this actor, above, already means that it is the live one.)
    if (!info || !read_guest(info + 4, &own_slot, sizeof own_slot) || own_slot != slot)
        return WRONG_SLOT;

    uint64_t world = guest_value(guest_value(0x7001aa9298ull, 8), 8);
    if (world) n->rows = (unsigned)guest_value(world + 0xfa8, 4);
    if (!world || row >= n->rows)
        return NO_ROW;

    uint64_t record = guest_value(world + 8 + 8 * row, 8);
    uint64_t descriptor = guest_value(record, 8);
    if (!descriptor)
        return NO_RECORD;
    n->active = (unsigned)guest_value(record + 8, 1);
    n->flags = (unsigned)guest_value(record + 0xd2, 1);
    uint8_t alternate = 0;
    uint16_t registered_slot = 0;
    bool known = read_guest(descriptor + 0x6c, &alternate, sizeof alternate) &&
                 read_guest(descriptor + (alternate ? 0x1e : 0x1c), &registered_slot, sizeof registered_slot);
    n->alternate = alternate;
    n->registered = registered_slot;
    if (!n->active || !(n->flags & 8))
        return NOT_ACTIVE;
    return known && registered_slot == slot ? MODEL_OK : OTHER_SLOT;
}

// (test, LARECOMP_NPC_DETAIL_LOG=1) every 10 s: how many distance checks were a Monastery character's (kept on the most
// detailed mesh), and why the others weren't; and each time a model that was recognised no longer is (first 60)
static void log_check(uint64_t model, int why, const NpcInfo *n) {
    static SRWLOCK lock = SRWLOCK_INIT;
    static struct { uint64_t model; int why; } seen[256];
    static uint32_t count[N_WHY];
    static uint64_t next;
    static int nseen, nlog;
    if (why == NO_ACTOR) return;
    AcquireSRWLockExclusive(&lock);
    count[why]++;
    int i = 0;
    while (i < nseen && seen[i].model != model) i++;
    if (i == nseen && nseen < 256) { seen[i].model = model; seen[i].why = why; nseen++; }
    else if (i < nseen && seen[i].why != why) {
        if (nlog++ < 60)
            LOG("[npc detail] a character: %s -> %s (slot %u, row %u of %u, active %u, flags %02x, alternate %u, its row's slot %u)\n",
                why_name[seen[i].why], why_name[why], n->slot, n->row, n->rows, n->active, n->flags, n->alternate, n->registered);
        seen[i].why = why;
    }
    uint64_t now = GetTickCount64();
    if (now >= next) {
        char b[320];
        int at = 0;
        b[0] = 0;
        for (int k = BAD_INDEX; k < N_WHY; k++)
            if (count[k]) at += snprintf(b + at, sizeof b - (size_t)at, "%s %u %s", at ? "," : "", count[k], why_name[k]);
        LOG("[npc detail] %u checks of characters recognised; not:%s\n", count[MODEL_OK], at ? b : " none");
        memset(count, 0, sizeof count);
        next = now + 10000;
    }
    ReleaseSRWLockExclusive(&lock);
}

static bool env_on(const char *name) {
    const char *e = getenv(name);
    return e && atoi(e) != 0;
}

uint32_t rt_monastery_npc_lod_distance(uint64_t model, uint32_t bits) {
    static _Atomic int log = -1, wide = -1;
    if (!settings_monastery_npc_detail_at_startup() || bits == 0 || bits >= UINT32_C(0x7f800000))
        return bits;
    if (log < 0) {
        log = env_on("LARECOMP_NPC_DETAIL_LOG");
        wide = env_on("LARECOMP_NPC_DETAIL_WIDE");
        if (wide) LOG("[npc detail] every character in the scene, registered or not (LARECOMP_NPC_DETAIL_WIDE=1)\n");
    }
    NpcInfo n = {0};
    int why = monastery_npc_check(model, &n);
    if (log) log_check(model, why, &n);
    // (test, LARECOMP_NPC_DETAIL_WIDE=1: any live character model in its scene slot will do)
    return why == MODEL_OK || (wide > 0 && why >= WRONG_SLOT) ? 0 : bits;
}
#endif
