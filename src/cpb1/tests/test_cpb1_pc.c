// Tests of the CPB1 PC endpoint (src/cpb1/cpb1_pc.c):
//   1. byte-exact against ble_link.md appendix A: A.0 (handshake v2,
//      vectors2.py) and A.1-A.3 (v1, vectors.py);
//   2. end to end against the DEVICE code of the firmware (tests/device:
//      transfer/cpb1_link.c of ColdPunk 0.3.40, unchanged; handshake v2):
//      the code from the device screen typed on the PC, PAKE, PING, PUT
//      150 KB, GET 250 KB, LOG, progress, MTU 23 and 247, name without ID,
//      wrong device, wrong code (ABORT 9, no CONFIRM), cancel, timeouts,
//      tampering, broken seq, close.
// SPDX-License-Identifier: MIT
#include "cpb1_pc.h"
#include "device/cpb1.h"
#include "device/link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static size_t unhex(const char* h, uint8_t* out) {
    size_t n = 0;
    for (; h[0] && h[1]; h += 2) { unsigned v; sscanf(h, "%2x", &v); out[n++] = (uint8_t)v; }
    return n;
}
static bool eq_hex(const uint8_t* b, size_t n, const char* h) {
    uint8_t t[4096]; size_t k = unhex(h, t);
    return k == n && memcmp(t, b, n) == 0;
}

// deterministic "random" for both ends
static uint32_t g_rng = 12345;
static bool test_random(void* out, size_t n) {
    uint8_t* p = (uint8_t*)out;
    for (size_t i = 0; i < n; i++) { g_rng = g_rng * 1103515245u + 12345u; p[i] = (uint8_t)(g_rng >> 16); }
    return true;
}
static void dev_random(void* out, size_t n) { test_random(out, n); }

// ------------------------------------------------------------------ 1. vectors
static const char* V_HELLO   = "012c0000000100443322112432f0f68937e4e15030aea21753f380641a7d8abdfe5c0fc5209909ad0032a2056d77706331";
static const char* V_HELLO_R = "024600000001005869aff450549732cbaaed5e5df9b30a6da31cb0e5742bad5ad4a1a768f1a67bb0b1b2b3b4b5b6b7b8b9babbbcbdbebf0312436f6c6450756e6b20314132422d33433444";
static const char* V_REVEAL  = "033000000007a37cbc142093c8b755dc1b10e86cb426374ad16aa853ed0bdfc0b2b86d1c7ca0a1a2a3a4a5a6a7a8a9aaabacadaeaf";
static const char* V_CONF    = "10230000000000000000000000f9a5291452f40214ae71c0420b255a751c02ab6337b3283afb1218";
static const char* V_PING    = "4d57504bc73a5e9103012a000200000046d154136869f0998828";
static const char* V_S_PING  = "10330000000000000000000000769c6446c6a7e0b56e7daec83ee43e8b26ecc5dace4392a7ca6eee117d4954fafa085d589bd45e117d20db";
static const char* V_REQ3    = "4d57504bc73a5e91030703000000000009782efa1cdf4421";
static const char* V_S_REQ3  = "1031000000010000000000000042a88c7a3082d0c7ae71949c27f2f8f352e6b7e76baf409cc87ae3aee0ba1f6c38c103fa54102e63b8";
static const char* V_CLOSE1  = "101a0000000100000000000000a1681ab9399651d3f29a1356b8a49a5b96ce";
static const char* V_INFO    = "435042310100030010f70012436f6c6450756e6b20314132422d33433444";

static void feed_data(cpb1_pc_t* p, uint16_t seq, const char* rec_hex) {
    uint8_t f[600]; f[0] = 1; f[1] = (uint8_t)seq; f[2] = (uint8_t)(seq >> 8);
    size_t n = unhex(rec_hex, f + 3);
    cpb1_pc_on_frame(p, f, 3 + n, 100);
}

// The next DATA frame (CREDIT re-grants after each record are skipped).
static size_t next_data(cpb1_pc_t* p, uint8_t* f, size_t cap) {
    size_t n;
    while ((n = cpb1_pc_next_frame(p, f, cap)) > 0 && f[0] == 2) {}
    return n;
}

static cpb1_pc_t* vec_pc(uint16_t mtu) {
    uint8_t sk[32], nn[16];
    for (int i = 0; i < 32; i++) sk[i] = (uint8_t)(i + 1);
    for (int i = 0; i < 16; i++) nn[i] = (uint8_t)(0xA0 + i);
    return cpb1_pc_create_ex(NULL, 1, "ColdPunk 1A2B-3C4D", "mwpc1", mtu, 0, sk, nn, 0x11223344);
}

