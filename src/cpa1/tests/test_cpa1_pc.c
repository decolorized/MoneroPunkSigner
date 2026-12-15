// Tests of the CPA1 copy in MoneroPunkSigner (src/cpa1), audio_link.md v5.0:
//   1. the copied core against the vectors of appendix A (crypto RFC
//      vectors, CRC, header, PAKE of A.10a) - a diverging copy fails here;
//   2. the PC endpoint (cpa1_pc.c) byte for byte: A.10a (handshake v2: HELLO,
//      CONFIRM, then PING) against the 0.3.40 device of the firmware
//      (transfer/cpa1_link.c), and A.10 (v1: HELLO, REVEAL, SAS 891803,
//      SEALED{LINK: PING}) against the 0.3.39 device (tests/dev_v1);
//   3. the version probe (§10.4): HELLO v1 -> ABORT(3) -> code -> HELLO v2,
//      no try spent on the device; wrong codes (ABORT(9) delivered, new code,
//      stop after 3, the device locks); cancel;
//   4. a whole connection PC (C) <-> device (C, firmware code) through a
//      channel with gain, noise and delay: probe, code, PING, PUT of 20 KB,
//      GET of 30 KB, CLOSE; and the "device not heard" rule (§8.4).
// The PC against the Python device model runs in sim_pc.py.
//
// Build (any OS with a C99 compiler), from src/cpa1:
//   cc -O2 -I. -Itransfer tests/test_cpa1_pc.c tests/dev_v1/dev_v1.c cpa1_pc.c
//      cpa1_os_random.c transfer/cpa1_fec.c transfer/cpa1_modem.c
//      transfer/cpa1_link.c crypto/*.c -lm -o test_cpa1_pc
// or ctest after configuring with -DCPA1_BUILD_TESTS=ON.
//
// SPDX-License-Identifier: MIT
#include "cpa1_pc.h"
#include "crypto/aead_chacha.h"
#include "crypto/x25519.h"
#include "crypto/random.h"
#include "crypto/hash.h"
#include "crypto/pake.h"
#include "dev_v1/dev_v1.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_MEM(a, b, n) CHECK(memcmp((a), (b), (n)) == 0)

static size_t hx(const char* h, uint8_t* out) {
    size_t n = 0;
    while (h[0] && h[1]) {
        unsigned v;
        if (h[0] == ' ' || h[0] == '\n') { h++; continue; }
        sscanf(h, "%2x", &v);
        out[n++] = (uint8_t)v;
        h += 2;
    }
    return n;
}

// ------------------------------------------------------------ randomness
// The device endpoint takes mw_random_bytes(); here a queue of fixed bytes
// (appendix A.10) and the OS generator after it.
static uint8_t s_fixed[128];
static size_t s_fixed_n, s_fixed_pos;
void mw_random_bytes(void* out, size_t len) {
    uint8_t* o = (uint8_t*)out;
    while (len && s_fixed_pos < s_fixed_n) { *o++ = s_fixed[s_fixed_pos++]; len--; }
    if (len) cpa1_os_random(o, len);
}

static uint8_t s_pc_fixed[48];
static size_t s_pc_pos;
static bool pc_fixed_random(void* out, size_t n) {
    uint8_t* o = (uint8_t*)out;
    while (n && s_pc_pos < sizeof s_pc_fixed) { *o++ = s_pc_fixed[s_pc_pos++]; n--; }
    return n ? cpa1_os_random(o, n) : true;
}

// ------------------------------------------------------------ protocol 3
static const uint8_t P3_MAGIC[8] = {0x4D, 0x57, 0x50, 0x4B, 0xC7, 0x3A, 0x5E, 0x91};
static void put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static size_t p3_build(uint8_t cmd, uint8_t arg, const uint8_t* pl, size_t n, uint8_t* out) {
    memcpy(out, P3_MAGIC, 8);
    out[8] = 3; out[9] = cmd; out[10] = arg; out[11] = 0;
    put32(out + 12, (uint32_t)n);
    put32(out + 16, cpa1_crc32(out, 16));
    if (n) memcpy(out + 20, pl, n);
    put32(out + 20 + n, cpa1_crc32(out, 20 + n));
    return 24 + n;
}

static bool p3_parse(const uint8_t* m, size_t len, uint8_t* cmd, uint8_t* arg, const uint8_t** pl, size_t* n) {
    if (len < 24 || memcmp(m, P3_MAGIC, 8) || m[8] != 3) return false;
    uint32_t k = get32(m + 12);
    if (len != 24 + k || get32(m + 16) != cpa1_crc32(m, 16) || get32(m + len - 4) != cpa1_crc32(m, len - 4)) return false;
    *cmd = m[9]; *arg = m[10]; *pl = m + 20; *n = k;
    return true;
}

// A toy device application: PING, INFO, PUT (stores), GET (gives back the
// "result" outbox), STATUS. Enough to move files both ways.
static uint8_t* s_inbox; static size_t s_inbox_n;
static uint8_t* s_outbox; static size_t s_outbox_n;
static unsigned s_dev_msgs;   // protocol-3 messages the device received (counted per turn)
static size_t dev_handle(const uint8_t* m, size_t len, uint8_t* out, size_t cap) {
    uint8_t cmd, arg; const uint8_t* pl; size_t n;
    s_dev_msgs++;
    if (!p3_parse(m, len, &cmd, &arg, &pl, &n)) return p3_build(0xFF, 1, (const uint8_t*)"bad", 3, out);
    if (cmd == 0x01) return n + 24 <= cap ? p3_build(0x81, arg, pl, n, out) : 0;
    if (cmd == 0x02) { uint8_t info[128] = {3, 0x78, 2}; put32(info + 4, 262144); memcpy(info + 12, "0.4.0", 5);
                       return p3_build(0x82, 0, info, sizeof info, out); }
    if (cmd == 0x03) { free(s_inbox); s_inbox = (uint8_t*)malloc(n + 1); memcpy(s_inbox, pl, n); s_inbox_n = n;
                       return p3_build(0x83, arg, NULL, 0, out); }
    if (cmd == 0x04) { if (!s_outbox_n) return p3_build(0xFF, 4, (const uint8_t*)"empty", 5, out);
                       return s_outbox_n + 24 <= cap ? p3_build(0x84, arg, s_outbox, s_outbox_n, out) : 0; }
    if (cmd == 0x05) { uint8_t st[48] = {0}; put32(st + 20 + 4 * 1, (uint32_t)s_outbox_n); st[40] = 2;
                       return p3_build(0x85, 0, st, sizeof st, out); }
    return p3_build(0xFF, 1, (const uint8_t*)"bad command", 11, out);
}

// ------------------------------------------------------------ channel
static uint32_t s_rng = 777;
static float frand(void) { s_rng = s_rng * 1664525u + 1013904223u; return (float)((s_rng >> 8) + 1) / 16777217.0f; }
static float gauss(void) { return sqrtf(-2.0f * logf(frand())) * cosf(6.2831853f * frand()); }

typedef struct { float gain_db; float noise_dbfs; } chan_t;   // noise = RMS of white noise

