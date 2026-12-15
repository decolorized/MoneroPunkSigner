// ctypes shim for sim_pc.py: the C PC endpoint (cpa1_pc.c) driven from the
// Python channel model and device of ColdPunk tools/audio_link.
// SPDX-License-Identifier: MIT
#include "cpa1_pc.h"
#include <stdlib.h>
#include <string.h>

static cpa1_pc_t* P;
// The device endpoint is not linked here; cpa1_pc.c does not need it.

int pc_new(unsigned pct) { if (P) cpa1_pc_destroy(P); P = cpa1_pc_create(NULL, pct, "MoneroPunkSigner"); return P != NULL; }
size_t pc_max(void) { return cpa1_pc_max_burst(); }
size_t pc_build(int16_t* out, size_t cap) { return cpa1_pc_build(P, out, cap); }
// The whole capture after our burst; returns the pause in ms or -1.
int pc_turn(const int16_t* x, size_t n, int* heard) {
    cpa1_scan_t s; cpa1_pc_scan_begin(&s);
    const cpa1_rx_t* rx = NULL;
    cpa1_scan_res_t r = n ? cpa1_pc_scan(P, &s, x, n, &rx) : CPA1_SCAN_MORE;
    bool hdr_fail = r == CPA1_SCAN_HDR_FAIL || (r == CPA1_SCAN_MORE && (!cpa1_pc_scan_waiting(&s) || s.bad));
    if (r == CPA1_SCAN_ANSWER) { *heard = 2; return cpa1_pc_turn_end(P, NULL, false); }   // v6.0
    *heard = r == CPA1_SCAN_BURST && rx->ok;
    return cpa1_pc_turn_end(P, r == CPA1_SCAN_BURST ? rx : NULL, hdr_fail);
}
int pc_send(const uint8_t* m, size_t n) { return cpa1_pc_send(P, m, n); }
size_t pc_recv(uint8_t* out, size_t cap) { return cpa1_pc_recv(P, out, cap); }
size_t pc_status_size(void) { return sizeof(cpa1_pc_status_t); }
void pc_status(cpa1_pc_status_t* st) { cpa1_pc_status(P, st); }
void pc_close(void) { cpa1_pc_close(P, 0); }
// the user types the code from the device screen (v2: in NEED_CODE; v1: after REVEAL)
int pc_code(const char* typed) { return (int)cpa1_pc_enter_code(P, typed); }