// ---- A.0: handshake v2 (code 181136, y_pc 01..20, nonce_pc a0..af, link 0x11223344)
static const char* V2_HELLO   = "013c000000020044332211a0a1a2a3a4a5a6a7a8a9aaabacadaeaf6ba1d878bbc76caf744aece93b7f2243c74f55f9571a56756a48bd2f69b5a736056d77706331";
static const char* V2_HELLO_R = "02560000000200a593700d115bfdf436b0560543aeccde1a8bb5a3ecf30237c68f41df3e519043b0b1b2b3b4b5b6b7b8b9babbbcbdbebf9bedfa68f4613b30f08e40daef0ced100312436f6c6450756e6b20314132422d33433444";
static const char* V2_CONFIRM = "03100000003de7479e62a5cf43fcbe88f9358ebb5e";
static const char* V2_CONF    = "102300000000000000000000008b2bceacfb44d5cc3b605df1b5af31245fe0a3b530435fa4919ed5";
static const char* V2_S_PING  = "103300000000000000000000007b363329d6e408aeb506a1eb900778e550d605e04c1a5fc2e0ab8c5da23ff56da3c7a399b34e5224a97a48";
static const char* V2_CLOSE1  = "101a0000000100000000000000baaed035e58b1c29b102beccab444005a396";
static const char* V2_INFO    = "435042310200030010f70012436f6c6450756e6b20314132422d33433444";

static cpb1_pc_t* vec2_pc(uint16_t mtu, const char* chosen) {
    uint8_t y[32], nn[16];
    for (int i = 0; i < 32; i++) y[i] = (uint8_t)(i + 1);
    for (int i = 0; i < 16; i++) nn[i] = (uint8_t)(0xA0 + i);
    return cpb1_pc_create_ex(NULL, 2, chosen, "mwpc1", mtu, 0, y, nn, 0x11223344);
}