// y = lead silence + x * gain + noise + tail, returns the length
static size_t channel(const chan_t* c, const int16_t* x, size_t n, size_t lead, size_t tail, int16_t* y) {
    float g = powf(10.0f, c->gain_db / 20.0f), sd = 32768.0f * powf(10.0f, c->noise_dbfs / 20.0f);
    size_t m = lead + n + tail;
    for (size_t i = 0; i < m; ++i) {
        float v = (i >= lead && i < lead + n) ? x[i - lead] * g : 0.0f;
        v += sd * gauss();
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        y[i] = (int16_t)lrintf(v);
    }
    return m;
}

// ------------------------------------------------------------ one PC <-> device run
typedef struct {
    cpa1_pc_t*  pc;
    bool        v1;              // the device is firmware 0.3.39 (tests/dev_v1), else 0.3.40
    cpa1_dev_t* dev;
    void*       dev1;
    chan_t      pd, dp;
    bool        device_on;       // the device screen "Обмен звуком" is open
    int         user_delay;      // v1: turns until the user presses "Совпадает"
    int         sas_turns;
    char        pc_sas[8];
    char        dev_code[8];     // v2: the code on the device screen; v1: its SAS
    // the user types the code from the device screen into the PC
    bool        type_on;         // type at all
    int         type_delay;      // v1: PC turns in SAS before typing
    int         type_turns;
    bool        type_mid;        // type during the turn, before turn_end
    int         wrong_first;     // wrong codes typed before the right one
    int         typed_wrong, typed_right;
    int         asked_wrong;     // v2: highest attempt number asked after «Код неверный»
    cpa1_code_res_t last_code;
    int         sealed_before_ok;  // device got protocol-3 messages before the code was right
    int         calls_answered;  // v6.0: ANSWERs the device sent
    int         last_prof;       // PC data profile of the last burst (-1: none yet)
    int         max_step;        // largest profile change between two PC bursts
    int16_t*    xa; int16_t* xb; int16_t* xc;
    size_t      cap;
    void*       dev_work;
    uint8_t     (*dev_blk)[CPA1_DATA_PAYLOAD];
    double      seconds;         // audio time
    uint32_t    now_ms;
} run_t;

static void run_init_dev(run_t* r, cpa1_pc_t* pc, chan_t pd, chan_t dp, bool v1) {
    memset(r, 0, sizeof *r);
    r->pc = pc; r->pd = pd; r->dp = dp; r->device_on = true; r->user_delay = 2; r->v1 = v1;
    r->type_on = true; r->type_delay = 1; r->last_code = CPA1_CODE_NOT_NOW; r->last_prof = -1;
    if (v1) {
        r->dev1 = dev_v1_create(dev_handle);
    } else {
        cpa1_dev_port_t port = {0};
        port.handle = dev_handle;
        r->dev = cpa1_dev_create(&port, 70);
    }
    r->cap = cpa1_pc_max_burst() + 48000 * 3;
    r->xa = (int16_t*)malloc(r->cap * 2); r->xb = (int16_t*)malloc(r->cap * 2); r->xc = (int16_t*)malloc(r->cap * 2);
    r->dev_work = malloc(cpa1_rx_work_size());
    r->dev_blk = malloc(CPA1_MAX_BLOCKS * CPA1_DATA_PAYLOAD);
}
static void run_init(run_t* r, cpa1_pc_t* pc, chan_t pd, chan_t dp) { run_init_dev(r, pc, pd, dp, false); }

static void run_free(run_t* r) {
    if (r->v1) dev_v1_destroy(r->dev1); else cpa1_dev_destroy(r->dev);
    free(r->xa); free(r->xb); free(r->xc); free(r->dev_work); free(r->dev_blk);
}

static const uint8_t* const* dev_masks(run_t* r) {
    return r->v1 ? dev_v1_rx_masks(r->dev1) : cpa1_dev_rx_masks(r->dev);
}
static bool dev_on(run_t* r, const cpa1_rx_t* rx) {
    return r->v1 ? dev_v1_on_burst(r->dev1, rx, r->now_ms) : cpa1_dev_on_burst(r->dev, rx, r->now_ms);
}
static size_t dev_build(run_t* r, int16_t* out, size_t cap) {
    return r->v1 ? dev_v1_build(r->dev1, out, cap) : cpa1_dev_build(r->dev, out, cap);
}
static cpa1_status_t dev_status(run_t* r) {
    cpa1_status_t ds;
    cpa1_dev_status(r->dev, &ds);
    return ds;
}
// The device screen after its turn: v1 - the SAS and the user's button; v2 - the code.
static void dev_look(run_t* r) {
    if (r->v1) {
        char sas[8];
        if (dev_v1_state(r->dev1, sas, NULL) == DEV_V1_SAS) {
            memcpy(r->dev_code, sas, 8);
            if (++r->sas_turns >= r->user_delay) dev_v1_answer(r->dev1, true);
        }
    } else {
        cpa1_status_t ds = dev_status(r);
        if (ds.code[0]) memcpy(r->dev_code, ds.code, 8);
    }
}

static void type_code(run_t* r) {
    if (r->typed_wrong < r->wrong_first) {
        char bad[8];
        memcpy(bad, r->dev_code, 8);
        bad[5] = (char)('0' + (bad[5] - '0' + 1 + r->typed_wrong) % 10);
        r->typed_wrong++;
        r->last_code = cpa1_pc_enter_code(r->pc, bad);
    } else {
        char spaced[16];
        snprintf(spaced, sizeof spaced, "%.3s %.3s", r->dev_code, r->dev_code + 3);   // "891 803"
        r->typed_right++;
        r->last_code = cpa1_pc_enter_code(r->pc, spaced);
    }
}

// The user reads the device screen and types: between turns, or (type_mid)
// while the PC still waits for the answer, as the UI thread can.
static void maybe_type(run_t* r, const cpa1_pc_status_t* st) {
    if (!r->type_on || !r->dev_code[0]) return;
    if (st->state == CPA1_PC_NEED_CODE) {                                // v2
        if (st->code_wrong && st->code_attempt > r->asked_wrong) r->asked_wrong = st->code_attempt;
        type_code(r);
        return;
    }
    if (st->state == CPA1_PC_SAS && !st->code_ok && ++r->type_turns >= r->type_delay) type_code(r);   // v1
}

