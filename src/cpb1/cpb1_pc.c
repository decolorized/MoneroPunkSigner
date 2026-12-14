// CPB1 PC endpoint (ColdPunk tools/docs/ble_link.md v2.1, ble_client.md v2.1).
// A C port of tools/ble_link/cpb1_client.py (Cpb1Client) without asyncio:
// the program pumps frames in and out, this file keeps the state.
//
// SPDX-License-Identifier: MIT
#include "cpb1_pc.h"

#include <stdlib.h>
#include <string.h>

#include "crypto/aead_chacha.h"
#include "crypto/hash.h"
#include "crypto/memzero.h"
#include "crypto/pair.h"
#include "crypto/pake.h"
#include "crypto/x25519.h"

// src/cpa1/cpa1_os_random.c (the same OS generator as the sound link)
extern bool cpa1_os_random(void* out, size_t n);

#define F_DATA   0x01
#define F_CREDIT 0x02
#define F_CLOSE  0x03

#define REC_HELLO    0x01
#define REC_HELLO_R  0x02
#define REC_REVEAL   0x03                   // v1
#define REC_CONFIRM  0x03                   // v2
#define REC_ABORT    0x04
#define REC_SEALED   0x10
#define IN_CONFIRMED 0x01
#define IN_LINK      0x02
#define IN_CLOSE     0x03
#define IN_PAIR_OFFER 0x04                 // 0.3.41, PC -> device
#define IN_PAIRED    0x05                  // 0.3.41, device -> PC
#define HF_PAIRED    0x01                  // HELLO / HELLO_R flags: paired handshake
#define P3_EVT_LOG   0x90

#define SEALED_OVER  (8 + 16)              // ctr + tag
#define LINK_OVER    49                    // body - 49 = protocol 3 payload (§7.2)
#define TX_CAP       (2u * (CPB1_PC_MAX_BODY + 64u) + 8192u)
#define RX_CAP       (CPB1_PC_RX_WINDOW + 600u)
#define CTL_MAX      8                     // CREDIT / CLOSE frames waiting
#define PEND_MAX     16                    // protocol-3 messages before READY
#define TXREC_MAX    64                    // records tracked for the send progress
#define CTR_LIMIT    0x100000000ull        // §8.5: the session ends before 2^32

typedef struct { uint8_t* p; uint32_t n; } msg_t;
typedef struct { uint32_t start, total; } txrec_t;    // stream position, record bytes

struct cpb1_pc {
    cpb1_pc_port_t port;
    char     chosen[CPB1_PC_NAME_MAX + 1];
    uint16_t mtu;

    cpb1_pc_state_t state;
    cpb1_pc_error_t error;
    uint8_t  reason;

    // session
    uint8_t  hs;                           // handshake version 1 / 2
    uint8_t  sk[32], pk[32], nonce[16];    // v1 sk_pc / pk_pc; v2 y_pc / Y_pc
    uint32_t link_id;
    char     program[CPB1_PC_PROG_MAX + 1];
    uint8_t  hello[63 + CPB1_PC_PROG_MAX];  size_t hello_n;
    // pairing (0.3.41, §8.8)
    bool     pair_mode;                    // paired HELLO sent (no code)
    bool     pair_offer;                   // offer the static key after a code session
    uint8_t  pair_priv[32], pair_pub[32];  // s_pc / S_pc
    char     pc_name[CPB1_PC_PC_NAME_MAX + 1];
    uint8_t  devs[CPB1_PC_PAIR_DEVS][32];  int n_devs;
    uint8_t  features;
    bool     paired, offered, pair_new;
    int      paired_dev;
    uint8_t  new_dev_pub[32];
    uint8_t  k_pd[32], k_dp[32];
    char     sas[7];
    bool     keys, code_ok, dev_confirmed;
    uint8_t  tries_left;
    char     dev_name[CPB1_PC_NAME_MAX + 1];
    char     dev_id[17];
    uint64_t ctr_tx, ctr_rx;
    uint32_t t_start;                      // state entered (timeouts)
    uint32_t now;                          // last time seen (tick / frames)

    // transport, send side (ble_client.md §6.1)
    uint16_t tx_seq;
    uint32_t sent;                         // stream bytes framed so far
    uint32_t peer_limit, peer_consumed;
    uint8_t* tx;  size_t tx_head, tx_len;  // unframed stream bytes: tx[tx_head .. tx_head+tx_len)
    uint8_t  ctl[CTL_MAX][9]; uint8_t ctl_n[CTL_MAX]; unsigned ctl_r, ctl_cnt;
    txrec_t  txrec[TXREC_MAX]; unsigned txrec_cnt;
    uint32_t tx_last_y;                    // Y of the last record the device took whole
    uint32_t stream_end;                   // stream position after the last queued byte

    // transport, receive side
    uint16_t rx_seq;
    uint32_t rx_consumed, rx_limit;
    uint8_t* rx;  size_t rx_len;
    bool     rx_prog; uint32_t rx_done, rx_total;

    // protocol 3
    msg_t    pend[PEND_MAX]; unsigned pend_cnt;
    msg_t    inbox[CPB1_PC_INBOX_MAX]; unsigned in_r, in_cnt;
    unsigned outstanding;

    // counters
    uint64_t bytes_tx, bytes_rx;
    uint32_t frames_tx, frames_rx;
};

// ------------------------------------------------------------------ helpers
static void put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t get64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static void* p_alloc(const cpb1_pc_t* p, size_t n) { return p->port.alloc ? p->port.alloc(n) : malloc(n); }
static void  p_free(const cpb1_pc_t* p, void* m) { if (!m) return; if (p->port.free) p->port.free(m); else free(m); }
static bool  p_random(const cpb1_pc_t* p, void* out, size_t n) {
    return p->port.random ? p->port.random(out, n) : cpa1_os_random(out, n);
}

static void wipe_keys(cpb1_pc_t* p) {
    mw_memzero(p->sk, sizeof p->sk);
    mw_memzero(p->pk, sizeof p->pk);
    mw_memzero(p->pair_priv, sizeof p->pair_priv);
    mw_memzero(p->k_pd, sizeof p->k_pd);
    mw_memzero(p->k_dp, sizeof p->k_dp);
    mw_memzero(p->sas, sizeof p->sas);
    p->keys = false;
}

static void ctl_push(cpb1_pc_t* p, const uint8_t* f, uint8_t n) {
    if (p->ctl_cnt >= CTL_MAX) return;           // cannot happen: at most CREDIT + CLOSE pending
    unsigned i = (p->ctl_r + p->ctl_cnt) % CTL_MAX;
    memcpy(p->ctl[i], f, n); p->ctl_n[i] = n; p->ctl_cnt++;
}
static void queue_credit(cpb1_pc_t* p) {
    uint8_t f[9]; f[0] = F_CREDIT; put32(f + 1, p->rx_consumed); put32(f + 5, CPB1_PC_RX_WINDOW);
    ctl_push(p, f, 9);
}