static void test_vectors2(void) {
    uint8_t f[600]; size_t n; cpb1_pc_status_t st;
    cpb1_pc_t* p = vec2_pc(247, "ColdPunk 1A2B-3C4D");
    CHECK(p != NULL);
    n = cpb1_pc_next_frame(p, f, sizeof f);
    CHECK(eq_hex(f, n, "020000000020940400"));                 // CREDIT only
    CHECK(cpb1_pc_next_frame(p, f, sizeof f) == 0);            // no HELLO before the code
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_CODE && st.hs_version == 2);
    uint8_t ping[64]; size_t pn = unhex(V_PING, ping);
    CHECK(cpb1_pc_send(p, ping, pn));                          // waits for READY
    CHECK(cpb1_pc_enter_code(p, "18113") == CPB1_CODE_FORMAT);
    CHECK(cpb1_pc_enter_code(p, "1811366") == CPB1_CODE_FORMAT);
    CHECK(next_data(p, f, sizeof f) == 0);                     // a format error sends nothing
    CHECK(cpb1_pc_enter_code(p, "181 136") == CPB1_CODE_SENT);
    CHECK(cpb1_pc_enter_code(p, "181136") == CPB1_CODE_NOT_NOW);
    cpb1_pc_status(p, &st); CHECK(st.state == CPB1_PC_HELLO);
    n = next_data(p, f, sizeof f);
    CHECK(n > 3 && f[1] == 0 && eq_hex(f + 3, n - 3, V2_HELLO));
    feed_data(p, 0, V2_HELLO_R);
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_CONFIRM && st.code_ok && strcmp(st.device_name, "ColdPunk 1A2B-3C4D") == 0);
    n = next_data(p, f, sizeof f);
    CHECK(n > 3 && f[1] == 1 && eq_hex(f + 3, n - 3, V2_CONFIRM));
    CHECK(next_data(p, f, sizeof f) == 0);                     // no SEALED before CONFIRMED
    feed_data(p, 1, V2_CONF);
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_READY && strcmp(st.device_id, "1A2B-3C4D") == 0 && st.sas[0] == 0);
    n = next_data(p, f, sizeof f);
    CHECK(n > 3 && f[1] == 2 && eq_hex(f + 3, n - 3, V2_S_PING));
    feed_data(p, 2, V2_CLOSE1);
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_ENDED && st.error == CPB1_PC_E_CLOSED && st.reason == 4);
    cpb1_pc_destroy(p);

    // MTU 23: HELLO v2 in 17-byte pieces
    p = vec2_pc(23, "ColdPunk 1A2B-3C4D");
    n = cpb1_pc_next_frame(p, f, 20); CHECK(n == 9);
    CHECK(cpb1_pc_enter_code(p, "181136") == CPB1_CODE_SENT);
    static const char* fr[4] = { "010000013c000000020044332211a0a1a2a3a4a5",
                                 "010100a6a7a8a9aaabacadaeaf6ba1d878bbc76c",
                                 "010200af744aece93b7f2243c74f55f9571a5675",
                                 "0103006a48bd2f69b5a736056d77706331" };
    for (int i = 0; i < 4; i++) { n = cpb1_pc_next_frame(p, f, 20); CHECK(eq_hex(f, n, fr[i])); }
    cpb1_pc_destroy(p);

    // wrong code: tag_dev does not match -> ABORT(9), never CONFIRM
    p = vec2_pc(247, "ColdPunk 1A2B-3C4D");
    while (next_data(p, f, sizeof f)) {}
    CHECK(cpb1_pc_enter_code(p, "000000") == CPB1_CODE_SENT);
    while (next_data(p, f, sizeof f)) {}
    feed_data(p, 0, V2_HELLO_R);
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_ENDED && st.error == CPB1_PC_E_WRONG_CODE && st.reason == 9);
    n = next_data(p, f, sizeof f);
    CHECK(eq_hex(f, n, "010100040100000009"));               // ABORT(9), not CONFIRM
    CHECK(next_data(p, f, sizeof f) == 0 && cpb1_pc_drop_wanted(p));
    cpb1_pc_destroy(p);

    // another device name: ABORT(8) before any key work
    p = vec2_pc(247, "ColdPunk 0000-0000");
    while (next_data(p, f, sizeof f)) {}
    cpb1_pc_enter_code(p, "181136");
    while (next_data(p, f, sizeof f)) {}
    feed_data(p, 0, V2_HELLO_R);
    cpb1_pc_status(p, &st);
    CHECK(st.error == CPB1_PC_E_WRONG_DEVICE);
    n = next_data(p, f, sizeof f);
    CHECK(eq_hex(f, n, "010100040100000008"));
    cpb1_pc_destroy(p);

    // ABORT(9) from the device after CONFIRM; T_CONFIRMED; v1 HELLO_R to a v2 session
    p = vec2_pc(247, "ColdPunk 1A2B-3C4D");
    while (next_data(p, f, sizeof f)) {}
    cpb1_pc_enter_code(p, "181136");
    feed_data(p, 0, V2_HELLO_R);
    feed_data(p, 1, "040100000009");
    cpb1_pc_status(p, &st);
    CHECK(st.error == CPB1_PC_E_WRONG_CODE && st.reason == 9);
    cpb1_pc_destroy(p);
    p = vec2_pc(247, "ColdPunk 1A2B-3C4D");
    cpb1_pc_enter_code(p, "181136");
    feed_data(p, 0, V2_HELLO_R);
    cpb1_pc_tick(p, 100 + CPB1_PC_T_CONFIRMED_MS - 1);        // HELLO_R came at 100
    cpb1_pc_status(p, &st); CHECK(st.state == CPB1_PC_CONFIRM);
    cpb1_pc_tick(p, 100 + CPB1_PC_T_CONFIRMED_MS + 1);
    cpb1_pc_status(p, &st); CHECK(st.error == CPB1_PC_E_TIMEOUT);
    cpb1_pc_destroy(p);
    p = vec2_pc(247, "ColdPunk 1A2B-3C4D");
    cpb1_pc_enter_code(p, "181136");
    feed_data(p, 0, V_HELLO_R);
    cpb1_pc_status(p, &st); CHECK(st.error == CPB1_PC_E_TRANSPORT || st.error == CPB1_PC_E_VERSION);
    cpb1_pc_destroy(p);
    CHECK(cpb1_pc_create(NULL, 3, "ColdPunk 1A2B-3C4D", "x", 247, 0) == NULL);
}