// One turn. Returns cpa1_pc_turn_end() (CPA1_PC_WAIT_CODE only when nobody types).
static int run_turn(run_t* r) {
    size_t n = cpa1_pc_build(r->pc, r->xa, r->cap);
    if (!n) return -1;
    r->seconds += n / 48000.0;
    r->now_ms += (uint32_t)(n / 48);
    {
        cpa1_pc_status_t s0;
        cpa1_pc_status(r->pc, &s0);
        if (s0.state != CPA1_PC_CALLING) {                       // §8.1 v6.0: one step per burst
            if (r->last_prof >= 0) {
                int d = abs((int)s0.prof_tx - r->last_prof);
                if (d > r->max_step) r->max_step = d;
            }
            r->last_prof = s0.prof_tx;
        }
    }
    size_t m = channel(&r->pd, r->xa, n, 2000, 3000, r->xb);
    bool reply = false;
    size_t ans = 0;                       // v6.0: samples of the ANSWER to a CALL
    if (r->device_on) {
        size_t pos, next;
        if (cpa1_find_burst(r->xb, m, 0, 0.25f, &pos, &next)) {
            static cpa1_rx_t rx;
            rx.blk_data = r->dev_blk;
            cpa1_receive(r->xb, m, pos, dev_masks(r), r->dev_work, &rx);
            if (rx.ok) {
                reply = dev_on(r, &rx);
            } else if (!r->v1) {                                 // §6.7: not OFDM, try an R frame
                cpa1_r_t rr; uint8_t f[CPA1_R_LEN]; float lv;
                if (cpa1_r_receive(r->xb, m, pos, &rr) && cpa1_dev_on_call(r->dev, &rr, r->now_ms, f, &lv)) {
                    ans = cpa1_r_burst(f, powf(10.0f, lv / 20.0f), r->xa, r->cap);
                    r->calls_answered++;
                }
            }
        }
        dev_look(r);
    }
    const cpa1_rx_t* got = NULL;
    bool hdr_fail = false;
    cpa1_scan_t sc;
    cpa1_pc_scan_begin(&sc);
    if (ans) {
        r->seconds += ans / 48000.0 + 0.15;
        r->now_ms += (uint32_t)(ans / 48) + 150;
        size_t c = channel(&r->dp, r->xa, ans, 7200, 4000, r->xc);
        for (size_t have = 4800;; have += 4800) {
            if (have > c) have = c;
            cpa1_scan_res_t res = cpa1_pc_scan(r->pc, &sc, r->xc, have, &got);
            if (res == CPA1_SCAN_ANSWER) { got = NULL; break; }
            CHECK(res == CPA1_SCAN_MORE);
            if (have == c) { got = NULL; break; }
        }
    } else if (reply) {
        size_t k = dev_build(r, r->xa, r->cap);
        r->seconds += k / 48000.0 + 0.15;
        r->now_ms += (uint32_t)(k / 48) + 150;
        size_t c = channel(&r->dp, r->xa, k, 7200, 4000, r->xc);
        // feed the capture in pieces of 100 ms, as the audio thread does
        for (size_t have = 4800;; have += 4800) {
            if (have > c) have = c;
            cpa1_scan_res_t res = cpa1_pc_scan(r->pc, &sc, r->xc, have, &got);
            if (res == CPA1_SCAN_BURST) break;
            if (res == CPA1_SCAN_HDR_FAIL) { got = NULL; hdr_fail = true; break; }
            if (have == c) { got = NULL; hdr_fail = !cpa1_pc_scan_waiting(&sc) || sc.bad > 0; break; }
        }
    } else {
        r->seconds += 1.8; r->now_ms += 1800;
        size_t c = channel(&r->dp, r->xa, 0, 0, 1800 * 48, r->xc);
        CHECK(cpa1_pc_scan(r->pc, &sc, r->xc, c, &got) == CPA1_SCAN_MORE);
        got = NULL;
    }
    if (r->type_mid) {
        cpa1_pc_status_t s0;
        cpa1_pc_status(r->pc, &s0);
        maybe_type(r, &s0);
    }
    int w = cpa1_pc_turn_end(r->pc, got, hdr_fail);
    cpa1_pc_status_t st;
    cpa1_pc_status(r->pc, &st);
    if (getenv("CPA1_VERBOSE"))
        printf("    #%u st=%d hs%u A%u/C%u %.0f dBFS -> %s A%u %u blk %u bad SNR %.1f wait %d\n", st.bursts_tx, st.state,
               st.hs, st.prof_tx, st.ctrl_tx, st.level_dbfs, got ? "ans" : (reply ? "lost" : "none"),
               got ? got->data_prof : 0, got ? got->nblk : 0, got ? got->blocks_bad : 0, got ? got->snr_da : 0, w);
    if (st.sas[0]) memcpy(r->pc_sas, st.sas, 8);
    if (!st.code_ok && s_dev_msgs) r->sealed_before_ok += (int)s_dev_msgs;
    s_dev_msgs = 0;
    if (!r->type_mid || w == CPA1_PC_WAIT_CODE) maybe_type(r, &st);
    if (w == CPA1_PC_WAIT_CODE) {
        cpa1_pc_status(r->pc, &st);
        if (st.state != CPA1_PC_NEED_CODE) w = 0;           // typed: the next burst right away
    }
    if (w > 0) { r->seconds += w / 1000.0; r->now_ms += (uint32_t)w; }
    if (!r->v1) cpa1_dev_tick(r->dev, r->now_ms);
    return w;
}

// Waits for one protocol-3 answer (skips LOG). Returns its length in out.
static size_t run_call(run_t* r, const uint8_t* msg, size_t n, uint8_t* out, size_t cap, int max_turns) {
    CHECK(cpa1_pc_send(r->pc, msg, n));
    for (int t = 0; t < max_turns; ++t) {
        if (run_turn(r) < 0) return 0;
        size_t k;
        while ((k = cpa1_pc_peek(r->pc)) != 0) {
            k = cpa1_pc_recv(r->pc, out, cap);
            if (k >= 24 && out[9] != 0x90) return k;
        }
    }
    return 0;
}

// ------------------------------------------------------------ tests
static void test_core_vectors(void) {
    printf("core: appendix A and RFC vectors\n");
    uint8_t h[16], want[64];
    cpa1_burst_header(h, 0x02, 6, 2, 0, 0x0102, 0x11223344u, 12, 9);
    hx("a10226000201443322110c090000197b", want);
    CHECK_MEM(h, want, 16);
    CHECK(cpa1_crc16((const uint8_t*)"123456789", 9) == 0x29B1);
    CHECK(cpa1_crc32((const uint8_t*)"123456789", 9) == 0xCBF43926u);
    // A.11: the ACK tag and the control block
    uint8_t hdr[16], ack[52], cw[72], cww[72], a_dp[32];
    hx("a1032600070044332211000c0000ebb3", hdr);
    hx("020128000b00000000000000f2003c48063c00ffffffffffffffffffffffffff"
       "fffffffffffffffd00c20000" "5bfbb391abd3ab8c", ack);
    hx("e24a7d7c27944c6be66bca74bc3539092ab054985aa18d816f3a14a27c63c59c", a_dp);
    uint8_t m[58], mac[32];
    memcpy(m, hdr, 14); memcpy(m + 14, ack, 44);
    mw_hmac_sha256(a_dp, 32, m, 58, mac);
    CHECK_MEM(mac, ack + 44, 8);
    cpa1_ctrl_block(ack, cw);
    hx("6e1881cf6355f4a371fc3bcbd608a4f2de0f53612f5416b91c078869b7eece8a"
       "4f9958c25ea82d70c732ef2ccbd9d17acb1ee5f753a641208d521079fe7eac99"
       "be974d65b49fe987", cww);
    CHECK_MEM(cw, cww, 72);
    // RFC 7748 6.1
    uint8_t a[32], pa[32];
    hx("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", a);
    mw_x25519_base(pa, a);
    hx("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", want);
    CHECK_MEM(pa, want, 32);
    // A.12: burst lengths
    CHECK(cpa1_burst_len(6, 2, 1, CPA1_NDATA) == 38400);
    CHECK(cpa1_burst_len(6, 2, 0, CPA1_NDATA) == 30720);
    CHECK(fabsf(cpa1_max_level_dbfs(70) + 9.0f) < 0.05f);
    // A.10a: the PAKE of the firmware copy (crypto/pake.c, x25519 map)
    uint8_t sid[20], y_pc[32], y_dev[32], g[32], Y_pc[32], Y_dev[32], i1[32], i2[32];
    hx("44332211a0a1a2a3a4a5a6a7a8a9aaabacadaeaf", sid);
    hx("0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20", y_pc);
    hx("2122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40", y_dev);
    mw_pake_generator(g, "181136", "cpa2", sid, 20);
    hx("4814bc834ef1198cdb2dbf9d7c6b4fff032a306c0cd8f308ef23cf251f8cd034", want);
    CHECK_MEM(g, want, 32);
    CHECK(mw_pake_share(Y_pc, y_pc, g) && mw_pake_share(Y_dev, y_dev, g));
    hx("fb0f6053f1911bcefa04e3ab62978082eacf2b74fcabe4898961dbf9f4c5cc76", want);
    CHECK_MEM(Y_pc, want, 32);
    hx("0c951475e10b90d370df7a8ac4826931b3a25bed7f5a49560fefee5d5936e670", want);
    CHECK_MEM(Y_dev, want, 32);
    CHECK(mw_pake_isk(i1, y_pc, Y_dev, Y_pc, Y_dev, sid, 20) && mw_pake_isk(i2, y_dev, Y_pc, Y_pc, Y_dev, sid, 20));
    hx("f41de4cc5cc1e25149f64e002100329c8f6ace816e5410e8841d6902c26a4e16", want);
    CHECK_MEM(i1, want, 32);
    CHECK_MEM(i2, want, 32);
}

