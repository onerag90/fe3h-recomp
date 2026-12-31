// FE3H opens a Switch library applet both to visit the eShop and to handle a failed
// connection. Neither applet can launch here. Let the game finish its own dialogs.
#include <string.h>

#include "../hle.h"
#include "../sha256.h"
#include "offline.h"

HLE_FUNC("_ZN2nn2ec24ShowShopAddOnContentListEv", shop_add_on_content) {
    (void)c;
    LOG("[offline] Nintendo eShop unavailable\n");
}

HLE_FUNC("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", network_request_error) {
    c->x[0] = 0;  // false: don't retry. The game puts Online back to Off.
    LOG("[offline] network connection unavailable\n");
}

// The stock follow-ups assume a download or direct the player to Switch System Settings.
// Both dialogs use the game's localized message for disabled online functionality.
typedef struct { uint64_t off; size_t len; char text[64]; } Message;
static Message messages[12][2];
static uint64_t start, end;

RT_ON_RESET(offline_reset) { start = end = 0; }

static uint32_t word(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

// Two levels of (offset, size) pairs, then string offsets relative to the table at +20.
// Only called for the exact 1.2.0 file below.
static const char *message(const uint8_t *lang, int group, int id) {
    const uint8_t *table = lang + word(lang + 4 + 8 * group) + 20;
    return (const char *)table + word(table + 4 * id);
}

static void substitute(Message *m, const uint8_t *data, const char *dst, const char *src) {
    m->off = (const uint8_t *)dst - data;
    m->len = strlen(src) + 1;
    if (m->len > sizeof m->text || m->len > strlen(dst) + 1) m->len = 0;
    memcpy(m->text, src, m->len);
}

void offline_messages_init(uint64_t off, const uint8_t *data) {
    offline_reset();
    // Leave mods alone. The digest also pins the layout and all indices used below.
    Sha256 s;
    uint8_t digest[32];
    sha256_init(&s);
    sha256_update(&s, data, OFFLINE_MSG_SIZE);
    sha256_final(&s, digest);
    if (memcmp(digest, "\x44\xf6\x3f\xf5\x8b\x0b\xee\xd3\x19\xd0\x04\x1e\xfc\xbd\xe4\x0d"
                       "\x55\xfe\x80\xa2\xee\x59\xf9\xf8\xf9\x34\x60\xbd\x7d\x0f\x3e\x9f", 32)) return;
    for (int i = 0; i < 12; i++) {
        const uint8_t *lang = data + word(data + 4 + 8 * i);
        const char *disabled = message(lang, 1, 3121);
        substitute(&messages[i][0], data, message(lang, 3, 206), disabled);   // eShop
        substitute(&messages[i][1], data, message(lang, 1, 3752), disabled);  // Online
    }
    start = off;
    end = off + OFFLINE_MSG_SIZE;
}

// RomFS can split a string across reads or read across file boundaries.
void offline_messages_read(uint8_t *dst, uint64_t off, uint64_t size) {
    if (off >= end || off + size <= start) return;
    for (int i = 0; i < 12; i++) {
        for (int j = 0; j < 2; j++) {
            const Message *m = &messages[i][j];
            uint64_t pos = start + m->off;
            uint64_t a = off > pos ? off : pos;
            uint64_t b = off + size < pos + m->len ? off + size : pos + m->len;
            if (a < b) memcpy(dst + (a - off), m->text + (a - pos), b - a);
        }
    }
}