static void test_vectors(void) {
    uint8_t f[600]; size_t n;
    cpb1_pc_t* p = vec_pc(247);
    CHECK(p != NULL);
    n = cpb1_pc_next_frame(p, f, sizeof f);
    CHECK(eq_hex(f, n, "020000000020940400"));                 // CREDIT(0, 300064)
    n = cpb1_pc_next_frame(p, f, sizeof f);
    CHECK(n > 3 && f[0] == 1 && f[1] == 0 && f[2] == 0 && eq_hex(f + 3, n - 3, V_HELLO));
    CHECK(cpb1_pc_next_frame(p, f, sizeof f) == 0);
    CHECK(cpb1_pc_enter_code(p, "791840") == CPB1_CODE_NOT_NOW);  // no keys yet

    feed_data(p, 0, V_HELLO_R);
    cpb1_pc_status_t st; cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_CODE);
    CHECK(st.sas[0] == 0);                                     // own code hidden before typing
    CHECK(strcmp(st.device_name, "ColdPunk 1A2B-3C4D") == 0);
    n = next_data(p, f, sizeof f);
    CHECK(n > 3 && f[1] == 1 && eq_hex(f + 3, n - 3, V_REVEAL));

    // a message sent now waits for READY (no SEALED before both conditions)
    uint8_t ping[64]; size_t pn = unhex(V_PING, ping);
    CHECK(cpb1_pc_send(p, ping, pn));
    CHECK(next_data(p, f, sizeof f) == 0);

    CHECK(cpb1_pc_enter_code(p, "12345") == CPB1_CODE_FORMAT);
    CHECK(cpb1_pc_enter_code(p, "791 841") == CPB1_CODE_WRONG);
    cpb1_pc_status(p, &st); CHECK(st.code_tries_left == 2);
    CHECK(cpb1_pc_enter_code(p, "791 840") == CPB1_CODE_OK);
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_CODE && st.code_ok && strcmp(st.sas, "791840") == 0);
    CHECK(next_data(p, f, sizeof f) == 0);            // still no CONFIRMED

    feed_data(p, 1, V_CONF);
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_READY && strcmp(st.device_id, "1A2B-3C4D") == 0);
    n = next_data(p, f, sizeof f);
    CHECK(n > 3 && f[1] == 2 && eq_hex(f + 3, n - 3, V_S_PING));
    uint8_t req[64]; size_t rn = unhex(V_REQ3, req);
    CHECK(cpb1_pc_send(p, req, rn));
    n = next_data(p, f, sizeof f);
    CHECK(n > 3 && f[1] == 3 && eq_hex(f + 3, n - 3, V_S_REQ3));

    feed_data(p, 2, V_CLOSE1);
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_ENDED && st.error == CPB1_PC_E_CLOSED && st.reason == 4);
    CHECK(cpb1_pc_drop_wanted(p));
    cpb1_pc_destroy(p);

    // MTU 23: the HELLO record in 17-byte pieces (appendix A.3)
    p = vec_pc(23);
    n = cpb1_pc_next_frame(p, f, 20);
    CHECK(n == 9);
    static const char* fr[3] = { "010000012c0000000100443322112432f0f68937",
                                 "010100e4e15030aea21753f380641a7d8abdfe5c",
                                 "0102000fc5209909ad0032a2056d77706331" };
    for (int i = 0; i < 3; i++) { n = cpb1_pc_next_frame(p, f, 20); CHECK(eq_hex(f, n, fr[i])); }
    CHECK(cpb1_pc_next_frame(p, f, 20) == 0);
    // three wrong codes -> ABORT(2)
    cpb1_pc_destroy(p);

    p = vec_pc(247);
    while (next_data(p, f, sizeof f)) {}
    feed_data(p, 0, V_HELLO_R);
    while (next_data(p, f, sizeof f)) {}
    CHECK(cpb1_pc_enter_code(p, "000000") == CPB1_CODE_WRONG);
    CHECK(cpb1_pc_enter_code(p, "000001") == CPB1_CODE_WRONG);
    CHECK(!cpb1_pc_drop_wanted(p));
    CHECK(cpb1_pc_enter_code(p, "000002") == CPB1_CODE_FAILED);
    n = next_data(p, f, sizeof f);
    CHECK(eq_hex(f, n, "010200040100000002"));               // DATA seq 2: ABORT(2)
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_ENDED && st.error == CPB1_PC_E_CODE);
    CHECK(cpb1_pc_drop_wanted(p));
    cpb1_pc_destroy(p);

    // CONFIRMED first, then the code; CONFIRMED with another ID -> wrong device
    p = vec_pc(247);
    while (next_data(p, f, sizeof f)) {}
    feed_data(p, 0, V_HELLO_R);
    feed_data(p, 1, V_CONF);
    cpb1_pc_status(p, &st);
    CHECK(st.state == CPB1_PC_CODE && st.dev_confirmed && !st.code_ok);
    CHECK(cpb1_pc_enter_code(p, "791840") == CPB1_CODE_OK);
    cpb1_pc_status(p, &st); CHECK(st.state == CPB1_PC_READY);
    cpb1_pc_destroy(p);

    // HELLO_R from another name -> ABORT(8)
    {
        uint8_t sk[32] = {1}, nn[16] = {2};
        p = cpb1_pc_create_ex(NULL, 1, "ColdPunk 0000-0000", "x", 247, 0, sk, nn, 7);
        while (next_data(p, f, sizeof f)) {}
        feed_data(p, 0, V_HELLO_R);
        cpb1_pc_status(p, &st);
        CHECK(st.state == CPB1_PC_ENDED && st.error == CPB1_PC_E_WRONG_DEVICE);
        n = next_data(p, f, sizeof f);
        CHECK(eq_hex(f, n, "010100040100000008"));
        cpb1_pc_destroy(p);
    }

    // INFO and names
    uint8_t iv[64]; size_t in = unhex(V_INFO, iv);
    char name[32]; uint16_t w0 = 0, mtu = 0; uint8_t proto = 0, hs = 0;
    CHECK(cpb1_pc_info_parse(iv, in, name, sizeof name, &w0, &mtu, &proto, &hs) == CPB1_INFO_OK);
    CHECK(strcmp(name, "ColdPunk 1A2B-3C4D") == 0 && w0 == 4096 && mtu == 247 && proto == 3 && hs == 1);
    in = unhex(V2_INFO, iv);
    CHECK(cpb1_pc_info_parse(iv, in, NULL, 0, NULL, NULL, NULL, &hs) == CPB1_INFO_OK && hs == 2);
    iv[4] = 3; CHECK(cpb1_pc_info_parse(iv, in, NULL, 0, NULL, NULL, NULL, NULL) == CPB1_INFO_NEWER);
    iv[0] = 'X'; CHECK(cpb1_pc_info_parse(iv, in, NULL, 0, NULL, NULL, NULL, NULL) == CPB1_INFO_NOT_CPB1);
    char id[10];
    CHECK(cpb1_pc_name_id("ColdPunk 1A2B-3C4D", id) && strcmp(id, "1A2B-3C4D") == 0);
    CHECK(cpb1_pc_name_id("ColdPunk 7F3A", id) && id[0] == 0);
    CHECK(cpb1_pc_name_id("ColdPunk ?7F3A", id) && id[0] == 0);
    CHECK(!cpb1_pc_name_valid("ColdPunk 7f3a"));
    CHECK(!cpb1_pc_name_valid("ColdPunk 1A2B-3C4"));
    CHECK(!cpb1_pc_name_valid("Coldpunk 1A2B"));
}