// Appends one record to the outgoing stream. `b1` (n1 bytes) and `b2` (n2) form the body.
static bool stream_room(const cpb1_pc_t* p, size_t n) { return p->tx_len + n <= TX_CAP; }
static uint8_t* stream_reserve(cpb1_pc_t* p, size_t n) {
    if (!stream_room(p, n)) return NULL;
    if (p->tx_head + p->tx_len + n > TX_CAP) {          // compact
        memmove(p->tx, p->tx + p->tx_head, p->tx_len);
        p->tx_head = 0;
    }
    uint8_t* w = p->tx + p->tx_head + p->tx_len;
    p->tx_len += n;
    p->stream_end += (uint32_t)n;
    return w;
}
static bool queue_record(cpb1_pc_t* p, uint8_t type, const uint8_t* body, size_t n) {
    uint8_t* w = stream_reserve(p, 5 + n);
    if (!w) return false;
    w[0] = type; put32(w + 1, (uint32_t)n);
    if (n) memcpy(w + 5, body, n);
    return true;
}

static void nonce_aad(const cpb1_pc_t* p, uint64_t ctr, uint8_t nonce[12], uint8_t aad[17]) {
    memset(nonce, 0, 4); put64(nonce + 4, ctr);
    memcpy(aad, "CPB1", 4); put32(aad + 4, p->link_id); aad[8] = REC_SEALED; put64(aad + 9, ctr);
}

// SEALED{tag ‖ data} straight into the stream (§8.5).
static bool queue_sealed(cpb1_pc_t* p, uint8_t inner_tag, const uint8_t* data, size_t n) {
    size_t inner_n = 1 + n, body_n = 8 + inner_n + 16;
    if (body_n > CPB1_PC_MAX_BODY || p->ctr_tx >= CTR_LIMIT) return false;
    uint8_t* inner = (uint8_t*)p_alloc(p, inner_n);
    if (!inner) return false;
    uint32_t start = p->stream_end;
    uint8_t* w = stream_reserve(p, 5 + body_n);
    if (!w) { p_free(p, inner); return false; }
    inner[0] = inner_tag; if (n) memcpy(inner + 1, data, n);
    uint8_t nonce[12], aad[17];
    nonce_aad(p, p->ctr_tx, nonce, aad);
    w[0] = REC_SEALED; put32(w + 1, (uint32_t)body_n);
    put64(w + 5, p->ctr_tx);
    mw_aead_chacha_seal(p->k_pd, nonce, aad, sizeof aad, inner, inner_n, w + 13);
    mw_memzero(inner, inner_n); p_free(p, inner);
    p->ctr_tx++;
    // send progress (§7.2, client §10): only LINK messages from 1 KiB
    if (inner_tag == IN_LINK && n >= CPB1_PC_PROGRESS_MIN + 24 && p->txrec_cnt < TXREC_MAX)
        p->txrec[p->txrec_cnt++] = (txrec_t){ start, (uint32_t)(5 + body_n) };
    return true;
}

static void queue_abort(cpb1_pc_t* p, uint8_t reason) {
    queue_record(p, REC_ABORT, &reason, 1);
}

// End the session. `send_abort` >= 0: ABORT(reason) record first (before READY).
static void end(cpb1_pc_t* p, cpb1_pc_error_t e, uint8_t reason, int send_abort, bool close_frame) {
    if (p->state == CPB1_PC_ENDED) return;
    if (send_abort >= 0) queue_abort(p, (uint8_t)send_abort);
    if (close_frame) { uint8_t f[2] = { F_CLOSE, reason }; ctl_push(p, f, 2); }
    p->state = CPB1_PC_ENDED; p->error = e; p->reason = reason;
    wipe_keys(p);
    for (unsigned i = 0; i < p->pend_cnt; i++) { mw_memzero(p->pend[i].p, p->pend[i].n); p_free(p, p->pend[i].p); }
    p->pend_cnt = 0;
}
// Transport / format error (§6.5): CLOSE(7) frame and disconnect.
static void fail_transport(cpb1_pc_t* p) {
    p->tx_len = 0;                       // nothing more of the stream
    end(p, CPB1_PC_E_TRANSPORT, CPB1_PC_R_FORMAT, -1, true);
}
static void fail_crypto(cpb1_pc_t* p) {  // §8.5: no ABORT, just drop
    p->tx_len = 0;
    end(p, CPB1_PC_E_CRYPTO, CPB1_PC_R_CRYPTO, -1, false);
}