static void test_session_vectors_v1(void) {
    printf("pc: appendix A.10 byte for byte (v1 device, 0.3.39)\n");
    hx("0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
       "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf", s_pc_fixed);
    s_pc_pos = 0;
    s_fixed_n = hx("2122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40"
                   "b0b1b2b3b4b5b6b7b8b9babbbcbdbebf", s_fixed);
    s_fixed_pos = 0;
    cpa1_pc_port_t port = {0};
    port.random = pc_fixed_random;
    cpa1_pc_t* pc = cpa1_pc_create_ex(&port, 70, "mwpc1", 0x11223344u);
    CHECK(pc != NULL);
    if (!pc) return;
    uint8_t want[128];
    const uint8_t* u;
    size_t n = cpa1_pc_debug_unsent(pc, &u);
    // the probe of v2 IS the A.10 HELLO
    size_t wn = hx("012c000000010044332211bef15d06c9bf387202aa8645ea9db196b1cb188e38"
                   "e7b6f8978ba7868f1f8e7d056d77706331", want);
    CHECK(n == wn);
    CHECK_MEM(u, want, wn);

    run_t r;
    chan_t clean = {-6.0f, -90.0f};
    run_init_dev(&r, pc, clean, clean, true);
    bool reveal_seen = false, ping_seen = false;
    uint8_t ping[64], out[512];
    size_t pn = p3_build(0x01, 0x2A, (const uint8_t*)"hi", 2, ping);
    size_t vn = hx("4d57504bc73a5e9103012a000200000046d154136869f0998828", want);
    CHECK(pn == vn && !memcmp(ping, want, vn));
    for (int t = 0; t < 30; ++t) {
        int w = run_turn(&r);
        CHECK(w >= 0);
        if (w < 0) break;
        cpa1_pc_status_t st;
        cpa1_pc_status(pc, &st);
        n = cpa1_pc_debug_unsent(pc, &u);
        if (!reveal_seen && st.state == CPA1_PC_SAS) {
            wn = hx("033000000007a37cbc142093c8b755dc1b10e86cb426374ad16aa853ed0bdfc0"
                    "b2b86d1c7ca0a1a2a3a4a5a6a7a8a9aaabacadaeaf", want);
            CHECK(n == wn);
            CHECK_MEM(u, want, wn);
            CHECK(st.sas[0] == 0 && st.code_tries_left == 3 && st.hs == 1);   // not shown before typing
            reveal_seen = true;
        }
        if (st.state == CPA1_PC_READY && !ping_seen) {
            CHECK(cpa1_pc_send(pc, ping, pn));
            n = cpa1_pc_debug_unsent(pc, &u);
            wn = hx("10330000000000000000000000c04af5bb467ba76e22177da49624a57a80491c"
                    "0a004fe6ab025d22357efd3f0e30291d3f4bd9bb8b9cb615", want);
            CHECK(n == wn);
            CHECK_MEM(u, want, wn);
            ping_seen = true;
        }
        if (ping_seen && cpa1_pc_peek(pc)) {
            size_t k = cpa1_pc_recv(pc, out, sizeof out);
            uint8_t cmd, arg; const uint8_t* pl; size_t pln;
            CHECK(p3_parse(out, k, &cmd, &arg, &pl, &pln));
            CHECK(cmd == 0x81 && arg == 0x2A && pln == 2 && !memcmp(pl, "hi", 2));
            break;
        }
    }
    CHECK(reveal_seen && ping_seen);
    CHECK(!strcmp(r.pc_sas, "891803") && !strcmp(r.dev_code, "891803"));
    run_free(&r);
    cpa1_pc_destroy(pc);
    s_fixed_n = s_fixed_pos = 0;
}

// A.10a: HELLO v2 and CONFIRM byte for byte, the device (0.3.40) accepts it.
static void test_session_vectors_v2(void) {
    printf("pc: appendix A.10a byte for byte (v2 device, 0.3.40)\n");
    hx("a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"
       "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20", s_pc_fixed);
    s_pc_pos = 0;
    // device: code 181136 (u32 LE 0x0002c390), then y_dev, then nonce_dev
    s_fixed_n = hx("90c30200"
                   "2122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40"
                   "b0b1b2b3b4b5b6b7b8b9babbbcbdbebf", s_fixed);
    s_fixed_pos = 0;
    cpa1_pc_port_t port = {0};
    port.random = pc_fixed_random;
    CHECK(cpa1_pc_create_v2(&port, 70, "mwpc1", 0x11223344u, "18113") == NULL);   // 5 digits
    s_pc_pos = 0;
    cpa1_pc_t* pc = cpa1_pc_create_v2(&port, 70, "mwpc1", 0x11223344u, "181 136");
    CHECK(pc != NULL);
    if (!pc) return;
    uint8_t want[128];
    const uint8_t* u;
    size_t n = cpa1_pc_debug_unsent(pc, &u);
    size_t wn = hx("013c000000020044332211a0a1a2a3a4a5a6a7a8a9aaabacadaeaffb0f6053f1"
                   "911bcefa04e3ab62978082eacf2b74fcabe4898961dbf9f4c5cc76056d777063"
                   "31", want);
    CHECK(n == wn);
    CHECK_MEM(u, want, wn);
    run_t r;
    chan_t clean = {-6.0f, -90.0f};
    run_init(&r, pc, clean, clean);
    CHECK(!strcmp(dev_status(&r).code, "181136"));
    bool confirm_seen = false, ready = false;
    for (int t = 0; t < 30 && !ready; ++t) {
        int w = run_turn(&r);
        CHECK(w >= 0);
        if (w < 0) break;
        cpa1_pc_status_t st;
        cpa1_pc_status(pc, &st);
        n = cpa1_pc_debug_unsent(pc, &u);
        if (!confirm_seen && st.code_ok) {
            wn = hx("03100000009a9741f8acd36771c1d59f7d9b2e8766", want);
            CHECK(n == wn);
            CHECK_MEM(u, want, wn);
            CHECK(st.state == CPA1_PC_HELLO && st.checking && st.hs == 2 && st.sas[0] == 0);
            confirm_seen = true;
        }
        if (st.state == CPA1_PC_READY) ready = true;
    }
    CHECK(confirm_seen && ready);
    cpa1_status_t ds = dev_status(&r);
    CHECK(ds.state == CPA1_S_READY && ds.fails == 0 && !strcmp(ds.peer_name, "mwpc1"));
    uint8_t m[64], out[512];
    size_t pn = p3_build(0x01, 0x2A, (const uint8_t*)"hi", 2, m);
    size_t k = run_call(&r, m, pn, out, sizeof out, 20);
    CHECK(k == pn && out[9] == 0x81);
    run_free(&r);
    cpa1_pc_destroy(pc);
    s_fixed_n = s_fixed_pos = 0;
}