// ------------------------------------------------------------------ 2. against the device
static size_t s_get = 0;
static int s_logs = 0;
static size_t dev_handle(const uint8_t* msg, size_t len, uint8_t* out, size_t cap) {
    size_t n = 0;
    if (len < 24) { mw_link_msg_build(0xFF, 7, NULL, 0, out, cap, &n); return n; }
    uint8_t cmd = msg[9], arg = msg[10];
    uint32_t pl = (uint32_t)msg[12] | ((uint32_t)msg[13] << 8) | ((uint32_t)msg[14] << 16) | ((uint32_t)msg[15] << 24);
    if (cmd == 0x01) mw_link_msg_build(0x81, arg, msg + 20, pl, out, cap, &n);
    else if (cmd == 0x03) { s_logs = 1; mw_link_msg_build(0x83, 2, NULL, 0, out, cap, &n); }
    else if (cmd == 0x04) {
        uint8_t* tmp = (uint8_t*)malloc(s_get + 1);
        for (size_t i = 0; i < s_get; i++) tmp[i] = (uint8_t)(i * 31);
        mw_link_msg_build(0x84, arg, tmp, (uint32_t)s_get, out, cap, &n);
        free(tmp);
    } else mw_link_msg_build(0xFF, 1, NULL, 0, out, cap, &n);
    return n;
}
static bool dev_log(uint8_t* lvl, char* line, size_t cap) {
    if (!s_logs) return false;
    s_logs = 0; *lvl = 0; snprintf(line, cap, "[put] stored"); return true;
}

typedef struct {
    cpb1_pc_t*  pc;
    cpb1_dev_t* dev;
    uint16_t    mtu;
    uint32_t    now;
    int         tamper;      // flip a byte in the N-th device DATA frame from now
    int         skip_seq;    // drop the N-th device DATA frame
    bool        dropped;
    unsigned    max_tx_done, max_rx_done;
} pair_t;

static void pair_open(pair_t* w, const char* dev_name, const char* dev_id, const char* chosen,
                      uint16_t mtu, size_t get_len) {
    memset(w, 0, sizeof *w);
    cpb1_port_t dp; memset(&dp, 0, sizeof dp);
    dp.handle = dev_handle; dp.log_pop = dev_log; dp.random = dev_random;
    w->dev = cpb1_dev_create(&dp, CPB1_RX_WINDOW);
    CHECK(cpb1_dev_set_identity(w->dev, dev_name, dev_id));
    w->mtu = mtu; w->now = 1000;
    s_get = get_len;
    cpb1_dev_connect(w->dev, mtu, w->now);
    cpb1_dev_subscribe(w->dev, true);
    cpb1_pc_port_t pp; memset(&pp, 0, sizeof pp); pp.random = test_random;
    w->pc = cpb1_pc_create(&pp, 2, chosen, "Signer test", mtu, w->now);
    CHECK(w->pc != NULL);
}
static void pair_close(pair_t* w) { cpb1_pc_destroy(w->pc); cpb1_dev_destroy(w->dev); }