// ------------------------------------------------------------------ names, INFO
static bool hex4(const char* s) {
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
bool cpb1_pc_name_valid(const char* n) {
    if (!n || strncmp(n, "ColdPunk ", 9) != 0) return false;
    const char* s = n + 9; size_t l = strlen(s);
    if (l == 5 && s[0] == '?') return hex4(s + 1);
    if (l == 4) return hex4(s);
    if (l == 9) return hex4(s) && s[4] == '-' && hex4(s + 5);
    return false;
}
bool cpb1_pc_name_id(const char* n, char out[10]) {
    out[0] = 0;
    if (!cpb1_pc_name_valid(n)) return false;
    if (strlen(n + 9) == 9) { memcpy(out, n + 9, 9); out[9] = 0; }
    return true;
}
int cpb1_pc_info_parse(const uint8_t* v, size_t n, char* name, size_t cap,
                    uint16_t* w0, uint16_t* mtu, uint8_t* proto, uint8_t* hs) {
    if (name && cap) name[0] = 0;
    if (!v || n < 12 || memcmp(v, "CPB1", 4) != 0) return CPB1_INFO_NOT_CPB1;
    if (v[4] != 1 && v[4] != 2) return CPB1_INFO_NEWER;
    if (hs) *hs = v[4];
    size_t k = v[11];
    if (12 + k > n) return CPB1_INFO_NOT_CPB1;
    if (proto) *proto = v[6];
    if (w0) *w0 = get16(v + 7);
    if (mtu) *mtu = get16(v + 9);
    if (name && cap) {
        size_t c = k < cap - 1 ? k : cap - 1;
        memcpy(name, v + 12, c); name[c] = 0;
    }
    return CPB1_INFO_OK;
}

// ------------------------------------------------------------------ create
cpb1_pc_t* cpb1_pc_create_ex(const cpb1_pc_port_t* port, uint8_t hs_version, const char* chosen_name,
                             const char* program, uint16_t mtu, uint32_t now_ms,
                             const uint8_t sk_pc[32], const uint8_t nonce_pc[16], uint32_t link_id) {
    cpb1_pc_port_t pt = {0};
    if (port) pt = *port;
    if (hs_version != 1 && hs_version != 2) return NULL;
    if (!chosen_name || strlen(chosen_name) == 0 || strlen(chosen_name) > CPB1_PC_NAME_MAX) return NULL;
    cpb1_pc_t* p = (cpb1_pc_t*)(pt.alloc ? pt.alloc(sizeof *p) : malloc(sizeof *p));
    if (!p) return NULL;
    memset(p, 0, sizeof *p);
    p->port = pt;
    p->tx = (uint8_t*)p_alloc(p, TX_CAP);
    p->rx = (uint8_t*)p_alloc(p, RX_CAP);
    if (!p->tx || !p->rx) { cpb1_pc_destroy(p); return NULL; }
    strcpy(p->chosen, chosen_name);
    p->mtu = 23; cpb1_pc_set_mtu(p, mtu);
    p->peer_limit = CPB1_PC_W0;
    p->rx_limit = CPB1_PC_RX_WINDOW;
    p->tries_left = CPB1_PC_CODE_TRIES;
    p->paired_dev = -1;

    bool ok = true;
    if (sk_pc) memcpy(p->sk, sk_pc, 32); else ok = ok && p_random(p, p->sk, 32);
    if (nonce_pc) memcpy(p->nonce, nonce_pc, 16); else ok = ok && p_random(p, p->nonce, 16);
    p->link_id = link_id;
    while (ok && p->link_id == 0) {
        uint8_t r[4]; ok = p_random(p, r, 4); p->link_id = get32(r);
    }
    if (!ok) { cpb1_pc_destroy(p); return NULL; }
    p->hs = hs_version;
    size_t m = program ? strlen(program) : 0;
    if (m > CPB1_PC_PROG_MAX) {                        // cut on a UTF-8 character boundary
        m = CPB1_PC_PROG_MAX;
        while (m > 0 && ((uint8_t)program[m] & 0xC0) == 0x80) m--;
    }
    if (m) memcpy(p->program, program, m);
    p->program[m] = 0;
    queue_credit(p);                                   // my credit for the device (§6.3)
    p->t_start = p->now = now_ms;
    if (p->hs == 2) {                                  // the code first (client §7.1)
        p->state = CPB1_PC_CODE;
        return p;
    }

    // v1: HELLO body (§8.7) right away
    mw_x25519_base(p->pk, p->sk);
    uint8_t* h = p->hello;
    h[0] = 1; h[1] = 0; put32(h + 2, p->link_id);
    mw_sha256_ctx c; mw_sha256_init(&c);
    mw_sha256_update(&c, (const uint8_t*)"cpb1 commit", 11);
    mw_sha256_update(&c, p->pk, 32); mw_sha256_update(&c, p->nonce, 16);
    mw_sha256_final(&c, h + 6);
    h[38] = (uint8_t)m; if (m) memcpy(h + 39, program, m);
    p->hello_n = 39 + m;
    queue_record(p, REC_HELLO, p->hello, p->hello_n);
    p->state = CPB1_PC_HELLO;
    return p;
}

cpb1_pc_t* cpb1_pc_create(const cpb1_pc_port_t* port, uint8_t hs_version, const char* chosen_name,
                          const char* program, uint16_t mtu, uint32_t now_ms) {
    return cpb1_pc_create_ex(port, hs_version, chosen_name, program, mtu, now_ms, NULL, NULL, 0);
}

void cpb1_pc_destroy(cpb1_pc_t* p) {
    if (!p) return;
    wipe_keys(p);
    for (unsigned i = 0; i < p->pend_cnt; i++) { mw_memzero(p->pend[i].p, p->pend[i].n); p_free(p, p->pend[i].p); }
    for (unsigned i = 0; i < p->in_cnt; i++) {
        msg_t* m = &p->inbox[(p->in_r + i) % CPB1_PC_INBOX_MAX];
        mw_memzero(m->p, m->n); p_free(p, m->p);
    }
    if (p->tx) { mw_memzero(p->tx, TX_CAP); p_free(p, p->tx); }
    if (p->rx) { mw_memzero(p->rx, RX_CAP); p_free(p, p->rx); }
    cpb1_pc_port_t pt = p->port;
    mw_memzero(p, sizeof *p);
    if (pt.free) pt.free(p); else free(p);
}

void cpb1_pc_set_mtu(cpb1_pc_t* p, uint16_t mtu) {
    if (mtu < CPB1_PC_MTU_MIN) mtu = CPB1_PC_MTU_MIN;
    if (mtu > CPB1_PC_MTU_MAX) mtu = CPB1_PC_MTU_MAX;
    p->mtu = mtu;
}

// ------------------------------------------------------------------ session
static void go_ready_if_both(cpb1_pc_t* p) {
    if (p->state != (p->hs == 2 ? CPB1_PC_CONFIRM : CPB1_PC_CODE) || !p->code_ok || !p->dev_confirmed) return;
    p->state = CPB1_PC_READY;
    for (unsigned i = 0; i < p->pend_cnt; i++) {       // messages queued before READY
        if (p->state == CPB1_PC_READY && queue_sealed(p, IN_LINK, p->pend[i].p, p->pend[i].n))
            p->outstanding++;
        mw_memzero(p->pend[i].p, p->pend[i].n); p_free(p, p->pend[i].p);
    }
    p->pend_cnt = 0;
}

static void on_abort(cpb1_pc_t* p, const uint8_t* b, uint32_t n) {
    uint8_t r = n ? b[0] : 0;
    cpb1_pc_error_t e = CPB1_PC_E_ABORT;
    if (r == CPB1_PC_R_USER && p->hs == 1 && p->state == CPB1_PC_CODE) e = CPB1_PC_E_REJECTED;
    else if (r == CPB1_PC_R_CODE && p->hs == 2) e = CPB1_PC_E_WRONG_CODE;
    if (p->pair_mode && (r == CPB1_PC_R_PAIR || (r == CPB1_PC_R_VERSION && p->state == CPB1_PC_HELLO)))
        e = CPB1_PC_E_UNPAIRED;            // the device does not know this PC (§8.8)
    else if (r == CPB1_PC_R_VERSION) e = CPB1_PC_E_VERSION;
    else if (r == CPB1_PC_R_NAME) e = CPB1_PC_E_WRONG_DEVICE;
    p->tx_len = 0;
    end(p, e, r, -1, false);
}

// v2 (§8.2, §8.3, client §7.1 steps 3-6).
static void on_hello_r2(cpb1_pc_t* p, const uint8_t* b, uint32_t n, uint32_t now) {
    if (n < 68 || n != 68u + b[67] || b[67] < 1 || b[67] > CPB1_PC_NAME_MAX) {
        end(p, CPB1_PC_E_TRANSPORT, CPB1_PC_R_FORMAT, CPB1_PC_R_FORMAT, false); return;
    }
    if (b[0] != 2 || b[1] != 0 || b[66] != 3) {        // version, flags, protocol 3
        end(p, CPB1_PC_E_VERSION, CPB1_PC_R_VERSION, CPB1_PC_R_VERSION, false); return;
    }
    const unsigned nl = b[67];
    memcpy(p->dev_name, b + 68, nl); p->dev_name[nl] = 0;
    for (unsigned i = 0; i < nl; i++)
        if ((uint8_t)p->dev_name[i] < 0x20 || (uint8_t)p->dev_name[i] > 0x7E) p->dev_name[i] = '?';
    if (strlen(p->chosen) != nl || memcmp(p->chosen, b + 68, nl) != 0) {
        end(p, CPB1_PC_E_WRONG_DEVICE, CPB1_PC_R_NAME, CPB1_PC_R_NAME, false); return;
    }
    // ISK = PAKE(y_pc, Y_dev); Y_dev or K all zero: ABORT(6)
    const uint8_t* y_dev = b + 2;
    uint8_t isk[32];
    bool ok = !mw_ct_is_zero(y_dev, 32) &&
              mw_pake_isk(isk, p->sk, y_dev, p->pk, y_dev, p->hello + 2, 20);
    mw_memzero(p->sk, sizeof p->sk);
    if (!ok) {
        mw_memzero(isk, sizeof isk);
        end(p, CPB1_PC_E_CRYPTO, CPB1_PC_R_CRYPTO, CPB1_PC_R_CRYPTO, false); return;
    }
    // th = SHA256("ColdPunk-ble-v2" | len | HELLO | len | HELLO_R without tag_dev)
    uint8_t th[32], len4[4];
    mw_sha256_ctx c; mw_sha256_init(&c);
    mw_sha256_update(&c, (const uint8_t*)"ColdPunk-ble-v2", 15);
    put32(len4, (uint32_t)p->hello_n); mw_sha256_update(&c, len4, 4); mw_sha256_update(&c, p->hello, p->hello_n);
    put32(len4, n - 16);               mw_sha256_update(&c, len4, 4);
    mw_sha256_update(&c, b, 50); mw_sha256_update(&c, b + 66, n - 66);
    mw_sha256_final(&c, th);
    uint8_t prk[32], tag_dev[16], tag_pc[16];
    mw_hkdf_extract(prk, th, 32, isk, 32);
    mw_hkdf_expand(p->k_pd, 32, prk, (const uint8_t*)"cpb2 key pc->dev", 16);
    mw_hkdf_expand(p->k_dp, 32, prk, (const uint8_t*)"cpb2 key dev->pc", 16);
    mw_hkdf_expand(tag_dev, 16, prk, (const uint8_t*)"cpb2 confirm dev", 16);
    mw_hkdf_expand(tag_pc, 16, prk, (const uint8_t*)"cpb2 confirm pc", 15);
    mw_memzero(isk, sizeof isk); mw_memzero(prk, sizeof prk); mw_memzero(th, sizeof th);
    mw_memzero(&c, sizeof c);
    const int good = mw_ct_equal(tag_dev, b + 50, 16);
    mw_memzero(tag_dev, sizeof tag_dev);
    if (!good) {                                       // wrong code or another device: NO CONFIRM
        mw_memzero(tag_pc, sizeof tag_pc);
        end(p, CPB1_PC_E_WRONG_CODE, CPB1_PC_R_CODE, CPB1_PC_R_CODE, false); return;
    }
    queue_record(p, REC_CONFIRM, tag_pc, 16);
    mw_memzero(tag_pc, sizeof tag_pc);
    p->keys = true;
    p->code_ok = true;
    p->state = CPB1_PC_CONFIRM;
    p->t_start = now;
}

// Paired HELLO_R (§8.8): the device's proof is checked against every kept key.
static void on_hello_rp(cpb1_pc_t* p, const uint8_t* b, uint32_t n, uint32_t now) {
    if (n < 68 || n != 68u + b[67] || b[67] < 1 || b[67] > CPB1_PC_NAME_MAX) {
        end(p, CPB1_PC_E_TRANSPORT, CPB1_PC_R_FORMAT, CPB1_PC_R_FORMAT, false); return;
    }
    if (b[0] != 2 || b[1] != HF_PAIRED || b[66] != 3) {
        end(p, CPB1_PC_E_VERSION, CPB1_PC_R_VERSION, CPB1_PC_R_VERSION, false); return;
    }
    const unsigned nl = b[67];
    memcpy(p->dev_name, b + 68, nl); p->dev_name[nl] = 0;
    for (unsigned i = 0; i < nl; i++)
        if ((uint8_t)p->dev_name[i] < 0x20 || (uint8_t)p->dev_name[i] > 0x7E) p->dev_name[i] = '?';
    if (strlen(p->chosen) != nl || memcmp(p->chosen, b + 68, nl) != 0) {
        end(p, CPB1_PC_E_WRONG_DEVICE, CPB1_PC_R_NAME, CPB1_PC_R_NAME, false); return;
    }
    // th = SHA256("ColdPunk-ble-v2p" | len | HELLO | len | HELLO_R without tag_dev)
    uint8_t th[32], len4[4];
    mw_sha256_ctx c; mw_sha256_init(&c);
    mw_sha256_update(&c, (const uint8_t*)"ColdPunk-ble-v2p", 16);
    put32(len4, (uint32_t)p->hello_n); mw_sha256_update(&c, len4, 4); mw_sha256_update(&c, p->hello, p->hello_n);
    put32(len4, n - 16);               mw_sha256_update(&c, len4, 4);
    mw_sha256_update(&c, b, 50); mw_sha256_update(&c, b + 66, n - 66);
    mw_sha256_final(&c, th);
    mw_memzero(&c, sizeof c);
    const uint8_t* E_dev = b + 2;
    uint8_t tag_pc[16];
    int found = -1;
    for (int i = 0; i < p->n_devs && found < 0; i++) {
        uint8_t isk[32], prk[32], tag_dev[16];
        if (!mw_pair_isk_pc(isk, p->sk, p->pair_priv, E_dev, p->devs[i], p->pk, p->hello + 2, 20)) {
            mw_memzero(isk, sizeof isk); continue;
        }
        mw_hkdf_extract(prk, th, 32, isk, 32);
        mw_hkdf_expand(tag_dev, 16, prk, (const uint8_t*)"cpb2 confirm dev", 16);
        if (mw_ct_equal(tag_dev, b + 50, 16)) {
            found = i;
            mw_hkdf_expand(p->k_pd, 32, prk, (const uint8_t*)"cpb2 key pc->dev", 16);
            mw_hkdf_expand(p->k_dp, 32, prk, (const uint8_t*)"cpb2 key dev->pc", 16);
            mw_hkdf_expand(tag_pc, 16, prk, (const uint8_t*)"cpb2 confirm pc", 15);
        }
        mw_memzero(isk, sizeof isk); mw_memzero(prk, sizeof prk); mw_memzero(tag_dev, sizeof tag_dev);
    }
    mw_memzero(p->sk, sizeof p->sk);
    mw_memzero(th, sizeof th);
    if (found < 0) {                       // not the paired device: ABORT 10, no fallback
        end(p, CPB1_PC_E_PAIR_FAIL, CPB1_PC_R_PAIR, CPB1_PC_R_PAIR, false); return;
    }
    queue_record(p, REC_CONFIRM, tag_pc, 16);
    mw_memzero(tag_pc, sizeof tag_pc);
    p->paired_dev = found;
    p->keys = true;
    p->code_ok = true;
    p->state = CPB1_PC_CONFIRM;
    p->t_start = now;
}

static void on_hello_r(cpb1_pc_t* p, const uint8_t* b, uint32_t n, uint32_t now) {
    if (p->pair_mode) { on_hello_rp(p, b, n, now); return; }
    if (p->hs == 2) { on_hello_r2(p, b, n, now); return; }
    if (n < 52 || n != 52u + b[51] || b[51] < 1 || b[51] > CPB1_PC_NAME_MAX) {
        end(p, CPB1_PC_E_TRANSPORT, CPB1_PC_R_FORMAT, CPB1_PC_R_FORMAT, false); return;
    }
    if (b[0] != 1 || b[1] != 0 || b[50] != 3) {        // §8.2: version, flags, protocol 3
        end(p, CPB1_PC_E_VERSION, CPB1_PC_R_VERSION, CPB1_PC_R_VERSION, false); return;
    }
    memcpy(p->dev_name, b + 52, b[51]); p->dev_name[b[51]] = 0;
    for (unsigned i = 0; i < b[51]; i++)               // printable for the UI
        if ((uint8_t)p->dev_name[i] < 0x20 || (uint8_t)p->dev_name[i] > 0x7E) p->dev_name[i] = '?';
    if (strlen(p->chosen) != b[51] || memcmp(p->chosen, b + 52, b[51]) != 0) {
        end(p, CPB1_PC_E_WRONG_DEVICE, CPB1_PC_R_NAME, CPB1_PC_R_NAME, false); return;
    }
    // REVEAL, then the keys (§8.3)
    uint8_t rv[48]; memcpy(rv, p->pk, 32); memcpy(rv + 32, p->nonce, 16);
    queue_record(p, REC_REVEAL, rv, sizeof rv);
    uint8_t shared[32];
    mw_x25519(shared, p->sk, b + 2);
    mw_memzero(p->sk, sizeof p->sk);
    if (mw_ct_is_zero(shared, 32)) {
        mw_memzero(shared, 32);
        end(p, CPB1_PC_E_CRYPTO, CPB1_PC_R_CRYPTO, CPB1_PC_R_CRYPTO, false); return;
    }
    uint8_t th[32], len4[4];
    mw_sha256_ctx c; mw_sha256_init(&c);
    mw_sha256_update(&c, (const uint8_t*)"ColdPunk-ble-v1", 15);
    put32(len4, (uint32_t)p->hello_n); mw_sha256_update(&c, len4, 4); mw_sha256_update(&c, p->hello, p->hello_n);
    put32(len4, n);                    mw_sha256_update(&c, len4, 4); mw_sha256_update(&c, b, n);
    put32(len4, 48);                   mw_sha256_update(&c, len4, 4); mw_sha256_update(&c, rv, 48);
    mw_sha256_final(&c, th);
    uint8_t prk[32], s4[4];
    mw_hkdf_extract(prk, th, 32, shared, 32);
    mw_hkdf_expand(p->k_pd, 32, prk, (const uint8_t*)"cpb1 key pc->dev", 16);
    mw_hkdf_expand(p->k_dp, 32, prk, (const uint8_t*)"cpb1 key dev->pc", 16);
    mw_hkdf_expand(s4, 4, prk, (const uint8_t*)"cpb1 sas", 8);
    uint32_t v = ((uint32_t)s4[0] << 24 | (uint32_t)s4[1] << 16 | (uint32_t)s4[2] << 8 | s4[3]) % 1000000u;
    for (int i = 5; i >= 0; i--) { p->sas[i] = (char)('0' + v % 10); v /= 10; }
    p->sas[6] = 0;
    mw_memzero(shared, 32); mw_memzero(prk, 32); mw_memzero(s4, 4); mw_memzero(th, 32);
    p->keys = true;
    p->state = CPB1_PC_CODE;
    p->t_start = now;
}

// Opens a SEALED body with k_dp and the next ctr; inner goes to a new buffer.
static uint8_t* open_sealed(cpb1_pc_t* p, const uint8_t* b, uint32_t n, size_t* inner_n) {
    if (n < 8 + 1 + 16) return NULL;
    uint64_t ctr = get64(b);
    if (ctr != p->ctr_rx || ctr >= CTR_LIMIT) return NULL;
    size_t ct_n = n - 8;
    uint8_t* inner = (uint8_t*)p_alloc(p, ct_n);
    if (!inner) return NULL;
    uint8_t nonce[12], aad[17];
    nonce_aad(p, ctr, nonce, aad);
    if (mw_aead_chacha_open(p->k_dp, nonce, aad, sizeof aad, b + 8, ct_n, inner) != 0) {
        p_free(p, inner); return NULL;
    }
    p->ctr_rx++;
    *inner_n = ct_n - 16;
    return inner;
}

static void on_sealed(cpb1_pc_t* p, const uint8_t* b, uint32_t n) {
    size_t in_n = 0;
    uint8_t* in = open_sealed(p, b, n, &in_n);
    if (!in) { fail_crypto(p); return; }
    if (!p->dev_confirmed) {                       // the first SEALED = CONFIRMED (§8.5)
        if (in_n < 2 || in[0] != IN_CONFIRMED || in[1] > 16 || in_n < 2u + in[1]) {
            p_free(p, in); fail_crypto(p); return;
        }
        char id[17]; memcpy(id, in + 2, in[1]); id[in[1]] = 0;
        p->features = in_n > 2u + in[1] ? in[2 + in[1]] : 0;   // 0.3.41 features byte
        p_free(p, in);
        for (unsigned i = 0; id[i]; i++) if ((uint8_t)id[i] < 0x20 || (uint8_t)id[i] > 0x7E) id[i] = '?';
        char nid[10];
        cpb1_pc_name_id(p->dev_name, nid);
        if (nid[0] && strcmp(nid, id) != 0) {      // name with ID: must be the same ID
            p->tx_len = 0; end(p, CPB1_PC_E_WRONG_DEVICE, CPB1_PC_R_NAME, -1, false); return;
        }
        strcpy(p->dev_id, id);
        p->dev_confirmed = true;
        p->paired = p->pair_mode;
        // §8.8: offer this PC's key right after CONFIRMED (code sessions of
        // devices with FEAT_PAIR only: 0.3.40 would drop the link)
        if (p->hs == 2 && !p->pair_mode && p->pair_offer && (p->features & CPB1_PC_FEAT_PAIR)) {
            uint8_t o[32 + 1 + CPB1_PC_PC_NAME_MAX];
            size_t nn = strlen(p->pc_name);
            memcpy(o, p->pair_pub, 32); o[32] = (uint8_t)nn; memcpy(o + 33, p->pc_name, nn);
            if (queue_sealed(p, IN_PAIR_OFFER, o, 33 + nn)) p->offered = true;
        }
        go_ready_if_both(p);
        return;
    }
    if (in_n >= 1 && in[0] == IN_PAIRED) {         // §8.8: anywhere in the stream, not a reply
        if (in_n == 33 && p->offered && !mw_ct_is_zero(in + 1, 32)) {
            memcpy(p->new_dev_pub, in + 1, 32);
            p->pair_new = true;
        }
        p_free(p, in);
        return;
    }
    if (in_n >= 1 && in[0] == IN_LINK) {
        size_t mn = in_n - 1;
        if (p->in_cnt >= CPB1_PC_INBOX_MAX || mn < 24) {   // nobody reads, or not a message
            mw_memzero(in, in_n); p_free(p, in);
            p->tx_len = 0; end(p, CPB1_PC_E_CRYPTO, CPB1_PC_R_FORMAT, -1, false); return;
        }
        memmove(in, in + 1, mn);
        if (in[9] != P3_EVT_LOG && p->outstanding) p->outstanding--;
        msg_t* m = &p->inbox[(p->in_r + p->in_cnt) % CPB1_PC_INBOX_MAX];
        m->p = in; m->n = (uint32_t)mn; p->in_cnt++;
        return;
    }
    if (in_n >= 1 && in[0] == IN_CLOSE) {
        uint8_t r = in_n > 1 ? in[1] : 0;
        p_free(p, in);
        p->tx_len = 0; end(p, CPB1_PC_E_CLOSED, r, -1, false); return;
    }
    p_free(p, in); fail_crypto(p);
}

static void on_record(cpb1_pc_t* p, uint8_t t, const uint8_t* b, uint32_t n, uint32_t now) {
    switch (p->state) {
    case CPB1_PC_HELLO:
        if (t == REC_ABORT) on_abort(p, b, n);
        else if (t == REC_HELLO_R) on_hello_r(p, b, n, now);
        else end(p, CPB1_PC_E_TRANSPORT, CPB1_PC_R_FORMAT, CPB1_PC_R_FORMAT, false);
        break;
    case CPB1_PC_CONFIRM:                          // v2: CONFIRMED or ABORT (9: wrong code)
        if (t == REC_SEALED) on_sealed(p, b, n);
        else if (t == REC_ABORT) on_abort(p, b, n);
        else end(p, CPB1_PC_E_TRANSPORT, CPB1_PC_R_FORMAT, CPB1_PC_R_FORMAT, false);
        break;
    case CPB1_PC_CODE:
        if (p->hs == 2) {                          // v2: nothing sent but CREDIT yet
            if (t == REC_ABORT) on_abort(p, b, n);
            else end(p, CPB1_PC_E_TRANSPORT, CPB1_PC_R_FORMAT, CPB1_PC_R_FORMAT, false);
            break;
        }
        if (t == REC_SEALED) on_sealed(p, b, n);
        else if (t == REC_ABORT && !p->dev_confirmed) on_abort(p, b, n);
        else if (p->dev_confirmed) fail_crypto(p);   // plain record after CONFIRMED
        else end(p, CPB1_PC_E_TRANSPORT, CPB1_PC_R_FORMAT, CPB1_PC_R_FORMAT, false);
        break;
    case CPB1_PC_READY:
        if (t == REC_SEALED) on_sealed(p, b, n); else fail_crypto(p);
        break;
    default: break;
    }
}

// Whole records out of the receive buffer.
static void parse_records(cpb1_pc_t* p, uint32_t now) {
    size_t off = 0;
    while (p->state != CPB1_PC_ENDED && p->rx_len - off >= 5) {
        const uint8_t* r = p->rx + off;
        uint8_t t = r[0]; uint32_t n = get32(r + 1);
        if ((t != REC_HELLO_R && t != REC_ABORT && t != REC_SEALED) || n > CPB1_PC_MAX_BODY) {
            fail_transport(p); break;
        }
        size_t have = p->rx_len - off;
        if (t == REC_SEALED && n >= CPB1_PC_PROGRESS_MIN + LINK_OVER) {
            uint32_t y = n - LINK_OVER;
            uint64_t x = (uint64_t)(have < 5u + n ? have : 5u + n) * y / (5u + n);
            p->rx_prog = have < 5u + n; p->rx_total = y;
            p->rx_done = (uint32_t)(p->rx_prog && x >= y ? y - 1 : x);
            if (!p->rx_prog) p->rx_done = y;
        }
        if (have < 5u + n) break;
        on_record(p, t, r + 5, n, now);
        off += 5u + n;
        p->rx_consumed += 5u + n;
    }
    if (off) {
        memmove(p->rx, p->rx + off, p->rx_len - off);
        p->rx_len -= off;
    }
    // Re-grant after every whole record (ble_link.md §6.3). The PC counts
    // `consumed` per record, so the window must start fresh at each record
    // boundary: with the "half window" rule alone (client §6.2) a reply near
    // MAX_BODY after a few small records would not fit and both sides wait.
    if (off && p->state != CPB1_PC_ENDED) {
        p->rx_limit = p->rx_consumed + CPB1_PC_RX_WINDOW;
        queue_credit(p);
    }
}

void cpb1_pc_on_frame(cpb1_pc_t* p, const uint8_t* f, size_t n, uint32_t now_ms) {
    if (!p || p->state == CPB1_PC_ENDED) return;
    p->now = now_ms;
    p->frames_rx++;
    if (n < 1) { fail_transport(p); return; }
    switch (f[0]) {
    case F_DATA: {
        if (n < 4 || get16(f + 1) != p->rx_seq) { fail_transport(p); return; }
        size_t k = n - 3;
        if ((uint64_t)p->rx_consumed + p->rx_len + k > p->rx_limit || p->rx_len + k > RX_CAP) {
            fail_transport(p); return;                        // the device broke my credit
        }
        p->rx_seq++;
        memcpy(p->rx + p->rx_len, f + 3, k); p->rx_len += k;
        p->bytes_rx += k;
        parse_records(p, now_ms);
        break;
    }
    case F_CREDIT: {
        if (n < 9) { fail_transport(p); return; }
        uint32_t c = get32(f + 1), w = get32(f + 5);
        if ((uint64_t)c + w < p->peer_limit || c < p->peer_consumed) { fail_transport(p); return; }
        p->peer_consumed = c; p->peer_limit = c + w;
        while (p->txrec_cnt && p->txrec[0].start + p->txrec[0].total <= p->peer_consumed) {
            p->tx_last_y = p->txrec[0].total - 54;
            memmove(p->txrec, p->txrec + 1, (p->txrec_cnt - 1) * sizeof p->txrec[0]);
            p->txrec_cnt--;
        }
        break;
    }
    case F_CLOSE:
        p->tx_len = 0;
        end(p, CPB1_PC_E_CLOSED, n > 1 ? f[1] : 0, -1, false);
        break;
    default:
        fail_transport(p);
    }
}

size_t cpb1_pc_next_frame(cpb1_pc_t* p, uint8_t* out, size_t cap) {
    if (!p || !out) return 0;
    if (p->ctl_cnt) {
        unsigned i = p->ctl_r; uint8_t n = p->ctl_n[i];
        if (cap < n) return 0;
        memcpy(out, p->ctl[i], n);
        p->ctl_r = (p->ctl_r + 1) % CTL_MAX; p->ctl_cnt--;
        p->frames_tx++;
        return n;
    }
    if (!p->tx_len || p->sent >= p->peer_limit) return 0;
    size_t room = (size_t)p->mtu - 6;
    if (cap < 4) return 0;
    if (room > cap - 3) room = cap - 3;
    size_t k = p->tx_len < room ? p->tx_len : room;
    uint32_t credit = p->peer_limit - p->sent;
    if (k > credit) k = credit;
    out[0] = F_DATA; put16(out + 1, p->tx_seq);
    memcpy(out + 3, p->tx + p->tx_head, k);
    mw_memzero(p->tx + p->tx_head, k);
    p->tx_head += k; p->tx_len -= k;
    if (!p->tx_len) p->tx_head = 0;
    p->tx_seq++; p->sent += (uint32_t)k;
    p->bytes_tx += k; p->frames_tx++;
    return 3 + k;
}

void cpb1_pc_tick(cpb1_pc_t* p, uint32_t now_ms) {
    if (!p) return;
    p->now = now_ms;
    uint32_t el = now_ms - p->t_start;
    uint32_t lim = 0;
    if (p->state == CPB1_PC_HELLO) lim = CPB1_PC_T_HELLO_R_MS;
    else if (p->state == CPB1_PC_CODE) lim = p->hs == 2 ? CPB1_PC_T_CODE_MS : CPB1_PC_T_CODE1_MS;
    else if (p->state == CPB1_PC_CONFIRM) lim = CPB1_PC_T_CONFIRMED_MS;
    if (lim && el > lim)
        end(p, CPB1_PC_E_TIMEOUT, CPB1_PC_R_TIMEOUT, CPB1_PC_R_TIMEOUT, false);
}

void cpb1_pc_link_lost(cpb1_pc_t* p) {
    if (!p) return;
    p->tx_len = 0; p->ctl_cnt = 0;
    end(p, CPB1_PC_E_LOST, 0, -1, false);
}

bool cpb1_pc_drop_wanted(const cpb1_pc_t* p) {
    if (!p) return true;
    if (p->state != CPB1_PC_ENDED) return false;
    if (p->ctl_cnt) return false;
    return p->tx_len == 0 || p->sent >= p->peer_limit;   // the rest cannot go out anyway
}

// v2: the PAKE share with the code, then HELLO (§8.2, §8.3, client §7.1 step 2).
static cpb1_code_res_t send_hello2(cpb1_pc_t* p, const char code[7], uint32_t now) {
    uint8_t* h = p->hello;
    h[0] = 2; h[1] = 0; put32(h + 2, p->link_id); memcpy(h + 6, p->nonce, 16);
    char ci[5 + CPB1_PC_NAME_MAX + 1];
    memcpy(ci, "cpb2 ", 5); strcpy(ci + 5, p->chosen);
    uint8_t g[32];
    mw_pake_generator(g, code, ci, h + 2, 20);         // sid = link_id | nonce_pc
    bool ok = mw_pake_share(p->pk, p->sk, g);
    mw_memzero(g, sizeof g);
    if (!ok) { end(p, CPB1_PC_E_CRYPTO, CPB1_PC_R_CRYPTO, CPB1_PC_R_CRYPTO, false); return CPB1_CODE_NOT_NOW; }
    memcpy(h + 22, p->pk, 32);
    size_t m = strlen(p->program);
    h[54] = (uint8_t)m; if (m) memcpy(h + 55, p->program, m);
    p->hello_n = 55 + m;
    queue_record(p, REC_HELLO, p->hello, p->hello_n);
    p->state = CPB1_PC_HELLO;
    p->t_start = now;
    return CPB1_CODE_SENT;
}

cpb1_code_res_t cpb1_pc_enter_code(cpb1_pc_t* p, const char* typed) {
    if (!p || p->state != CPB1_PC_CODE || (p->hs == 1 && (!p->keys || p->code_ok))) return CPB1_CODE_NOT_NOW;
    char d[7]; int k = 0;
    for (const char* s = typed ? typed : ""; *s; s++) {
        if (*s >= '0' && *s <= '9') { if (k >= 6) { mw_memzero(d, sizeof d); return CPB1_CODE_FORMAT; } d[k++] = *s; }
    }
    if (k != 6) { mw_memzero(d, sizeof d); return CPB1_CODE_FORMAT; }
    d[6] = 0;
    if (p->hs == 2) {
        cpb1_code_res_t r = send_hello2(p, d, p->now);
        mw_memzero(d, sizeof d);
        return r;
    }
    int eq = mw_ct_equal(d, p->sas, 6);
    mw_memzero(d, sizeof d);
    if (eq) {
        p->code_ok = true;
        go_ready_if_both(p);
        return CPB1_CODE_OK;
    }
    if (p->tries_left) p->tries_left--;
    if (p->tries_left == 0) {
        end(p, CPB1_PC_E_CODE, CPB1_PC_R_USER, CPB1_PC_R_USER, false);
        return CPB1_CODE_FAILED;
    }
    return CPB1_CODE_WRONG;
}

// ------------------------------------------------------------------ pairing (0.3.41, §8.8)
void cpb1_pc_pair_pub(const uint8_t pc_priv[32], uint8_t pc_pub[32], uint8_t pc_id[8]) {
    uint8_t pub[32];
    mw_x25519_base(pub, pc_priv);
    if (pc_pub) memcpy(pc_pub, pub, 32);
    if (pc_id) mw_pair_pc_id(pub, pc_id);
}

uint8_t cpb1_pc_info_flags(const uint8_t* v, size_t n) {
    return (v && n > 5 && memcmp(v, "CPB1", 4) == 0) ? v[5] : 0;
}

bool cpb1_pc_use_pairing(cpb1_pc_t* p, const cpb1_pc_pairing_t* pr) {
    if (!p || !pr || !pr->pc_priv || p->hs != 2 || p->state != CPB1_PC_CODE || p->tx_len)
        return false;
    if (pr->n_devs < 0 || pr->n_devs > CPB1_PC_PAIR_DEVS || (pr->n_devs && !pr->dev_pubs)) return false;
    memcpy(p->pair_priv, pr->pc_priv, 32);
    mw_x25519_base(p->pair_pub, p->pair_priv);
    size_t nn = 0;
    for (const char* s = pr->pc_name ? pr->pc_name : ""; *s && nn < CPB1_PC_PC_NAME_MAX; s++)
        p->pc_name[nn++] = ((uint8_t)*s >= 0x20 && (uint8_t)*s < 0x7F) ? *s : '?';
    if (!nn) { memcpy(p->pc_name, "PC", 2); nn = 2; }
    p->pc_name[nn] = 0;
    p->pair_offer = pr->offer;
    if (pr->n_devs == 0) return true;
    // paired HELLO: 2 | 1 | link_id | nonce_pc | E_pc | pc_id | m | program
    p->n_devs = pr->n_devs;
    memcpy(p->devs, pr->dev_pubs, (size_t)pr->n_devs * 32);
    p->pair_mode = true;
    mw_x25519_base(p->pk, p->sk);                       // E_pc (p->sk = e_pc)
    uint8_t* h = p->hello;
    h[0] = 2; h[1] = HF_PAIRED; put32(h + 2, p->link_id); memcpy(h + 6, p->nonce, 16);
    memcpy(h + 22, p->pk, 32);
    mw_pair_pc_id(p->pair_pub, h + 54);
    size_t m = strlen(p->program);
    h[62] = (uint8_t)m; if (m) memcpy(h + 63, p->program, m);
    p->hello_n = 63 + m;
    queue_record(p, REC_HELLO, p->hello, p->hello_n);
    p->state = CPB1_PC_HELLO;
    p->t_start = p->now;
    return true;
}

bool cpb1_pc_take_paired(cpb1_pc_t* p, uint8_t dev_pub[32]) {
    if (!p || !p->pair_new) return false;
    memcpy(dev_pub, p->new_dev_pub, 32);
    p->pair_new = false;
    return true;
}

// ------------------------------------------------------------------ protocol 3
bool cpb1_pc_send(cpb1_pc_t* p, const uint8_t* msg, size_t n) {
    if (!p || !msg || n == 0 || p->state == CPB1_PC_ENDED) return false;
    if (8 + 1 + n + 16 > CPB1_PC_MAX_BODY) return false;
    if (p->state == CPB1_PC_READY) {
        if (!queue_sealed(p, IN_LINK, msg, n)) return false;
        p->outstanding++;
        return true;
    }
    if (p->pend_cnt >= PEND_MAX) return false;
    uint8_t* c = (uint8_t*)p_alloc(p, n);
    if (!c) return false;
    memcpy(c, msg, n);
    p->pend[p->pend_cnt++] = (msg_t){ c, (uint32_t)n };
    return true;
}

size_t cpb1_pc_peek(const cpb1_pc_t* p) {
    return (p && p->in_cnt) ? p->inbox[p->in_r].n : 0;
}

size_t cpb1_pc_recv(cpb1_pc_t* p, uint8_t* out, size_t cap) {
    if (!p || !p->in_cnt) return 0;
    msg_t* m = &p->inbox[p->in_r];
    if (cap < m->n) return 0;
    size_t n = m->n;
    memcpy(out, m->p, n);
    mw_memzero(m->p, n); p_free(p, m->p); m->p = NULL;
    p->in_r = (p->in_r + 1) % CPB1_PC_INBOX_MAX; p->in_cnt--;
    return n;
}

void cpb1_pc_close(cpb1_pc_t* p, uint8_t reason) {
    if (!p || p->state == CPB1_PC_ENDED) return;
    if (p->state == CPB1_PC_READY) {
        uint8_t r = reason;
        queue_sealed(p, IN_CLOSE, &r, 1);
        end(p, CPB1_PC_OK, reason, -1, false);
    } else {
        end(p, CPB1_PC_E_CANCELLED, reason, reason, false);
    }
}

void cpb1_pc_status(const cpb1_pc_t* p, cpb1_pc_status_t* st) {
    memset(st, 0, sizeof *st);
    if (!p) { st->state = CPB1_PC_ENDED; return; }
    st->state = p->state; st->error = p->error; st->reason = p->reason;
    st->hs_version = p->hs;
    st->features = p->features; st->paired = p->paired; st->paired_dev = p->paired_dev;
    st->pair_offered = p->offered; st->pair_new = p->pair_new;
    if (p->code_ok && p->state != CPB1_PC_ENDED) memcpy(st->sas, p->sas, 7);
    strcpy(st->device_name, p->dev_name);
    strcpy(st->device_id, p->dev_id);
    st->code_ok = p->code_ok; st->dev_confirmed = p->dev_confirmed;
    st->code_tries_left = p->tries_left;
    st->link_id = p->link_id; st->mtu = p->mtu;
    st->rx_prog = p->rx_prog; st->rx_done = p->rx_done; st->rx_total = p->rx_total;
    if (p->txrec_cnt) {
        const txrec_t* r = &p->txrec[0];
        uint32_t y = r->total - 54;                           // = body - 49 (§7.2)
        uint32_t got = p->peer_consumed > r->start ? p->peer_consumed - r->start : 0;
        if (got > r->total) got = r->total;
        st->tx_prog = true; st->tx_total = y;
        st->tx_done = (uint32_t)((uint64_t)got * y / r->total);
    } else if (p->tx_last_y) {                                // finished: «Передано Y»
        st->tx_done = st->tx_total = p->tx_last_y;
    }
    st->bytes_tx = p->bytes_tx; st->bytes_rx = p->bytes_rx;
    st->frames_tx = p->frames_tx; st->frames_rx = p->frames_rx;
    st->outstanding = p->outstanding; st->inbox = p->in_cnt;
    st->waiting_credit = p->tx_len > 0 && p->sent >= p->peer_limit;
}

const char* cpb1_pc_error_text(cpb1_pc_error_t e) {
    switch (e) {
    case CPB1_PC_OK:             return "ok";
    case CPB1_PC_E_TRANSPORT:    return "transport error";
    case CPB1_PC_E_ABORT:        return "device aborted";
    case CPB1_PC_E_WRONG_DEVICE: return "another device answered";
    case CPB1_PC_E_REJECTED:     return "\"no match\" pressed on the device";
    case CPB1_PC_E_CRYPTO:       return "check failed";
    case CPB1_PC_E_TIMEOUT:      return "timeout";
    case CPB1_PC_E_CLOSED:       return "device closed the link";
    case CPB1_PC_E_CODE:         return "code typed wrong 3 times";
    case CPB1_PC_E_CANCELLED:    return "cancelled";
    case CPB1_PC_E_LOST:         return "Bluetooth connection lost";
    case CPB1_PC_E_VERSION:      return "unsupported version";
    case CPB1_PC_E_WRONG_CODE:   return "wrong code";
    case CPB1_PC_E_UNPAIRED:     return "the device does not know this PC any more";
    case CPB1_PC_E_PAIR_FAIL:    return "the device did not prove the pairing key";
    }
    return "?";
}
