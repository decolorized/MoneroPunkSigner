// Test only: the device of firmware 0.3.38-0.3.39 (handshake v1: commit + SAS
// + «Совпадает», audio_link.md §10.7), so the PC side can be tested against
// old devices too. transfer/ here = the 0.3.39 files cpa1.h and cpa1_link.c,
// unchanged (copied 2026-12-12, before 0.3.40). Its public names are renamed
// so that it links next to the 0.3.40 device of ../transfer/; the modem and
// FEC (wire format unchanged) are the current ones.
//
// SPDX-License-Identifier: MIT
#define cpa1_dev_build       v1_cpa1_dev_build
#define cpa1_dev_create      v1_cpa1_dev_create
#define cpa1_dev_destroy     v1_cpa1_dev_destroy
#define cpa1_dev_keep_link   v1_cpa1_dev_keep_link
#define cpa1_dev_max_burst   v1_cpa1_dev_max_burst
#define cpa1_dev_on_burst    v1_cpa1_dev_on_burst
#define cpa1_dev_reset       v1_cpa1_dev_reset
#define cpa1_dev_rx_masks    v1_cpa1_dev_rx_masks
#define cpa1_dev_status      v1_cpa1_dev_status
#define cpa1_dev_tick        v1_cpa1_dev_tick
#define cpa1_dev_user_answer v1_cpa1_dev_user_answer
#define cpa1_max_level_dbfs  v1_cpa1_max_level_dbfs
#include "transfer/cpa1_link.c"

#include "dev_v1.h"

void* dev_v1_create(size_t (*handle)(const uint8_t*, size_t, uint8_t*, size_t)) {
    cpa1_dev_port_t port;
    memset(&port, 0, sizeof port);
    port.handle = handle;
    return cpa1_dev_create(&port, 70);
}
void dev_v1_destroy(void* d) { cpa1_dev_destroy((cpa1_dev_t*)d); }
bool dev_v1_on_burst(void* d, const cpa1_rx_t* r, uint32_t now_ms) { return cpa1_dev_on_burst((cpa1_dev_t*)d, r, now_ms); }
size_t dev_v1_build(void* d, int16_t* out, size_t cap) { return cpa1_dev_build((cpa1_dev_t*)d, out, cap); }
const uint8_t* const* dev_v1_rx_masks(void* d) { return cpa1_dev_rx_masks((cpa1_dev_t*)d); }
void dev_v1_answer(void* d, bool match) { cpa1_dev_user_answer((cpa1_dev_t*)d, match); }
int dev_v1_state(void* d, char sas[8], uint8_t* abort_reason) {
    cpa1_status_t st;
    cpa1_dev_status((cpa1_dev_t*)d, &st);
    memcpy(sas, st.sas, 8);
    if (abort_reason) *abort_reason = st.abort_reason;
    switch (st.state) {
    case CPA1_S_LISTEN:    return DEV_V1_LISTEN;
    case CPA1_S_HANDSHAKE: return DEV_V1_HANDSHAKE;
    case CPA1_S_SAS:       return DEV_V1_SAS;
    case CPA1_S_READY:     return DEV_V1_READY;
    case CPA1_S_ABORTED:   return DEV_V1_ABORTED;
    default:               return DEV_V1_CLOSED;
    }
}