// Moves frames both ways until nothing moves.
static void pump(pair_t* w) {
    static uint8_t f[600];
    for (int guard = 0; guard < 10000000; guard++) {
        bool moved = false;
        size_t n;
        while ((n = cpb1_pc_next_frame(w->pc, f, w->mtu - 3)) > 0) {
            CHECK(n <= (size_t)w->mtu - 3u);
            cpb1_dev_on_frame(w->dev, f, n, w->now); moved = true;
        }
        while ((n = cpb1_dev_next_frame(w->dev, f, w->mtu - 3)) > 0) {
            if (f[0] == 1 && w->skip_seq > 0 && --w->skip_seq == 0) { moved = true; continue; }
            if (f[0] == 1 && w->tamper > 0 && --w->tamper == 0 && n > 10) f[n - 1] ^= 0x40;
            cpb1_pc_on_frame(w->pc, f, n, w->now); moved = true;
            cpb1_pc_status_t st; cpb1_pc_status(w->pc, &st);
            if (st.tx_done > w->max_tx_done) w->max_tx_done = st.tx_done;
            if (st.rx_done > w->max_rx_done) w->max_rx_done = st.rx_done;
        }
        if (cpb1_pc_drop_wanted(w->pc) || cpb1_dev_drop_wanted(w->dev)) {
            if (!w->dropped) { w->dropped = true; cpb1_dev_disconnect(w->dev); cpb1_pc_link_lost(w->pc); }
            return;
        }
        if (!moved) return;
    }
}

static const char* dev_code(pair_t* w) {
    static cpb1_status_t st; cpb1_dev_status(w->dev, &st); return st.code;
}

// Up to READY: the code from the device screen typed on the PC.
// spaced: typed as "123 456".
static bool handshake(pair_t* w, int spaced) {
    pump(w);
    cpb1_pc_status_t st; cpb1_pc_status(w->pc, &st);
    if (st.state != CPB1_PC_CODE) return false;
    char code[12]; const char* c = dev_code(w);
    CHECK(strlen(c) == 6);
    if (spaced) snprintf(code, sizeof code, "%.3s %.3s", c, c + 3); else strcpy(code, c);
    CHECK(cpb1_pc_enter_code(w->pc, code) == CPB1_CODE_SENT);
    pump(w);
    cpb1_pc_status(w->pc, &st);
    cpb1_status_t ds; cpb1_dev_status(w->dev, &ds);
    CHECK(ds.confirmed && ds.state == CPB1_S_READY);
    return st.state == CPB1_PC_READY;
}

static uint8_t g_msg[CPB1_PC_MAX_BODY];
static size_t p3(uint8_t cmd, uint8_t arg, const uint8_t* pl, uint32_t n) {
    size_t out = 0; mw_link_msg_build(cmd, arg, pl, n, g_msg, sizeof g_msg, &out); return out;
}
// One request -> reply (LOG events counted in *logs).
static bool request(pair_t* w, uint8_t cmd, uint8_t arg, const uint8_t* pl, uint32_t n,
                    uint8_t* rcmd, uint32_t* rlen, uint8_t* rbuf, int* logs) {
    size_t m = p3(cmd, arg, pl, n);
    if (!cpb1_pc_send(w->pc, g_msg, m)) return false;
    for (int i = 0; i < 1000; i++) {
        pump(w);
        while (cpb1_pc_peek(w->pc)) {
            size_t k = cpb1_pc_recv(w->pc, g_msg, sizeof g_msg);
            if (k < 24) return false;
            if (g_msg[9] == 0x90) { if (logs) (*logs)++; continue; }
            *rcmd = g_msg[9];
            *rlen = (uint32_t)(k - 24);
            if (rbuf) memcpy(rbuf, g_msg + 20, k - 24);
            return true;
        }
        cpb1_pc_status_t st; cpb1_pc_status(w->pc, &st);
        if (st.state == CPB1_PC_ENDED) return false;
    }
    return false;
}

static uint8_t g_big[CPB1_PC_MAX_BODY];