// §10.4: the probe costs no try; the code is asked only then.
static void test_probe(void) {
    printf("probe (no call): HELLO v1 -> ABORT(3) -> code -> HELLO v2 on a new link_id\n");
    cpa1_pc_t* pc = cpa1_pc_create_ex(NULL, 70, "MoneroPunkSigner", 0);
    CHECK(pc != NULL);
    if (!pc) return;
    run_t r;
    chan_t clean = {-6.0f, -90.0f};
    run_init(&r, pc, clean, clean);
    r.type_on = false;
    char code0[8];
    memcpy(code0, dev_status(&r).code, 8);
    cpa1_pc_status_t st;
    cpa1_pc_status(pc, &st);
    uint32_t lid1 = st.link_id;
    CHECK(st.hs == 0 && st.state == CPA1_PC_HELLO && !st.checking);
    CHECK(cpa1_pc_enter_code(pc, code0) == CPA1_CODE_NOT_NOW);     // not asked yet
    int w = 0;
    for (int t = 0; t < 20 && w >= 0; ++t) w = run_turn(&r);
    cpa1_pc_status(pc, &st);
    CHECK(w == CPA1_PC_WAIT_CODE && st.state == CPA1_PC_NEED_CODE && st.hs == 2);
    CHECK(st.code_attempt == 1 && !st.code_wrong && st.code_tries_left == 3);
    float level = st.level_dbfs;
    cpa1_status_t ds = dev_status(&r);
    CHECK(ds.fails == 0 && !strcmp(ds.code, code0));                 // no try spent, same code
    int16_t tmp[16];
    CHECK(cpa1_pc_build(pc, tmp, 16) == 0);                          // nothing on the air
    CHECK(cpa1_pc_turn_end(pc, NULL, false) == CPA1_PC_WAIT_CODE);
    CHECK(cpa1_pc_enter_code(pc, "12 34") == CPA1_CODE_FORMAT);
    CHECK(cpa1_pc_enter_code(pc, "1234567") == CPA1_CODE_FORMAT);
    cpa1_pc_status(pc, &st);
    CHECK(st.state == CPA1_PC_NEED_CODE && st.code_tries_left == 3);
    char dashed[16];
    snprintf(dashed, sizeof dashed, "%.3s-%.3s", code0, code0 + 3);
    CHECK(cpa1_pc_enter_code(pc, dashed) == CPA1_CODE_CHECKING);
    cpa1_pc_status(pc, &st);
    CHECK(st.state == CPA1_PC_HELLO && st.checking && st.link_id != lid1 && st.level_dbfs == level);
    const uint8_t* u;
    size_t n = cpa1_pc_debug_unsent(pc, &u);
    CHECK(n >= 5 + 55 && u[0] == 1 && u[5] == 2 && get32(u + 7) == st.link_id);
    for (int t = 0; t < 20 && st.state != CPA1_PC_READY; ++t) {
        CHECK(run_turn(&r) >= 0);
        cpa1_pc_status(pc, &st);
    }
    CHECK(st.state == CPA1_PC_READY && st.code_ok && !st.checking);
    ds = dev_status(&r);
    CHECK(ds.state == CPA1_S_READY && ds.fails == 0 && ds.code[0] == 0);
    CHECK(cpa1_pc_enter_code(pc, code0) == CPA1_CODE_NOT_NOW);
    run_free(&r);
    cpa1_pc_destroy(pc);
}

// §10.4: a wrong code - ABORT(9) without CONFIRM, the device changes its code;
// `wrong_first` wrong codes, then the right one (or the end after 3).
static void test_v2_wrong(int wrong, bool mid) {
    printf("v2 code: %d wrong%s\n", wrong, mid ? ", typed mid-turn" : "");
    cpa1_pc_t* pc = cpa1_pc_create(NULL, 70, "MoneroPunkSigner");
    CHECK(pc != NULL);
    if (!pc) return;
    run_t r;
    chan_t clean = {-6.0f, -90.0f};
    run_init(&r, pc, clean, clean);
    r.wrong_first = wrong;
    r.type_mid = mid;
    uint8_t m[64];
    size_t n = p3_build(0x01, 7, (const uint8_t*)"ping", 4, m);
    CHECK(cpa1_pc_send(pc, m, n));                                    // waits in the queue
    char codes[4][8];
    int ncodes = 0, w = 0, t = 0;
    bool got = false;
    cpa1_pc_status_t st;
    for (; t < 80 && w >= 0 && !got; ++t) {
        w = run_turn(&r);
        cpa1_pc_status(pc, &st);
        cpa1_status_t ds = dev_status(&r);
        if (ds.code[0] && (ncodes == 0 || strcmp(codes[ncodes - 1], ds.code)) && ncodes < 4)
            memcpy(codes[ncodes++], ds.code, 8);
        uint8_t out[512];
        while (cpa1_pc_peek(pc)) {
            size_t k = cpa1_pc_recv(pc, out, sizeof out);
            if (k >= 24 && out[9] == 0x81) got = true;
        }
    }
    cpa1_status_t ds = dev_status(&r);
    CHECK(r.sealed_before_ok == 0);
    CHECK(r.asked_wrong == (wrong < 3 ? wrong + 1 : 3));
    if (wrong < 3) {
        CHECK(got && st.state == CPA1_PC_READY && !st.code_failed);
        CHECK(ncodes == wrong + 1);                                    // a new code after each wrong try
        CHECK(ds.state == CPA1_S_READY && ds.fails == 0);
    } else {
        CHECK(!got && w < 0 && st.code_failed && st.abort_reason == CPA1_E_CODE && !st.code_ok);
        CHECK(st.code_tries_left == 0 && st.state == CPA1_PC_LOST);
        CHECK(ds.locked && ds.fails == 3 && ds.abort_reason == CPA1_E_CODE);
        CHECK(!st.last_burst);
    }
    printf("  %d turns, %.0f s, %d codes on the screen\n", t, r.seconds, ncodes);
    run_free(&r);
    cpa1_pc_destroy(pc);
}

