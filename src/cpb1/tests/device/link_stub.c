// See link.h: protocol-3 message builder (ble_link.md §9.1) for the device
// copy in tests, plus mw_random_bytes (the test gives the device its own
// generator through the port, this one is never used).
// SPDX-License-Identifier: MIT
#include "link.h"
#include <string.h>
#include <stdlib.h>
#include "crypto/hash.h"

static void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

mw_err_t mw_link_msg_build(uint8_t cmd, uint8_t arg, const uint8_t* payload,
                           uint32_t len, uint8_t* out, size_t cap, size_t* out_len) {
    static const uint8_t magic[8] = {0x4D, 0x57, 0x50, 0x4B, 0xC7, 0x3A, 0x5E, 0x91};
    if (cap < (size_t)len + MW_LINK_OVERHEAD) return MW_ERR_TOO_MANY;
    memcpy(out, magic, 8);
    out[8] = 3; out[9] = cmd; out[10] = arg; out[11] = 0;
    put32(out + 12, len);
    put32(out + 16, mw_crc32(out, 16));
    if (len) memcpy(out + 20, payload, len);
    put32(out + 20 + len, mw_crc32(out, 20 + (size_t)len));
    if (out_len) *out_len = (size_t)len + MW_LINK_OVERHEAD;
    return MW_OK;
}

void mw_random_bytes(void* out, size_t len) { abort(); (void)out; (void)len; }