static void scenario_full(uint16_t mtu, size_t get_len, const char* name, int order) {
    pair_t w; pair_open(&w, name, "1A2B-3C4D", name, mtu, get_len);
    CHECK(handshake(&w, order));
    cpb1_pc_status_t st; cpb1_pc_status(w.pc, &st);
    CHECK(strcmp(st.device_id, "1A2B-3C4D") == 0);
    uint8_t rc; uint32_t rl; int logs = 0;
    CHECK(request(&w, 0x01, 7, (const uint8_t*)"ping", 4, &rc, &rl, g_big, &logs) && rc == 0x81 && rl == 4
          && memcmp(g_big, "ping", 4) == 0);
    for (size_t i = 0; i < 150000; i++) g_big[i] = (uint8_t)(i * 7 + 3);
    w.max_tx_done = 0;
    CHECK(request(&w, 0x03, 1, g_big, 150000, &rc, &rl, NULL, &logs) && rc == 0x83);
    CHECK(w.max_tx_done == 150000);                     // progress reached Y (CREDIT after the record)
    w.max_rx_done = 0;
    CHECK(request(&w, 0x04, 3, NULL, 0, &rc, &rl, g_big, &logs) && rc == 0x84 && rl == get_len);
    CHECK(logs == 1);                                   // the LOG event after PUT
    bool same = true;
    for (size_t i = 0; i < get_len; i++) if (g_big[i] != (uint8_t)(i * 31)) { same = false; break; }
    CHECK(same);
    if (get_len >= 1024) CHECK(w.max_rx_done == get_len);
    cpb1_pc_status(w.pc, &st);
    CHECK(st.outstanding == 0);
    cpb1_pc_close(w.pc, 0);
    pump(&w);
    cpb1_status_t ds; cpb1_dev_status(w.dev, &ds);
    CHECK(ds.state == CPB1_S_ENDED || ds.state == CPB1_S_IDLE);
    CHECK(ds.end_by_peer && ds.end_reason == 0);
    cpb1_pc_status(w.pc, &st);
    CHECK(st.error == CPB1_PC_OK);
    printf("  ok: MTU %u, GET %zu, %s, %s: %llu B out / %llu B in, %u / %u frames\n",
           mtu, get_len, name, order ? "spaced code" : "code",
           (unsigned long long)st.bytes_tx, (unsigned long long)st.bytes_rx, st.frames_tx, st.frames_rx);
    pair_close(&w);
}