// Cancel: before the code (nothing sent), while the code is checked (ABORT(2),
// CONFIRM taken back), and with CONFIRM on the air (wait for CONFIRMED, then
// SEALED{CLOSE(2)}: the device would ignore a plain ABORT).
static void test_v2_cancel(void) {
    printf("v2 cancel: at the code field, during the check, CONFIRM on the air\n");
    chan_t clean = {-6.0f, -90.0f};
    for (int k = 0; k < 3; ++k) {
        cpa1_pc_t* pc = cpa1_pc_create(NULL, 70, "x");
        run_t r;
        run_init(&r, pc, clean, clean);
        r.type_on = false;
        int w = 0;
        for (int t = 0; t < 20 && w >= 0; ++t) w = run_turn(&r);
        cpa1_pc_status_t st;
        cpa1_pc_status(pc, &st);
        CHECK(st.state == CPA1_PC_NEED_CODE);
        if (k == 0) {
            cpa1_pc_close(pc, 2);
            int16_t tmp[16];
            CHECK(cpa1_pc_build(pc, tmp, 16) == 0);
            cpa1_pc_status(pc, &st);
            CHECK(st.state == CPA1_PC_ABORTED && st.abort_reason == 2 && !st.last_burst);
            CHECK(cpa1_pc_turn_end(pc, NULL, false) < 0);
        } else if (k == 2) {
            CHECK(cpa1_pc_enter_code(pc, r.dev_code) == CPA1_CODE_CHECKING);
            CHECK(run_turn(&r) >= 0);                                  // HELLO v2 out, HELLO_R back
            r.device_on = false;
            CHECK(run_turn(&r) >= 0);                                  // CONFIRM out, not heard
            r.device_on = true;
            cpa1_pc_close(pc, 2);
            cpa1_pc_status(pc, &st);
            CHECK(st.closing && !st.checking && !st.last_burst);
            int w2 = 0, t = 0;
            for (; t < 10 && w2 >= 0; ++t) w2 = run_turn(&r);
            cpa1_pc_status(pc, &st);
            CHECK(w2 < 0 && st.last_burst && st.abort_reason == 2 && t <= 3);
            cpa1_status_t ds = dev_status(&r);
            CHECK(ds.state == CPA1_S_CLOSED && ds.abort_reason == 2);
        } else {
            CHECK(cpa1_pc_enter_code(pc, r.dev_code) == CPA1_CODE_CHECKING);
            CHECK(run_turn(&r) >= 0);                                  // HELLO v2 out, HELLO_R back
            cpa1_pc_close(pc, 2);
            CHECK(run_turn(&r) < 0);                                   // the ABORT burst, then over
            cpa1_pc_status(pc, &st);
            CHECK(st.state == CPA1_PC_LOST && st.abort_reason == 2 && st.last_burst);
            cpa1_status_t ds = dev_status(&r);
            if (ds.state != CPA1_S_ABORTED || ds.abort_reason != 2 || ds.fails != 1)
                printf("  dev state %d reason %u fails %u\n", ds.state, ds.abort_reason, ds.fails);
            CHECK(ds.state == CPA1_S_ABORTED && ds.abort_reason == 2 && ds.fails == 1);
        }
        CHECK(r.sealed_before_ok == 0);
        run_free(&r);
        cpa1_pc_destroy(pc);
    }
}

// v6.0 (§6.7, §7.1): CALL -> ANSWER -> code -> HELLO v2 at the CALL level, A0/C0.
static void test_call(void) {
    printf("call: CALL -> ANSWER -> code -> HELLO v2 at that level, A0/C0, no probe\n");
    cpa1_pc_t* pc = cpa1_pc_create_call(NULL, 70, "MoneroPunkSigner", 0x01020304u);
    CHECK(pc != NULL);
    if (!pc) return;
    run_t r;
    chan_t far = {-48.0f, -62.0f};                                 // the first CALLs are not heard
    run_init(&r, pc, far, far);
    r.type_on = false;
    cpa1_pc_status_t st;
    cpa1_pc_status(pc, &st);
    CHECK(st.state == CPA1_PC_CALLING && st.call_try == 0 && st.prof_tx == 0 && st.ctrl_tx == 0);
    CHECK(cpa1_pc_enter_code(pc, "123456") == CPA1_CODE_NOT_NOW);
    // the CALL frame itself (appendix A.13 layout)
    size_t n = cpa1_pc_build(pc, r.xa, r.cap);
    CHECK(n == CPA1_R_BURST_LEN);
    memset(r.xa + n, 0, 400 * sizeof(int16_t));
    cpa1_r_t rr;
    CHECK(cpa1_r_receive(r.xa, n + 400, 0, &rr) && rr.type == CPA1_R_CALL && rr.link_id == 0x01020304u);
    CHECK(rr.try_no == 0 && rr.level == -36 && rr.b8 == 1 && rr.b9 == 0);
    cpa1_pc_destroy(pc);
    pc = cpa1_pc_create_call(NULL, 70, "MoneroPunkSigner", 0x01020304u);
    r.pc = pc;
    int w = 0, t = 0;
    for (; t < 10 && w >= 0 && w != CPA1_PC_WAIT_CODE; ++t) w = run_turn(&r);
    cpa1_pc_status(pc, &st);
    CHECK(w == CPA1_PC_WAIT_CODE && st.state == CPA1_PC_NEED_CODE && st.answered && st.hs == 2);
    CHECK(st.call_try >= 2 && r.calls_answered == 1 && st.call_level > -36.0f);
    CHECK(st.level_dbfs == st.call_level && st.dev_max_prof == CPA1_MAX_PROFILE);
    printf("  answered CALL %u at %.0f dBFS, ANSWER SNR %.1f dB, device SNR %.1f dB\n", st.call_try,
           st.call_level, st.answer_snr, st.call_snr);
    cpa1_status_t ds = dev_status(&r);
    CHECK(ds.fails == 0 && ds.code[0]);
    CHECK(cpa1_pc_enter_code(pc, ds.code) == CPA1_CODE_CHECKING);
    cpa1_pc_status(pc, &st);
    CHECK(st.prof_tx == 0 && st.ctrl_tx == 0 && st.level_dbfs == st.call_level);
    const uint8_t* u;
    n = cpa1_pc_debug_unsent(pc, &u);
    CHECK(n >= 5 + 55 && u[0] == 1 && u[5] == 2);                  // HELLO v2, no probe
    for (int k = 0; k < 20 && st.state != CPA1_PC_READY; ++k) {
        CHECK(run_turn(&r) >= 0);
        cpa1_pc_status(pc, &st);
    }
    CHECK(st.state == CPA1_PC_READY && st.bursts_rx >= 2);
    CHECK(r.max_step <= 1);
    run_free(&r);
    cpa1_pc_destroy(pc);
}