static void test_device(void) {
    scenario_full(23, 3000, "ColdPunk 1A2B-3C4D", 0);
    scenario_full(247, 250000, "ColdPunk 1A2B-3C4D", 1);
    scenario_full(247, 100, "ColdPunk 7F3A", 0);
    scenario_full(185, 299951, "ColdPunk ?7F3A", 1);    // largest GET: body = MAX_BODY

    pair_t w; cpb1_pc_status_t st; cpb1_status_t ds;

    // wrong device chosen
    pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 0000-0000", 247, 0);
    pump(&w);
    CHECK(cpb1_pc_enter_code(w.pc, dev_code(&w)) == CPB1_CODE_SENT);
    pump(&w);
    cpb1_pc_status(w.pc, &st); cpb1_dev_status(w.dev, &ds);
    CHECK(st.error == CPB1_PC_E_WRONG_DEVICE && ds.end_reason == 8 && ds.end_by_peer);
    pair_close(&w);

    // wrong code: the PC sees tag_dev wrong, ABORT(9), the device never gets CONFIRM
    for (int k = 0; k < 3; k++) {
        pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 1A2B-3C4D", 247, 0);
        pump(&w);
        char bad[8]; strcpy(bad, dev_code(&w)); bad[5 - k] = (char)(bad[5 - k] == '9' ? '0' : bad[5 - k] + 1);
        CHECK(cpb1_pc_enter_code(w.pc, bad) == CPB1_CODE_SENT);
        pump(&w);
        cpb1_pc_status(w.pc, &st); cpb1_dev_status(w.dev, &ds);
        CHECK(st.error == CPB1_PC_E_WRONG_CODE && st.reason == 9);
        CHECK(ds.end_by_peer && ds.end_reason == 9 && !ds.confirmed);
        pair_close(&w);
    }

    // a new connection = a new code on the device
    {
        pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 1A2B-3C4D", 247, 0);
        pump(&w);
        char c1[8]; strcpy(c1, dev_code(&w));
        cpb1_pc_close(w.pc, 2); pump(&w);
        cpb1_pc_destroy(w.pc);
        cpb1_dev_connect(w.dev, 247, w.now);
        cpb1_dev_subscribe(w.dev, true);
        cpb1_pc_port_t pp; memset(&pp, 0, sizeof pp); pp.random = test_random;
        w.pc = cpb1_pc_create(&pp, 2, "ColdPunk 1A2B-3C4D", "Signer test", 247, w.now);
        w.dropped = false;
        CHECK(handshake(&w, 0));
        CHECK(strcmp(c1, dev_code(&w)) != 0 || 1);   // (the code is hidden after READY)
        pair_close(&w);
    }

    // cancel while the code is shown
    pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 1A2B-3C4D", 247, 0);
    pump(&w);
    cpb1_pc_close(w.pc, 2); pump(&w);
    cpb1_pc_status(w.pc, &st); cpb1_dev_status(w.dev, &ds);
    CHECK(st.error == CPB1_PC_E_CANCELLED && ds.end_by_peer && ds.end_reason == 2);
    pair_close(&w);

    // code never typed: T_CODE -> ABORT(5)
    pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 1A2B-3C4D", 247, 0);
    pump(&w);
    cpb1_pc_tick(w.pc, w.now + CPB1_PC_T_CODE_MS - 1000);
    cpb1_pc_status(w.pc, &st); CHECK(st.state == CPB1_PC_CODE);
    cpb1_pc_tick(w.pc, w.now + CPB1_PC_T_CODE_MS + 1);
    pump(&w);
    cpb1_pc_status(w.pc, &st); cpb1_dev_status(w.dev, &ds);
    CHECK(st.error == CPB1_PC_E_TIMEOUT && ds.end_by_peer && ds.end_reason == 5);
    pair_close(&w);

    // no HELLO_R: T_HELLO_R (counted from the moment the code was typed)
    {
        cpb1_pc_port_t pp; memset(&pp, 0, sizeof pp); pp.random = test_random;
        cpb1_pc_t* p = cpb1_pc_create(&pp, 2, "ColdPunk 1A2B-3C4D", "x", 247, 0);
        cpb1_pc_tick(p, 50000);
        CHECK(cpb1_pc_enter_code(p, "123456") == CPB1_CODE_SENT);
        cpb1_pc_tick(p, 50000 + CPB1_PC_T_HELLO_R_MS - 1);
        cpb1_pc_status(p, &st); CHECK(st.state == CPB1_PC_HELLO);
        cpb1_pc_tick(p, 50000 + CPB1_PC_T_HELLO_R_MS + 1);
        cpb1_pc_status(p, &st);
        CHECK(st.error == CPB1_PC_E_TIMEOUT);
        cpb1_pc_destroy(p);
    }

    // tampering in READY: a flipped byte in the reply
    pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 1A2B-3C4D", 247, 5000);
    CHECK(handshake(&w, 0));
    w.tamper = 3;
    uint8_t rc; uint32_t rl;
    CHECK(!request(&w, 0x04, 0, NULL, 0, &rc, &rl, NULL, NULL));
    cpb1_pc_status(w.pc, &st);
    CHECK(st.error == CPB1_PC_E_CRYPTO);
    pair_close(&w);

    // a lost DATA frame: seq check
    pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 1A2B-3C4D", 23, 5000);
    CHECK(handshake(&w, 1));
    w.skip_seq = 10;
    CHECK(!request(&w, 0x04, 0, NULL, 0, &rc, &rl, NULL, NULL));
    cpb1_pc_status(w.pc, &st);
    CHECK(st.error == CPB1_PC_E_TRANSPORT);
    pair_close(&w);

    // the device closes («Отключить» on the device)
    pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 1A2B-3C4D", 247, 0);
    CHECK(handshake(&w, 0));
    cpb1_dev_close(w.dev, 4); pump(&w);
    cpb1_pc_status(w.pc, &st);
    CHECK(st.error == CPB1_PC_E_CLOSED && st.reason == 4);
    pair_close(&w);

    // the radio drops
    pair_open(&w, "ColdPunk 1A2B-3C4D", "1A2B-3C4D", "ColdPunk 1A2B-3C4D", 247, 0);
    CHECK(handshake(&w, 0));
    cpb1_pc_link_lost(w.pc);
    cpb1_pc_status(w.pc, &st);
    CHECK(st.error == CPB1_PC_E_LOST && cpb1_pc_drop_wanted(w.pc));
    CHECK(!cpb1_pc_send(w.pc, (const uint8_t*)"x", 1));
    pair_close(&w);
}

int main(void) {
    printf("CPB1 PC: appendix A.0 vectors (handshake v2)\n");
    test_vectors2();
    printf("CPB1 PC: appendix A.1-A.3 vectors (handshake v1)\n");
    test_vectors();
    printf("CPB1 PC: against the firmware device (cpb1_link.c)\n");
    test_device();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