static void test_exchange(const char* label, chan_t pd, chan_t dp, bool expect_fast, bool v1) {
    printf("pc<->dev%s: %s\n", v1 ? " (v1)" : "", label);
    cpa1_pc_t* pc = cpa1_pc_create(NULL, 70, "MoneroPunkSigner");
    CHECK(pc != NULL);
    if (!pc) return;
    run_t r;
    run_init_dev(&r, pc, pd, dp, v1);
    uint8_t* buf = (uint8_t*)malloc(300000);
    uint8_t* out = (uint8_t*)malloc(300000);
    // connect: PING queues before CONFIRMED and goes out after it
    uint8_t m[64];
    size_t n = p3_build(0x01, 7, (const uint8_t*)"ping", 4, m);
    size_t k = run_call(&r, m, n, out, 300000, 80);
    CHECK(k == n && out[9] == 0x81);
    if (v1) CHECK(r.pc_sas[0] && !strcmp(r.pc_sas, r.dev_code));
    CHECK(r.typed_right == 1 && r.sealed_before_ok == 0);
    double t_conn = r.seconds;
    // PUT 20 KB
    uint8_t* file = (uint8_t*)malloc(20000);
    for (int i = 0; i < 20000; ++i) file[i] = (uint8_t)(i * 7 + (i >> 8));
    n = p3_build(0x03, 0xFE, file, 20000, buf);
    k = run_call(&r, buf, n, out, 300000, 200);
    CHECK(k == 24 && out[9] == 0x83);
    CHECK(s_inbox_n == 20000 && !memcmp(s_inbox, file, 20000));
    double t_put = r.seconds - t_conn;
    // GET 30 KB
    free(s_outbox);
    s_outbox_n = 30000; s_outbox = (uint8_t*)malloc(s_outbox_n);
    for (size_t i = 0; i < s_outbox_n; ++i) s_outbox[i] = (uint8_t)(i * 13 + 5);
    n = p3_build(0x04, 1, NULL, 0, m);
    k = run_call(&r, m, n, out, 300000, 200);
    CHECK(k == 24 + s_outbox_n && out[9] == 0x84 && !memcmp(out + 20, s_outbox, s_outbox_n));
    double t_get = r.seconds - t_conn - t_put;
    cpa1_pc_status_t st;
    cpa1_pc_status(pc, &st);
    printf("  connect %.0f s, PUT 20 KB %.0f s, GET 30 KB %.0f s; A%u/C%u, rx A%u, %.0f dBFS, "
           "%u bursts, %u timeouts, %u bad blocks\n", t_conn, t_put, t_get, st.prof_tx, st.ctrl_tx,
           st.prof_rx, st.level_dbfs, st.bursts_tx, st.timeouts, st.blocks_bad);
    CHECK(st.state == CPA1_PC_READY && st.acks_bad_tag == 0 && st.hs == (v1 ? 1 : 2));
    CHECK(r.max_step <= 1);                                        // §8.1 v6.0: smooth
    if (v1) CHECK(st.call_fallback && !st.answered && r.calls_answered == 0);
    else CHECK(st.answered && !st.call_fallback && r.calls_answered >= 1);
    printf("  call: %u CALL(s), answered at %.0f dBFS, ANSWER SNR %.1f dB, CALL SNR at the device %.1f dB\n",
           st.call_try, st.call_level, st.answer_snr, st.call_snr);
    if (expect_fast) CHECK(st.prof_tx >= 4);
    // disconnect: CLOSE reaches the device
    cpa1_pc_close(pc, 0);
    size_t bl = cpa1_pc_build(pc, r.xa, r.cap);
    size_t mm = channel(&r.pd, r.xa, bl, 2000, 3000, r.xb);
    size_t pos, next;
    if (cpa1_find_burst(r.xb, mm, 0, 0.25f, &pos, &next)) {
        static cpa1_rx_t rx;
        rx.blk_data = r.dev_blk;
        cpa1_receive(r.xb, mm, pos, dev_masks(&r), r.dev_work, &rx);
        dev_on(&r, &rx);
    }
    if (v1) {
        char sas[8];
        CHECK(dev_v1_state(r.dev1, sas, NULL) == DEV_V1_CLOSED);
    } else {
        CHECK(dev_status(&r).state == CPA1_S_CLOSED);
    }
    free(file); free(buf); free(out);
    run_free(&r);
    cpa1_pc_destroy(pc);
}

static void test_not_heard(void) {
    printf("pc: device screen closed -> gives up (§8.4 step 4)\n");
    cpa1_pc_t* pc = cpa1_pc_create(NULL, 70, "x");
    run_t r;
    chan_t c = {-6.0f, -70.0f};
    run_init(&r, pc, c, c);
    r.device_on = false;
    int turns = 0, w = 0;
    float lv[24], lb[24];
    for (; turns < 40; ++turns) {
        cpa1_pc_status_t st; cpa1_pc_status(pc, &st);
        if (turns < 24) lb[turns] = st.level_dbfs;               // level of the burst / CALL
        if ((w = run_turn(&r)) < 0) break;
        cpa1_pc_status(pc, &st);
        if (turns < 24) lv[turns] = st.level_dbfs;
    }
    cpa1_pc_status_t st;
    cpa1_pc_status(pc, &st);
    CHECK(w < 0 && st.state == CPA1_PC_LOST && st.lost_reason == CPA1_PC_LOST_NOT_HEARD && st.hs == 0);
    CHECK(st.call_fallback && !st.answered && st.call_try == 7);
    // 7 CALLs at -36, -30, -24, -18, -12, -12, -12 (§7.1)
    (void)lb;
    CHECK(fabsf(lv[0] + 36.0f) < 0.01f && fabsf(lv[3] + 18.0f) < 0.01f && fabsf(lv[5] + 12.0f) < 0.01f);
    // then the old start: probe at -36 -> -30 -> -24 -> -18 -> -12, then the ladder, never above -12
    CHECK(fabsf(lv[6] + 36.0f) < 0.01f && fabsf(lv[7] + 30.0f) < 0.01f && fabsf(lv[10] + 12.0f) < 0.01f);
    CHECK(fabsf(lv[13] + 12.0f) < 0.01f);
    if (getenv("CPA1_VERBOSE")) for (int i = 0; i < turns && i < 24; ++i) printf("    lv[%d] = %.0f\n", i, lv[i]);
    CHECK(st.prof_tx == 0 && st.ctrl_tx == 0);
    printf("  gave up after %d bursts (%.0f s)\n", turns + 1, r.seconds);
    run_free(&r);
    cpa1_pc_destroy(pc);
}

static void test_forged_ack(void) {
    printf("pc: a tagged ACK before any keys is dropped (§10.6)\n");
    cpa1_pc_t* pc = cpa1_pc_create_ex(NULL, 70, "x", 0);
    cpa1_pc_status_t st;
    static cpa1_rx_t rx;
    memset(&rx, 0, sizeof rx);
    rx.ok = true; rx.flags = CPA1_F_DEV; rx.ctrl_ok = true; rx.data_prof = 2; rx.ctrl_prof = 1;
    cpa1_pc_status(pc, &st);
    rx.link_id = st.link_id;
    cpa1_burst_header(rx.header, CPA1_F_DEV, 2, 1, 0, 0, st.link_id, 0, 36);
    memset(rx.ack, 0, sizeof rx.ack);
    rx.ack[16] = 9;                   // "go A9"
    rx.ack[39] = (uint8_t)(int8_t)6;  // "+6 dB"
    memset(rx.ack + 44, 0x5A, 8);     // some tag
    int16_t* x = (int16_t*)malloc(cpa1_pc_max_burst() * 2);
    cpa1_pc_build(pc, x, cpa1_pc_max_burst());
    cpa1_pc_turn_end(pc, &rx, false);
    cpa1_pc_status(pc, &st);
    CHECK(st.acks_bad_tag == 1 && st.prof_tx == CPA1_START_DATA && st.level_dbfs <= -36.0f + 0.01f);
    free(x);
    cpa1_pc_destroy(pc);
}

// v1 (§10.7, old firmware): format, constant-time compare, one wrong then right.
static void test_code_entry_v1(void) {
    printf("v1 code entry: format, wrong once, right\n");
    cpa1_pc_t* pc = cpa1_pc_create(NULL, 70, "MoneroPunkSigner");
    CHECK(pc != NULL);
    if (!pc) return;
    CHECK(cpa1_pc_enter_code(pc, "123456") == CPA1_CODE_NOT_NOW);   // no keys yet
    run_t r;
    chan_t clean = {-6.0f, -90.0f};
    run_init_dev(&r, pc, clean, clean, true);
    r.type_on = false;
    r.user_delay = 1000;                                      // the device waits
    cpa1_pc_status_t st;
    for (int t = 0; t < 40; ++t) {
        CHECK(run_turn(&r) >= 0);
        cpa1_pc_status(pc, &st);
        if (st.state == CPA1_PC_SAS && r.dev_code[0]) break;
    }
    CHECK(st.state == CPA1_PC_SAS && st.sas[0] == 0 && st.hs == 1);
    CHECK(cpa1_pc_enter_code(pc, "12 34") == CPA1_CODE_FORMAT);
    CHECK(cpa1_pc_enter_code(pc, "1234567") == CPA1_CODE_FORMAT);
    char bad[8];
    memcpy(bad, r.dev_code, 8);
    bad[0] = (char)('0' + (bad[0] - '0' + 5) % 10);
    CHECK(cpa1_pc_enter_code(pc, bad) == CPA1_CODE_WRONG);
    cpa1_pc_status(pc, &st);
    CHECK(st.code_tries_left == 2 && st.sas[0] == 0 && !st.code_ok);
    char dashed[16];
    snprintf(dashed, sizeof dashed, "%.3s-%.3s", r.dev_code, r.dev_code + 3);
    CHECK(cpa1_pc_enter_code(pc, dashed) == CPA1_CODE_OK);
    cpa1_pc_status(pc, &st);
    CHECK(st.code_ok && !strcmp(st.sas, r.dev_code));
    CHECK(st.state == CPA1_PC_SAS);                           // CONFIRMED not yet
    CHECK(cpa1_pc_enter_code(pc, r.dev_code) == CPA1_CODE_NOT_NOW);
    r.user_delay = 0;                                         // now the user presses on the device
    for (int t = 0; t < 20 && st.state != CPA1_PC_READY; ++t) {
        CHECK(run_turn(&r) >= 0);
        cpa1_pc_status(pc, &st);
    }
    CHECK(st.state == CPA1_PC_READY);
    run_free(&r);
    cpa1_pc_destroy(pc);
}

// v1: 3 wrong codes: ABORT(2), no SEALED from the PC, the device leaves the code screen.
static void test_code_wrong3_v1(bool mid) {
    printf("v1 code entry: 3 wrong -> ABORT(2)%s\n", mid ? ", typed mid-turn" : "");
    cpa1_pc_t* pc = cpa1_pc_create(NULL, 70, "MoneroPunkSigner");
    CHECK(pc != NULL);
    if (!pc) return;
    run_t r;
    chan_t clean = {-6.0f, -90.0f};
    run_init_dev(&r, pc, clean, clean, true);
    r.user_delay = 1000;
    r.wrong_first = 3;
    r.type_mid = mid;
    uint8_t m[64];
    size_t n = p3_build(0x01, 7, (const uint8_t*)"ping", 4, m);
    CHECK(cpa1_pc_send(pc, m, n));                            // waits in the queue
    int w = 0, t = 0;
    for (; t < 60 && w >= 0; ++t) w = run_turn(&r);
    cpa1_pc_status_t st;
    cpa1_pc_status(pc, &st);
    CHECK(r.typed_wrong == 3 && r.last_code == CPA1_CODE_FAILED);
    CHECK(w < 0 && st.code_failed && st.abort_reason == 2 && !st.code_ok && st.sas[0] == 0);
    CHECK(r.sealed_before_ok == 0);
    char sas[8];
    CHECK(dev_v1_state(r.dev1, sas, NULL) == DEV_V1_ABORTED);
    CHECK(st.last_burst);                                     // the ABORT burst was built
    run_free(&r);
    cpa1_pc_destroy(pc);
}

// v1: the user presses «Совпадает» first: the PC holds commands until the code is typed.
static void test_code_after_confirmed_v1(void) {
    printf("v1 code entry: CONFIRMED first, commands only after typing\n");
    cpa1_pc_t* pc = cpa1_pc_create(NULL, 70, "MoneroPunkSigner");
    CHECK(pc != NULL);
    if (!pc) return;
    run_t r;
    chan_t clean = {-6.0f, -90.0f};
    run_init_dev(&r, pc, clean, clean, true);
    r.user_delay = 1;
    r.type_delay = 8;
    uint8_t m[64], out[512];
    size_t n = p3_build(0x01, 7, (const uint8_t*)"ping", 4, m);
    CHECK(cpa1_pc_send(pc, m, n));
    bool seen_confirmed_waiting = false, got = false;
    for (int t = 0; t < 60 && !got; ++t) {
        CHECK(run_turn(&r) >= 0);
        cpa1_pc_status_t st;
        cpa1_pc_status(pc, &st);
        if (st.dev_confirmed && !st.code_ok) {
            seen_confirmed_waiting = true;
            CHECK(st.state == CPA1_PC_SAS && st.sas[0] == 0);
        }
        size_t k;
        while ((k = cpa1_pc_peek(pc)) != 0) {
            k = cpa1_pc_recv(pc, out, sizeof out);
            if (k >= 24 && out[9] == 0x81) got = true;
        }
    }
    CHECK(seen_confirmed_waiting && got);
    CHECK(r.sealed_before_ok == 0);
    run_free(&r);
    cpa1_pc_destroy(pc);
}

int main(void) {
    if (!cpa1_modem_init()) { printf("modem init failed\n"); return 1; }
    test_core_vectors();
    test_session_vectors_v2();
    test_session_vectors_v1();
    test_probe();
    test_call();
    test_v2_wrong(1, false);
    test_v2_wrong(2, true);
    test_v2_wrong(3, false);
    test_v2_wrong(3, true);
    test_v2_cancel();
    test_code_entry_v1();
    test_code_wrong3_v1(false);
    test_code_wrong3_v1(true);
    test_code_after_confirmed_v1();
    test_forged_ack();
    test_not_heard();
    chan_t near_q = {-6.0f, -75.0f}, mid = {-20.0f, -62.0f}, far = {-30.0f, -52.0f};
    test_exchange("near, quiet room", near_q, near_q, true, false);
    test_exchange("0.5 m, room", mid, mid, false, false);
    test_exchange("1 m, noisy room", far, far, false, false);
    test_exchange("0.5 m, room", mid, mid, false, true);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
