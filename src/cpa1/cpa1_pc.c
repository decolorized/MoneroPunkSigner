// CPA1 PC endpoint (ColdPunk tools/docs/audio_link.md §7-§11, v6.0: the
// "R2-D2" call §6.7/§7.1, start at A0/C0 and one profile step per burst §8.1;
// handshake v2 with PAKE and the v1 probe, §10.4; v1 kept for firmware
// 0.3.38-0.3.39).
// A C port of tools/audio_link/cpa1_proto.py, role "pc" (TxStream, RxStream,
// Session, Endpoint), with the PC rules of cpa1_courier.py (HELLO_R checks,
// profile cap from HELLO_R, turn loop, answer search). The stream / ACK /
// adaptation parts mirror the device's transfer/cpa1_link.c on purpose, so
// both ends behave the same; only the direction rules differ (§10.6).
//
// SPDX-License-Identifier: MIT
#include "cpa1_pc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypto/aead_chacha.h"
#include "crypto/hash.h"
#include "crypto/memzero.h"
#include "crypto/pake.h"
#include "crypto/x25519.h"

#define REC_HELLO     1
#define REC_HELLO_R   2
#define REC_REVEAL    3           // v1; v2: CONFIRM (tag_pc)
#define REC_CONFIRM   3
#define HELLO2_MAX    (55 + CPA1_PC_NAME_MAX)
#define REC_ABORT     4
#define REC_SEALED    0x10
#define IN_CONFIRMED  1
#define IN_LINK       2
#define IN_CLOSE      3
#define SEALED_LINK_OVERHEAD (8 + 1 + 24 + 16)
#define P3_EVT_LOG    0x90
#define P3_HDR        24          // header 20 + CRC 4

#define TX_CAP   (2u * CPA1_REC_MAX + 64u * 1024u)   // outgoing stream bytes
#define RX_CAP   (CPA1_REC_MAX + 2u * CPA1_DATA_PAYLOAD)
#define NREC     16
#define OUTQ_MAX 16                                 // messages queued before CONFIRMED

static const float TH[CPA1_N_DATA_PROF] = {0, 0, 2, 4, 6.5f, 10, 12.5f, 14.5f, 18, 20};
#define MARGIN 2.0f
static const uint8_t CTRL_FOR_DATA[CPA1_N_DATA_PROF] = {0, 1, 1, 2, 2, 2, 2, 2, 2, 2};

static uint16_t d16(uint16_t a, uint16_t b) { return (uint16_t)(a - b); }

// §8.3 "Макс. громкость" 10..100 % -> dBFS. Same as cpa1_max_level_dbfs() of
// the device (transfer/cpa1_link.c), which the PC program does not link.
static float max_level_dbfs(unsigned pct) {
    if (pct < 10) pct = 10;
    if (pct > 100) pct = 100;
    float v = -5.9f + 20.0f * log10f((float)pct / 100.0f);
    return roundf(v * 10.0f) / 10.0f;
}

typedef struct { uint16_t idx; uint32_t off; uint8_t len; bool used; } txslot_t;
typedef struct { uint32_t a, b, shown, acked; } txrec_t;
typedef struct { uint16_t idx; uint8_t len; bool used; uint8_t data[CPA1_DATA_PAYLOAD]; } rxslot_t;
typedef struct { uint8_t* p; uint32_t n; } msg_t;

typedef enum { SS_WAIT_HELLO_R, SS_WAIT_CONFIRM, SS_CONFIRMED, SS_ABORTED, SS_CLOSED,
               SS_NEED_CODE,   // v2: waiting for the user's code, nothing on the air
               SS_ABORT9,      // v2: wrong tag_dev, ABORT(9) being delivered (§10.4)
               SS_CALLING      // v6.0: CALL frames, waiting for the ANSWER (§7.1)
} sstate_t;
// SS_CONFIRMED = the device's CONFIRMED is open (wire rules: ACK tags, plain
// records ignored). Protocol 3 may run only when the code is right too
// (v1: typed correctly; v2: tag_dev verified).
#define PC_READY(p) ((p)->ss == SS_CONFIRMED && (p)->code_ok)

struct cpa1_pc {
    cpa1_pc_port_t port;
    float    max_level;
    char     name[CPA1_PC_NAME_MAX + 1];
    // ---- tx stream (absolute offsets; tbuf[0] = offset tbase)
    uint8_t* tbuf;
    uint32_t tbase, tlen, tcut;
    txslot_t pend[CPA1_WINDOW];
    unsigned npend;
    uint16_t next_idx;
    txrec_t  recs[NREC];
    unsigned nrec;
    // ---- rx stream
    uint16_t ne;
    rxslot_t ooo[CPA1_WINDOW];
    uint8_t* obuf;
    uint32_t olen;
    // ---- link
    uint32_t link_id;
    uint16_t seq;
    uint8_t  data_prof, ctrl_prof, tx_mask_id;
    uint8_t  tx_masks[256][20];
    bool     tx_mask_ok[256];
    uint8_t  rx_masks[256][20];
    const uint8_t* rx_mask_ptr[256];
    float    level;
    bool     heard_any, sent_any, peer_tagged;
    unsigned miss, consec_to;
    uint16_t ack_seq;
    bool     have_meas;
    float    m_peak, m_snr_min, m_pilot;
    uint32_t m_clip;
    uint8_t  peer_rec;
    float    max_data_s;
    uint8_t  prop_id, next_mask_id;
    int8_t   vol_req;
    uint8_t  heard_bad;
    unsigned clean, hold;
    bool     vol_useless;
    int8_t   last_req;
    float    last_snr;
    uint8_t  hs_cap;
    bool     peer_busy, peer_more, retx, closing;
    uint8_t  end_out;     // 1: our ABORT/CLOSE is queued, 2: it is built (last burst)
    float    last_snr_da, last_sig;
    uint8_t  last_rx_prof, last_rx_ctrl;
    // ---- session
    sstate_t ss;
    uint8_t  abort_reason;
    uint8_t  hs;                      // handshake of the HELLO on the air: 1 (probe / v1), 2
    uint8_t  hs_dev;                  // device: 0 unknown, 1 (0.3.38-39), 2 (0.3.40+)
    bool     v2_only;                 // cpa1_pc_create_v2: no probe was sent
    uint8_t  sk[32], pk[32], nonce[16], cmt[32];   // v2: sk = y_pc, pk = Y_pc, nonce = nonce_pc
    uint8_t  hello[HELLO2_MAX];       // v2: HELLO body, for th
    uint8_t  hello_len;
    bool     code_wrong;              // v2: the last try was wrong
    uint8_t  cancel;                  // v2: reason + 1 of a cancel while CONFIRM is on the air
    unsigned cancel_turns;
    uint32_t confirm_at;              // v2: stream offset of the CONFIRM record
    unsigned abort9_tries;
    uint8_t  k_tx[32], k_rx[32], a_tx[32], a_rx[32];
    bool     keys;
    uint64_t ctr_tx, ctr_rx;
    char     sas[8];
    bool     code_ok, code_failed;    // v4.4: the code typed on the PC
    uint8_t  code_bad;                // wrong codes in a row
    uint8_t  dev_max;
    // ---- the "R2-D2" call (v6.0, §6.7, §7.1)
    unsigned call_try;                // CALL on the air, 0..R_TRIES-1
    bool     called;                  // at least one CALL was built
    bool     r_have;                  // the scan found the ANSWER
    cpa1_r_t r_ans;
    bool     answered, call_fallback;
    float    call_level, answer_snr, call_snr;
    float    turn_peak;
    // ---- protocol 3 queues
    msg_t    outq[OUTQ_MAX];          // waiting for CONFIRMED
    unsigned noutq;
    msg_t    inbox[CPA1_PC_INBOX_MAX];
    unsigned in_head, in_count;
    unsigned outstanding;
    // ---- loop (§7.2, §7.3, §8.4)
    bool     lost;
    cpa1_pc_lost_t lost_reason;
    unsigned lost_count, hs_extra;
    uint32_t prog_acked; uint16_t prog_ne; unsigned prog_ooo; bool prog_valid;
    bool     hint_quiet;
    uint32_t bursts_tx, bursts_rx, timeouts, blocks_rx, blocks_bad, acks_bad_tag, foreign;
    // ---- buffers
    uint8_t* bits_work;
    void*    rx_work;
    cpa1_rx_t rx;
    uint8_t  rx_data[CPA1_MAX_BLOCKS][CPA1_DATA_PAYLOAD];
    uint8_t  blocks[CPA1_MAX_BLOCKS][CPA1_DATA_CW];
};

static void* palloc(const cpa1_pc_t* p, size_t n) { return p->port.alloc ? p->port.alloc(n) : malloc(n); }
static void pfree(const cpa1_pc_t* p, void* q) { if (!q) return; if (p->port.free) p->port.free(q); else free(q); }
static bool prandom(const cpa1_pc_t* p, void* out, size_t n) {
    return p->port.random ? p->port.random(out, n) : cpa1_os_random(out, n);
}

static void put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i)); }
static uint64_t get64(const uint8_t* p) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v; }

// ------------------------------------------------------------------ messages
static void msg_free(cpa1_pc_t* p, msg_t* m) {
    if (m->p) { mw_memzero(m->p, m->n); pfree(p, m->p); }
    m->p = NULL; m->n = 0;
}

static void wipe_session(cpa1_pc_t* p) {
    mw_memzero(p->sk, sizeof p->sk); mw_memzero(p->k_tx, sizeof p->k_tx);
    mw_memzero(p->k_rx, sizeof p->k_rx); mw_memzero(p->a_tx, sizeof p->a_tx);
    mw_memzero(p->a_rx, sizeof p->a_rx); mw_memzero(p->nonce, sizeof p->nonce);
    mw_memzero(p->hello, sizeof p->hello);
    p->keys = false;
}

static void inbox_push(cpa1_pc_t* p, const uint8_t* m, size_t n) {
    if (p->in_count == CPA1_PC_INBOX_MAX) {                 // the program does not read: drop the oldest
        msg_free(p, &p->inbox[p->in_head]);
        p->in_head = (p->in_head + 1) % CPA1_PC_INBOX_MAX;
        p->in_count--;
    }
    uint8_t* c = (uint8_t*)palloc(p, n ? n : 1);
    if (!c) return;
    memcpy(c, m, n);
    msg_t* slot = &p->inbox[(p->in_head + p->in_count) % CPA1_PC_INBOX_MAX];
    slot->p = c; slot->n = (uint32_t)n;
    p->in_count++;
    // an answer (anything but a LOG event) settles one outstanding request
    if (n >= P3_HDR && m[9] != P3_EVT_LOG && p->outstanding) p->outstanding--;
}

// ------------------------------------------------------------------ tx stream
static uint32_t shown_size(uint8_t t, uint32_t n) {
    return (t == REC_SEALED && n > SEALED_LINK_OVERHEAD) ? n - SEALED_LINK_OVERHEAD : n;
}

static uint32_t tx_low_needed(const cpa1_pc_t* p) {
    uint32_t low = p->tcut;
    for (unsigned i = 0; i < CPA1_WINDOW; ++i)
        if (p->pend[i].used && p->pend[i].off < low) low = p->pend[i].off;
    for (unsigned i = 0; i < p->nrec; ++i)
        if (p->recs[i].acked < p->recs[i].b - p->recs[i].a && p->recs[i].a < low) low = p->recs[i].a;
    return low;
}

static uint8_t* tx_reserve(cpa1_pc_t* p, size_t n) {
    if ((size_t)(p->tlen - p->tbase) + n > TX_CAP) {
        uint32_t low = tx_low_needed(p);
        uint32_t drop = low - p->tbase;
        if (drop) {
            memmove(p->tbuf, p->tbuf + drop, p->tlen - low);
            mw_memzero(p->tbuf + (p->tlen - low), drop);
            p->tbase = low;
        }
        if ((size_t)(p->tlen - p->tbase) + n > TX_CAP) return NULL;
    }
    return p->tbuf + (p->tlen - p->tbase);
}

static void tx_commit(cpa1_pc_t* p, size_t n) {
    const uint8_t* q = p->tbuf + (p->tlen - p->tbase);
    uint32_t t = q[0], len = get32(q + 1);
    if (p->nrec == NREC) {                              // forget the oldest finished record
        unsigned k = 0;
        for (; k < NREC; ++k) if (p->recs[k].acked >= p->recs[k].b - p->recs[k].a) break;
        if (k == NREC) k = 0;
        memmove(&p->recs[k], &p->recs[k + 1], (NREC - 1 - k) * sizeof(txrec_t));
        p->nrec--;
    }
    txrec_t* r = &p->recs[p->nrec++];
    r->a = p->tlen; r->b = p->tlen + (uint32_t)n; r->shown = shown_size((uint8_t)t, len); r->acked = 0;
    p->tlen += (uint32_t)n;
}

static bool tx_record(cpa1_pc_t* p, uint8_t type, const uint8_t* body, size_t n) {
    uint8_t* q = tx_reserve(p, n + 5);
    if (!q) return false;
    q[0] = type; put32(q + 1, (uint32_t)n);
    if (n) memcpy(q + 5, body, n);
    tx_commit(p, n + 5);
    return true;
}

static bool tx_has_data(const cpa1_pc_t* p) { return p->npend || p->tcut < p->tlen; }

static uint32_t tx_acked_total(const cpa1_pc_t* p) {
    // bytes confirmed so far = cut bytes minus pending ones (monotonic)
    uint32_t pend = 0;
    for (unsigned i = 0; i < CPA1_WINDOW; ++i) if (p->pend[i].used) pend += p->pend[i].len;
    return p->tcut - pend;
}

static void tx_acked(cpa1_pc_t* p, txslot_t* s) {
    uint32_t a = s->off, b = s->off + s->len;
    for (unsigned i = 0; i < p->nrec; ++i) {
        uint32_t lo = a > p->recs[i].a ? a : p->recs[i].a;
        uint32_t hi = b < p->recs[i].b ? b : p->recs[i].b;
        if (hi > lo) p->recs[i].acked += hi - lo;
    }
    s->used = false;
    p->npend--;
}

static void tx_on_ack(cpa1_pc_t* p, uint16_t ne, uint64_t bm) {
    for (unsigned i = 0; i < CPA1_WINDOW; ++i) {
        txslot_t* s = &p->pend[i];
        if (!s->used) continue;
        uint16_t dd = d16(ne, s->idx);
        if (dd >= 1 && dd <= 32767) { tx_acked(p, s); continue; }
        int e = (int)d16(s->idx, ne) - 1;
        if (e >= 0 && e < 64 && ((bm >> e) & 1u)) tx_acked(p, s);
    }
}

static unsigned tx_blocks(cpa1_pc_t* p, unsigned maxn, uint16_t* idx, uint32_t* off, uint8_t* len) {
    unsigned n = 0;
    uint16_t base = p->next_idx;
    if (p->npend) {
        uint16_t ref = (uint16_t)(p->next_idx - 32768);
        bool first = true;
        for (unsigned i = 0; i < CPA1_WINDOW; ++i)
            if (p->pend[i].used && (first || d16(p->pend[i].idx, ref) < d16(base, ref))) { base = p->pend[i].idx; first = false; }
    }
    for (uint16_t k = 0; k < CPA1_WINDOW && n < maxn; ++k) {
        uint16_t want = (uint16_t)(base + k);
        for (unsigned i = 0; i < CPA1_WINDOW; ++i)
            if (p->pend[i].used && p->pend[i].idx == want) {
                idx[n] = want; off[n] = p->pend[i].off; len[n] = p->pend[i].len; n++;
                break;
            }
    }
    while (n < maxn && p->tcut < p->tlen && d16(p->next_idx, base) < CPA1_WINDOW) {
        unsigned slot = 0;
        while (slot < CPA1_WINDOW && p->pend[slot].used) slot++;
        if (slot == CPA1_WINDOW) break;
        uint32_t l = p->tlen - p->tcut;
        if (l > CPA1_DATA_PAYLOAD) l = CPA1_DATA_PAYLOAD;
        txslot_t* s = &p->pend[slot];
        s->idx = p->next_idx; s->off = p->tcut; s->len = (uint8_t)l; s->used = true;
        p->npend++;
        idx[n] = s->idx; off[n] = s->off; len[n] = s->len; n++;
        p->tcut += l;
        p->next_idx++;
    }
    return n;
}

static bool tx_progress(const cpa1_pc_t* p, uint32_t* done, uint32_t* total) {
    for (unsigned i = 0; i < p->nrec; ++i) {
        const txrec_t* r = &p->recs[i];
        uint32_t L = r->b - r->a;
        if (r->acked < L) {
            if (r->shown < CPA1_PROGRESS_MIN) return false;
            *done = (uint32_t)((uint64_t)r->acked * r->shown / L);
            *total = r->shown;
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------ rx stream
static void rx_put(cpa1_pc_t* p, uint16_t idx, const uint8_t* data, uint8_t len) {
    uint16_t dd = d16(idx, p->ne);
    if (dd >= CPA1_WINDOW) return;
    for (unsigned i = 0; i < CPA1_WINDOW; ++i) if (p->ooo[i].used && p->ooo[i].idx == idx) return;
    unsigned slot = 0;
    while (slot < CPA1_WINDOW && p->ooo[slot].used) slot++;
    if (slot == CPA1_WINDOW) return;
    p->ooo[slot].used = true; p->ooo[slot].idx = idx; p->ooo[slot].len = len;
    memcpy(p->ooo[slot].data, data, len);
    for (;;) {
        unsigned k = 0;
        for (; k < CPA1_WINDOW; ++k) if (p->ooo[k].used && p->ooo[k].idx == p->ne) break;
        if (k == CPA1_WINDOW) break;
        if (p->olen + p->ooo[k].len <= RX_CAP) {
            memcpy(p->obuf + p->olen, p->ooo[k].data, p->ooo[k].len);
            p->olen += p->ooo[k].len;
        } else {
            p->olen = RX_CAP + 1;                     // overflow: the record check aborts
        }
        mw_memzero(&p->ooo[k], sizeof p->ooo[k]);
        p->ne++;
    }
}

static uint64_t rx_bitmap(const cpa1_pc_t* p) {
    uint64_t bm = 0;
    for (unsigned i = 0; i < CPA1_WINDOW; ++i) {
        if (!p->ooo[i].used) continue;
        int e = (int)d16(p->ooo[i].idx, p->ne) - 1;
        if (e >= 0 && e < 64) bm |= (uint64_t)1 << e;
    }
    return bm;
}

static unsigned rx_nooo(const cpa1_pc_t* p) {
    unsigned n = 0;
    for (unsigned i = 0; i < CPA1_WINDOW; ++i) n += p->ooo[i].used;
    return n;
}

static bool rx_progress(const cpa1_pc_t* p, uint32_t* done, uint32_t* total) {
    if (p->olen < 5 || p->olen > RX_CAP) return false;
    uint32_t n = get32(p->obuf + 1);
    uint32_t shown = shown_size(p->obuf[0], n);
    if (shown < CPA1_PROGRESS_MIN || n == 0) return false;
    uint32_t got = p->olen - 5;
    for (unsigned i = 0; i < CPA1_WINDOW; ++i) if (p->ooo[i].used) got += p->ooo[i].len;
    if (got > n) got = n;
    uint32_t x = (uint32_t)((uint64_t)got * shown / n);
    if (x >= shown) x = shown - 1;                    // §9.1: Y only once the AEAD tag is checked
    *done = x;
    *total = shown;
    return true;
}

// ------------------------------------------------------------------ session
static void abort_session(cpa1_pc_t* p, uint8_t reason) {
    uint8_t b = reason;
    tx_record(p, REC_ABORT, &b, 1);
    p->ss = SS_ABORTED;
    p->abort_reason = reason;
    wipe_session(p);
}

static void close_session(cpa1_pc_t* p, uint8_t reason) {
    p->ss = SS_CLOSED;
    p->abort_reason = reason;
    wipe_session(p);
}

static bool seal(cpa1_pc_t* p, uint8_t kind, const uint8_t* body, size_t n) {
    if (p->ctr_tx >= ((uint64_t)1 << 32)) { close_session(p, 6); return false; }   // §10.5: ends at 2^32
    size_t inner = 1 + n;
    uint8_t* q = tx_reserve(p, 5 + 8 + inner + MW_AEAD_TAG_LEN);
    if (!q) return false;
    uint64_t ctr = p->ctr_tx++;
    uint32_t blen = (uint32_t)(8 + inner + MW_AEAD_TAG_LEN);
    q[0] = REC_SEALED; put32(q + 1, blen);
    put64(q + 5, ctr);
    q[13] = kind;
    if (n) memcpy(q + 14, body, n);
    uint8_t nonce[12] = {0}, aad[17];
    put64(nonce + 4, ctr);
    memcpy(aad, "CPA1", 4); put32(aad + 4, p->link_id); aad[8] = REC_SEALED; put64(aad + 9, ctr);
    mw_aead_chacha_seal(p->k_tx, nonce, aad, sizeof aad, q + 13, inner, q + 13);
    tx_commit(p, 5 + blen);
    return true;
}

static void commit_hash(const uint8_t pk[32], const uint8_t nonce[16], uint8_t out[32]) {
    mw_sha256_ctx h;
    mw_sha256_init(&h);
    mw_sha256_update(&h, (const uint8_t*)"cpa1 commit", 11);
    mw_sha256_update(&h, pk, 32);
    mw_sha256_update(&h, nonce, 16);
    mw_sha256_final(&h, out);
}

static void hkdf_expand_str(uint8_t* out, size_t n, const uint8_t prk[32], const char* info) {
    mw_hkdf_expand(out, n, prk, (const uint8_t*)info, strlen(info));
}

static bool derive(cpa1_pc_t* p, const uint8_t pk_dev[32], const uint8_t n_dev[16]) {
    uint8_t sh[32], th[32], prk[32];
    mw_x25519(sh, p->sk, pk_dev);
    if (mw_ct_is_zero(sh, 32)) { mw_memzero(sh, sizeof sh); return false; }
    mw_sha256_ctx c;
    mw_sha256_init(&c);
    mw_sha256_update(&c, (const uint8_t*)"ColdPunk-audio-v1", 17);
    uint8_t lid[4]; put32(lid, p->link_id);
    mw_sha256_update(&c, lid, 4);
    mw_sha256_update(&c, p->cmt, 32);
    mw_sha256_update(&c, pk_dev, 32);
    mw_sha256_update(&c, n_dev, 16);
    mw_sha256_update(&c, p->pk, 32);
    mw_sha256_update(&c, p->nonce, 16);
    mw_sha256_final(&c, th);
    mw_hkdf_extract(prk, th, 32, sh, 32);
    hkdf_expand_str(p->k_tx, 32, prk, "cpa1 key pc->dev");
    hkdf_expand_str(p->k_rx, 32, prk, "cpa1 key dev->pc");
    hkdf_expand_str(p->a_tx, 32, prk, "cpa1 ack pc->dev");
    hkdf_expand_str(p->a_rx, 32, prk, "cpa1 ack dev->pc");
    uint8_t s4[4];
    hkdf_expand_str(s4, 4, prk, "cpa1 sas");
    uint32_t v = ((uint32_t)s4[0] << 24) | ((uint32_t)s4[1] << 16) | ((uint32_t)s4[2] << 8) | s4[3];
    snprintf(p->sas, sizeof p->sas, "%06u", (unsigned)(v % 1000000u));
    p->keys = true;
    mw_memzero(sh, sizeof sh); mw_memzero(prk, sizeof prk); mw_memzero(th, sizeof th); mw_memzero(s4, sizeof s4);
    return true;
}

// v2 (§10.3): keys from the PAKE and both handshake bodies. hr = HELLO_R body
// (68 bytes). Returns 1 = tag_dev right, 0 = wrong code, -1 = zero share (ABORT 6).
// tag_pc goes to `tag_pc` only when tag_dev is right.
static int derive2(cpa1_pc_t* p, const uint8_t* hr, uint8_t tag_pc[16]) {
    uint8_t isk[32], th[32], prk[32], tag[16], lid[4];
    const uint8_t* sid = p->hello + 2;                 // link_id | nonce_pc
    if (!mw_pake_isk(isk, p->sk, hr + 2, p->pk, hr + 2, sid, 20)) { mw_memzero(isk, sizeof isk); return -1; }
    mw_sha256_ctx c;
    mw_sha256_init(&c);
    mw_sha256_update(&c, (const uint8_t*)"ColdPunk-audio-v2", 17);
    put32(lid, p->link_id);
    mw_sha256_update(&c, lid, 4);
    mw_sha256_update(&c, p->hello, p->hello_len);
    mw_sha256_update(&c, hr, 52);                     // HELLO_R without tag_dev
    mw_sha256_final(&c, th);
    mw_hkdf_extract(prk, th, 32, isk, 32);
    hkdf_expand_str(tag, 16, prk, "cpa2 confirm dev");
    int ok = mw_ct_equal(tag, hr + 52, 16) ? 1 : 0;
    if (ok) {
        hkdf_expand_str(p->k_tx, 32, prk, "cpa2 key pc->dev");
        hkdf_expand_str(p->k_rx, 32, prk, "cpa2 key dev->pc");
        hkdf_expand_str(p->a_tx, 32, prk, "cpa2 ack pc->dev");
        hkdf_expand_str(p->a_rx, 32, prk, "cpa2 ack dev->pc");
        hkdf_expand_str(tag_pc, 16, prk, "cpa2 confirm pc");
        p->keys = true;
    }
    mw_memzero(isk, sizeof isk); mw_memzero(prk, sizeof prk); mw_memzero(th, sizeof th);
    mw_memzero(tag, sizeof tag); mw_memzero(&c, sizeof c);
    return ok;
}

// v2: the try ended without a session (wrong code, ABORT(9) delivered or
// given up). Ask again, or stop after N_FAIL (§10.4).
// The code is asked only now: the device shows its new code once it has the ABORT.
static void to_need_code(cpa1_pc_t* p) {
    wipe_session(p);
    if (p->code_bad >= CPA1_PC_CODE_TRIES) {
        p->code_failed = true;
        p->ss = SS_ABORTED;
        p->abort_reason = CPA1_E_CODE;
        return;
    }
    p->ss = SS_NEED_CODE;
}

// Opens a SEALED body in place. Returns the inner length, or -1 (session closed).
static long open_sealed(cpa1_pc_t* p, uint8_t* b, uint32_t n, uint8_t** inner) {
    if (n < 8 + MW_AEAD_TAG_LEN + 1) { close_session(p, 6); return -1; }
    uint64_t ctr = get64(b);
    if (ctr != p->ctr_rx) { close_session(p, 6); return -1; }
    uint8_t nonce[12] = {0}, aad[17];
    memcpy(nonce + 4, b, 8);
    memcpy(aad, "CPA1", 4); put32(aad + 4, p->link_id); aad[8] = REC_SEALED; memcpy(aad + 9, b, 8);
    if (mw_aead_chacha_open(p->k_rx, nonce, aad, sizeof aad, b + 8, n - 8, b + 8) != 0) {
        close_session(p, 6);
        return -1;
    }
    p->ctr_rx++;
    *inner = b + 8;
    return (long)(n - 8 - MW_AEAD_TAG_LEN);
}

static void flush_outq(cpa1_pc_t* p) {
    unsigned k = 0;
    for (; k < p->noutq; ++k) {
        if (!seal(p, IN_LINK, p->outq[k].p, p->outq[k].n)) break;
        msg_free(p, &p->outq[k]);
    }
    if (k) {
        memmove(p->outq, p->outq + k, (p->noutq - k) * sizeof(msg_t));
        p->noutq -= k;
        memset(p->outq + p->noutq, 0, k * sizeof(msg_t));
    }
}

static void session_feed(cpa1_pc_t* p, uint8_t t, uint8_t* b, uint32_t n) {
    if (p->ss == SS_ABORTED || p->ss == SS_CLOSED || p->ss == SS_NEED_CODE || p->ss == SS_ABORT9) return;
    if (p->ss == SS_CONFIRMED && t != REC_SEALED) return;          // §10.4: plaintext ignored
    if (t == REC_ABORT) {
        uint8_t why = n ? b[0] : 0;
        if (p->hs == 1 && p->ss == SS_WAIT_HELLO_R && why == 3 && !p->hs_dev) {
            // §10.4: firmware 0.3.40 refuses the v1 probe. No try spent: ask the code.
            p->hs_dev = 2;
            wipe_session(p);
            p->ss = SS_NEED_CODE;
            return;
        }
        if (p->hs == 2 && p->ss == SS_WAIT_CONFIRM && why == CPA1_E_CODE) {
            // the device did not accept tag_pc: it changed its code (§10.2)
            p->code_bad++;
            p->code_wrong = true;
            to_need_code(p);
            return;
        }
        p->ss = SS_ABORTED; p->abort_reason = why; wipe_session(p);
        return;
    }
    if (t == REC_HELLO_R && p->ss == SS_WAIT_HELLO_R && p->hs == 2) {
        if (n != 68) { abort_session(p, 7); return; }
        if (b[0] != 2 || b[51] != 3) { abort_session(p, 3); return; }
        p->dev_max = b[50] > CPA1_MAX_PROFILE ? CPA1_MAX_PROFILE : b[50];
        uint8_t tag_pc[16];
        int r = derive2(p, b, tag_pc);
        if (r < 0) { abort_session(p, 6); return; }
        if (r == 0) {
            // §10.4: wrong code. ABORT(9), and NO CONFIRM (it would test the guess for a
            // man in the middle). Delivered by repeating the burst until acknowledged.
            uint8_t why = CPA1_E_CODE;
            tx_record(p, REC_ABORT, &why, 1);
            wipe_session(p);
            p->code_bad++;
            p->code_wrong = true;
            p->ss = SS_ABORT9;
            p->abort9_tries = 0;
            return;
        }
        mw_memzero(p->sk, sizeof p->sk);              // y_pc: not needed any more
        p->confirm_at = p->tlen;
        tx_record(p, REC_CONFIRM, tag_pc, sizeof tag_pc);
        mw_memzero(tag_pc, sizeof tag_pc);
        p->code_ok = true;
        p->code_wrong = false;
        p->ss = SS_WAIT_CONFIRM;
        if (p->data_prof > p->dev_max) p->data_prof = p->dev_max;
        return;
    }
    if (t == REC_HELLO_R && p->ss == SS_WAIT_HELLO_R) {
        if (n < 52) { abort_session(p, 7); return; }
        if (b[0] != 1 || b[51] != 3) { abort_session(p, 3); return; }   // CPA1 v1, protocol 3
        p->hs_dev = 1;                                  // firmware 0.3.38-0.3.39 (§10.7)
        p->dev_max = b[50] > CPA1_MAX_PROFILE ? CPA1_MAX_PROFILE : b[50];
        uint8_t rv[48];
        memcpy(rv, p->pk, 32); memcpy(rv + 32, p->nonce, 16);
        tx_record(p, REC_REVEAL, rv, sizeof rv);
        if (!derive(p, b + 2, b + 34)) { abort_session(p, 6); return; }
        p->ss = SS_WAIT_CONFIRM;
        if (p->data_prof > p->dev_max) p->data_prof = p->dev_max;
        return;
    }
    if (t == REC_SEALED && p->ss == SS_WAIT_CONFIRM) {
        uint8_t* in;
        long il = open_sealed(p, b, n, &in);
        if (il < 0) return;
        if (il < 1 || in[0] != IN_CONFIRMED) { close_session(p, 7); return; }
        mw_memzero(in, (size_t)il);
        p->ss = SS_CONFIRMED;
        if (p->hs == 2) p->code_bad = 0;
        if (p->cancel) {                                // cancelled while CONFIRM was out
            uint8_t why = (uint8_t)(p->cancel - 1);
            p->cancel = 0;
            cpa1_pc_close(p, why);
            return;
        }
        mw_memzero(p->sk, sizeof p->sk);                // the ephemeral secret is no longer needed
        if (p->code_ok) flush_outq(p);                  // v4.4: else held until the code is typed
        return;
    }
    if (t == REC_SEALED && p->ss == SS_CONFIRMED) {
        uint8_t* in;
        long il = open_sealed(p, b, n, &in);
        if (il < 0) return;
        if (il >= 1 && in[0] == IN_LINK) inbox_push(p, in + 1, (size_t)il - 1);
        else if (il >= 1 && in[0] == IN_CLOSE) close_session(p, il > 1 ? in[1] : 0);
        mw_memzero(in, (size_t)il);
        return;
    }
    abort_session(p, 7);
}

static void parse_records(cpa1_pc_t* p) {
    uint32_t pos = 0;
    if (p->olen > RX_CAP) { abort_session(p, 7); p->olen = 0; return; }
    while (p->olen - pos >= 5) {
        uint8_t t = p->obuf[pos];
        uint32_t n = get32(p->obuf + pos + 1);
        if (n > CPA1_REC_MAX) { abort_session(p, 7); p->olen = 0; return; }   // §9
        if (p->olen - pos < 5 + n) break;
        session_feed(p, t, p->obuf + pos + 5, n);
        pos += 5 + n;
    }
    if (pos) {
        mw_memzero(p->obuf, pos);
        memmove(p->obuf, p->obuf + pos, p->olen - pos);
        p->olen -= pos;
        mw_memzero(p->obuf + p->olen, pos);
    }
}

// ------------------------------------------------------------------ adaptation
static void ack_tag(const uint8_t key[32], const uint8_t* hdr, const uint8_t* ack44, uint8_t out[8]) {
    uint8_t m[14 + 44], mac[32];
    memcpy(m, hdr, 14); memcpy(m + 14, ack44, 44);
    mw_hmac_sha256(key, 32, m, sizeof m, mac);
    memcpy(out, mac, 8);
    mw_memzero(mac, sizeof mac);
}

static int fcmpf(const void* a, const void* b) {
    float x = *(const float*)a, y = *(const float*)b;
    return x < y ? -1 : x > y;
}

// My recommendation for the device (§8.1-§8.3), from its burst.
static void recommend(cpa1_pc_t* p, const cpa1_rx_t* r) {
    float snr = r->snr_da;
    int best = 0;
    for (int k = 0; k <= CPA1_MAX_PROFILE; ++k) if (snr >= TH[k] + MARGIN) best = k;
    int cur = r->data_prof, nb = r->nblk, bad = (int)r->blocks_bad;
    int rec;
    if (p->hold) p->hold--;
    // v6.0 (§8.1, owner 2026-12-15): smooth, one profile step per burst up or down
    if (nb && bad * 10 >= nb) {
        rec = cur > 0 ? cur - 1 : 0;
        p->clean = 0; p->hold = 10;
    } else {
        if (nb) p->clean++;
        rec = cur;
        if (best > cur && p->clean >= 1) { rec = cur + 1; p->clean = 0; }
        else if (best <= cur && p->clean >= 3 && p->hold == 0 && cur < CPA1_MAX_PROFILE && snr >= TH[cur + 1] - 2.0f) {
            rec = cur + 1; p->clean = 0;
        }
        if (best < cur - 1) rec = cur - 1;           // the measure collapsed: one step down
    }
    p->peer_rec = (uint8_t)(rec > CPA1_MAX_PROFILE ? CPA1_MAX_PROFILE : rec);
    // mask: data carriers far below the median (training estimate and header EVM)
    float s[CPA1_NDATA], tmp[CPA1_NDATA];
    uint16_t bins[CPA1_NDATA];
    cpa1_mask_bins(NULL, bins);
    for (unsigned q = 0; q < CPA1_NDATA; ++q) {
        float a = r->snr_db[bins[q] - CPA1_BIN_LO], b = r->snr_da_carrier[q] + 3.0f;
        s[q] = a < b ? a : b;
    }
    memcpy(tmp, s, sizeof s);
    qsort(tmp, CPA1_NDATA, sizeof(float), fcmpf);
    float med = 0.5f * (tmp[CPA1_NDATA / 2 - 1] + tmp[CPA1_NDATA / 2]);
    unsigned nbad = 0;
    for (unsigned q = 0; q < CPA1_NDATA; ++q) if (s[q] < med - 10.0f) nbad++;
    if (nbad >= 2 && CPA1_NDATA - nbad >= 35) {
        uint8_t m[20] = {0};
        for (unsigned q = 0; q < CPA1_NDATA; ++q)
            if (!(s[q] < med - 10.0f)) {
                unsigned k = bins[q] - CPA1_BIN_LO;
                m[k / 8] |= (uint8_t)(1u << (k % 8));
            }
        bool same = p->prop_id && p->rx_mask_ptr[p->prop_id] && !memcmp(p->rx_masks[p->prop_id], m, 20);
        if (!same) {
            uint8_t mid = p->next_mask_id;
            p->next_mask_id = (uint8_t)(p->next_mask_id % 255 + 1);
            memcpy(p->rx_masks[mid], m, 20);
            p->rx_mask_ptr[mid] = p->rx_masks[mid];
            p->prop_id = mid;
        }
    }
    // volume (§8.3): from the device's signal level (training RMS), not from peaks
    float sig = r->sig_dbfs;
    size_t span = r->end > r->start ? r->end - r->start : 1;
    float clip_frac = (float)r->clip / (float)span;
    int8_t v;
    int bcap = cur > CPA1_MAX_PROFILE ? CPA1_MAX_PROFILE : cur;
    if (clip_frac > 5e-4f && sig > -16.0f) v = -6;
    else if (sig > -12.0f) v = -3;
    else if (snr > TH[bcap] + 10.0f && cur >= CPA1_MAX_PROFILE) v = -3;
    else if (best < CPA1_MAX_PROFILE && sig < -24.0f) v = 3;
    else if (best < CPA1_MAX_PROFILE && sig < -15.0f && snr < TH[best + 1] + MARGIN && !p->vol_useless) v = 3;
    else v = 0;
    p->vol_req = v;
    if (p->last_req > 0 && snr - p->last_snr < 1.5f) p->vol_useless = true;
    if (nb && bad * 4 >= nb) p->vol_useless = false;
    p->last_req = v; p->last_snr = snr;
}

static void ack_bytes(cpa1_pc_t* p, const uint8_t* hdr, uint8_t ack[CPA1_ACK_LEN]) {
    memset(ack, 0, CPA1_ACK_LEN);
    ack[0] = (uint8_t)p->ack_seq; ack[1] = (uint8_t)(p->ack_seq >> 8);
    ack[2] = (uint8_t)p->ne; ack[3] = (uint8_t)(p->ne >> 8);
    put64(ack + 4, rx_bitmap(p));
    float pk = p->have_meas ? p->m_peak : -128.0f;
    if (pk > 0) pk = 0;
    if (pk < -128) pk = -128;
    ack[12] = (uint8_t)(int8_t)(int)pk;
    ack[13] = (uint8_t)(p->have_meas ? (p->m_clip > 255 ? 255 : p->m_clip) : 0);
    float a = p->have_meas ? 2.0f * p->m_snr_min : 0, b = p->have_meas ? 2.0f * p->m_pilot : 0;
    ack[14] = (uint8_t)(a < 0 ? 0 : a > 255 ? 255 : (int)a);
    ack[15] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : (int)b);
    ack[16] = p->peer_rec;
    ack[17] = (uint8_t)(int)(p->max_data_s * 10.0f);
    ack[18] = p->prop_id;
    if (p->prop_id && p->rx_mask_ptr[p->prop_id]) memcpy(ack + 19, p->rx_masks[p->prop_id], 20);
    else memset(ack + 19, 0xFF, 20);
    ack[39] = (uint8_t)p->vol_req;
    ack[40] = p->heard_bad;
    ack[41] = (uint8_t)(int8_t)-60;
    // §10.6: the PC tags every burst built after it opened CONFIRMED
    if (p->ss == SS_CONFIRMED || (p->closing && p->keys)) ack_tag(p->a_tx, hdr, ack, ack + 44);
}

static void rung_down(cpa1_pc_t* p) {
    int cap = p->hs_cap < p->data_prof ? p->hs_cap : p->data_prof;
    p->hs_cap = (uint8_t)(cap > 0 ? cap - 1 : 0);
    if (p->data_prof > p->hs_cap) p->data_prof = p->hs_cap;
    if (p->ctrl_prof > CTRL_FOR_DATA[p->hs_cap]) p->ctrl_prof = CTRL_FOR_DATA[p->hs_cap];
}

// §10.6, PC side. 1 = tagged (verified), 0 = plain, -1 = drop.
static int ack_auth(const cpa1_pc_t* p, const uint8_t* ack, const uint8_t* hdr) {
    static const uint8_t zero[8] = {0};
    if (!memcmp(ack + 44, zero, 8)) return p->ss == SS_CONFIRMED ? -1 : 0;
    if (!p->keys) return -1;                           // nobody could tag yet: forged
    uint8_t t[8];
    ack_tag(p->a_rx, hdr, ack, t);
    return mw_ct_equal(t, ack + 44, 8) ? 1 : -1;
}

static float vmax_of(const cpa1_pc_t* p, bool unlimited) {
    return unlimited ? p->max_level : (p->max_level < CPA1_V_MAX_PRE ? p->max_level : CPA1_V_MAX_PRE);
}

static bool on_ack(cpa1_pc_t* p, const uint8_t* ack, const uint8_t* hdr) {
    int auth = ack_auth(p, ack, hdr);
    if (auth < 0) { p->acks_bad_tag++; return false; }  // window, profile, volume, mask unchanged
    bool tagged = auth == 1;
    if (tagged) p->peer_tagged = true;
    uint16_t ack_seq = (uint16_t)(ack[0] | (ack[1] << 8));
    uint16_t ne = (uint16_t)(ack[2] | (ack[3] << 8));
    uint64_t bm = get64(ack + 4);
    uint8_t rec = ack[16], mx = ack[17], mid = ack[18];
    int8_t vol = (int8_t)ack[39];
    uint8_t heard_bad = ack[40];
    tx_on_ack(p, ne, bm);
    // my last burst not confirmed -> the device did not hear me: louder (§8.3)
    if (p->sent_any && ack_seq != (uint16_t)(p->seq - 1)) p->miss++;
    else p->miss = 0;
    uint8_t lim = tagged ? CPA1_MAX_PROFILE : 3;          // §10.6 limits before the session
    // §8.1 v6.0: one profile step per ACK towards the recommendation
    const int cur = p->data_prof;
    int dp = rec;
    if (dp > cur + 1) dp = cur + 1;
    if (dp < cur - 1) dp = cur - 1;
    if (dp > lim) dp = lim;
    if (dp > CPA1_MAX_PROFILE) dp = CPA1_MAX_PROFILE;
    if (heard_bad && dp > cur) dp = cur;                   // never faster while the device cannot decode
    p->data_prof = (uint8_t)(dp < 0 ? 0 : dp);
    float vmax = vmax_of(p, tagged);
    if (heard_bad && !tagged) {
        // handshake (§8.4): louder up to the limit first, then one rung of A2/C1 -> A1/C1 -> A0/C0
        if (p->level < vmax) { if (!p->miss) p->miss = 1; }
        else rung_down(p);
    } else if (heard_bad) {
        p->data_prof = cur > 0 ? (uint8_t)(cur - 1) : 0;
        if (p->ctrl_prof) p->ctrl_prof--;
    } else if (p->ctrl_prof < 2 && rec >= 3) {
        p->ctrl_prof++;                                     // §6.3: one step up per accepted ACK
    }
    if (!tagged && p->hs_cap < CPA1_MAX_PROFILE) {          // the ladder holds until the code is confirmed
        if (p->data_prof > p->hs_cap) p->data_prof = p->hs_cap;
        if (p->ctrl_prof > CTRL_FOR_DATA[p->hs_cap]) p->ctrl_prof = CTRL_FOR_DATA[p->hs_cap];
    }
    if (p->data_prof > p->dev_max) p->data_prof = p->dev_max;   // HELLO_R field 50
    if (mid && !p->tx_mask_ok[mid]) { memcpy(p->tx_masks[mid], ack + 19, 20); p->tx_mask_ok[mid] = true; }
    p->tx_mask_id = mid && p->tx_mask_ok[mid] ? mid : 0;
    float nl = p->level + (p->miss ? CPA1_V_STEP : (float)vol);
    if (nl > vmax) nl = vmax;
    if (nl < -40.0f) nl = -40.0f;
    p->level = nl;
    float ms = mx / 10.0f;
    p->max_data_s = ms < 1.0f ? 1.0f : ms > 8.0f ? 8.0f : ms;
    return true;
}

// No answer within T_REPLY (§7.3, §8.4).
static void on_timeout(cpa1_pc_t* p) {
    p->consec_to++;
    p->timeouts++;
    bool confirmed = p->ss == SS_CONFIRMED;
    float vmax = vmax_of(p, confirmed);
    bool at_max = p->level >= vmax;
    p->level = p->level + CPA1_V_STEP < vmax ? p->level + CPA1_V_STEP : vmax;
    if (!confirmed) {
        if (at_max) rung_down(p);
    } else if (p->consec_to >= CPA1_PC_N_RETRY_DOWN) {
        if (p->data_prof) p->data_prof--;                   // v6.0: one step
        if (p->ctrl_prof) p->ctrl_prof--;
        p->consec_to = 0;
    }
}

static bool on_burst(cpa1_pc_t* p, const cpa1_rx_t* r) {
    if (!r->ok) {
        if (r->hdr_fail) p->heard_bad = 1;
        return false;
    }
    if (!(r->flags & CPA1_F_DEV)) return false;            // own echo / another PC
    if (r->link_id != p->link_id) { p->foreign++; return false; }
    p->bursts_rx++;
    p->heard_any = true;
    p->blocks_rx += r->nblocks_ok; p->blocks_bad += r->blocks_bad;
    p->ack_seq = r->seq;
    p->have_meas = true;
    p->m_peak = r->peak_dbfs; p->m_clip = r->clip; p->m_snr_min = r->snr_min; p->m_pilot = r->snr_da;
    p->last_snr_da = r->snr_da; p->last_sig = r->sig_dbfs;
    p->last_rx_prof = r->data_prof; p->last_rx_ctrl = r->ctrl_prof;
    recommend(p, r);
    if (r->ctrl_ok) on_ack(p, r->ack, r->header);
    else {                                                // header ok, ACK lost: tell the device
        p->heard_bad = 1;
        if (p->ss == SS_CONFIRMED) {
            if (p->ctrl_prof) p->ctrl_prof--;
            if (p->data_prof) p->data_prof--;               // v6.0: one step
        }
    }
    for (unsigned i = 0; i < r->nblocks_ok; ++i) rx_put(p, r->blk_idx[i], r->blk_data[i], r->blk_len[i]);
    p->peer_busy = (r->flags & CPA1_F_BUSY) != 0;
    p->peer_more = (r->flags & CPA1_F_MORE) != 0;
    parse_records(p);
    return true;
}

// ------------------------------------------------------------------ public
static void link_init(cpa1_pc_t* p, uint32_t link_id) {
    p->link_id = link_id;
    p->data_prof = CPA1_START_DATA; p->ctrl_prof = CPA1_START_CTRL;   // v6.0: A0/C0
    p->level = CPA1_V_START;
    p->ack_seq = 0xFFFF;
    p->peer_rec = CPA1_START_DATA; p->max_data_s = 8.0f;
    p->next_mask_id = 1;
    p->hs_cap = CPA1_MAX_PROFILE;
    p->dev_max = CPA1_MAX_PROFILE;
    p->ss = SS_WAIT_HELLO_R;
}

static size_t clean_name(cpa1_pc_t* p, const char* name) {
    size_t nl = 0;
    if (name) {
        for (; name[nl] && nl < CPA1_PC_NAME_MAX; ++nl) {
            char ch = name[nl];
            p->name[nl] = (ch >= 0x20 && ch < 0x7F) ? ch : '?';
        }
    }
    p->name[nl] = '\0';
    return nl;
}

// 6 digits of `typed` (spaces, dashes and the like dropped) -> out. False:
// not exactly 6 digits.
static bool take_code(const char* typed, char out[MW_PAKE_CODE_LEN + 1]) {
    unsigned nd = 0;
    for (const char* c = typed ? typed : ""; *c; ++c) {
        if (*c < '0' || *c > '9') continue;
        if (nd == MW_PAKE_CODE_LEN) { nd = MW_PAKE_CODE_LEN + 1; break; }
        out[nd++] = *c;
    }
    out[nd <= MW_PAKE_CODE_LEN ? nd : MW_PAKE_CODE_LEN] = 0;
    if (nd != MW_PAKE_CODE_LEN) { mw_memzero(out, MW_PAKE_CODE_LEN + 1); return false; }
    return true;
}

// A new link_id on the same cpa1_pc_t (§10.4: each v2 try). Keeps the
// volume and the handshake ladder at which the device heard us.
static bool link_restart(cpa1_pc_t* p, uint32_t link_id) {
    uint32_t old = p->link_id;
    while (!link_id || link_id == old) {
        uint8_t r[4];
        if (!prandom(p, r, 4)) return false;
        link_id = get32(r);
    }
    float level = p->level;
    uint8_t cap = p->hs_cap;
    wipe_session(p);
    mw_memzero(p->tbuf, TX_CAP);
    mw_memzero(p->obuf, RX_CAP + 1);
    p->tbase = p->tlen = p->tcut = 0;
    memset(p->pend, 0, sizeof p->pend); p->npend = 0; p->next_idx = 0;
    memset(p->recs, 0, sizeof p->recs); p->nrec = 0;
    p->ne = 0; mw_memzero(p->ooo, sizeof p->ooo); p->olen = 0;
    p->seq = 0;
    p->tx_mask_id = 0;
    memset(p->tx_mask_ok, 0, sizeof p->tx_mask_ok);
    memset(p->rx_mask_ptr, 0, sizeof p->rx_mask_ptr);
    p->heard_any = p->sent_any = p->peer_tagged = false;
    p->miss = p->consec_to = 0;
    p->have_meas = false;
    p->prop_id = 0; p->vol_req = 0; p->heard_bad = 0;
    p->clean = p->hold = 0; p->vol_useless = false; p->last_req = 0; p->last_snr = 0;
    p->peer_busy = p->peer_more = p->retx = p->closing = false;
    p->end_out = 0;
    p->ctr_tx = p->ctr_rx = 0;
    p->lost_count = 0; p->hs_extra = 0; p->prog_valid = false;
    link_init(p, link_id);
    p->level = level;
    p->hs_cap = cap;
    if (p->data_prof > cap) p->data_prof = cap;
    if (p->ctrl_prof > CTRL_FOR_DATA[cap]) p->ctrl_prof = CTRL_FOR_DATA[cap];
    return true;
}

// HELLO v1 (§10.7): the probe, and the whole v1 handshake on old firmware.
static bool start_v1(cpa1_pc_t* p) {
    p->hs = 1;
    if (!prandom(p, p->sk, 32) || !prandom(p, p->nonce, 16)) return false;
    mw_x25519_base(p->pk, p->sk);
    commit_hash(p->pk, p->nonce, p->cmt);
    size_t nl = strlen(p->name);
    uint8_t hello[39 + CPA1_PC_NAME_MAX];
    hello[0] = 1; hello[1] = 0;
    put32(hello + 2, p->link_id);
    memcpy(hello + 6, p->cmt, 32);
    hello[38] = (uint8_t)nl;
    memcpy(hello + 39, p->name, nl);
    return tx_record(p, REC_HELLO, hello, 39 + nl);
}

// HELLO v2 (§10.2): 2 | 0 | link_id | nonce_pc | Y_pc | m | name, Y_pc from the code.
// The link_id is set already (create or link_restart).
static bool hello_v2(cpa1_pc_t* p, const char code[MW_PAKE_CODE_LEN + 1]) {
    p->hs = 2;
    p->hs_dev = 2;
    if (!prandom(p, p->nonce, 16) || !prandom(p, p->sk, 32)) return false;
    size_t nl = strlen(p->name);
    uint8_t* h = p->hello;
    h[0] = 2; h[1] = 0;
    put32(h + 2, p->link_id);
    memcpy(h + 6, p->nonce, 16);
    uint8_t g[32];
    mw_pake_generator(g, code, "cpa2", h + 2, 20);
    bool ok = mw_pake_share(p->pk, p->sk, g);
    mw_memzero(g, sizeof g);
    if (!ok) return false;
    memcpy(h + 22, p->pk, 32);
    h[54] = (uint8_t)nl;
    memcpy(h + 55, p->name, nl);
    p->hello_len = (uint8_t)(55 + nl);
    return tx_record(p, REC_HELLO, h, p->hello_len);
}

// A v2 try on a new link_id (from SS_NEED_CODE).
static void start_v2(cpa1_pc_t* p, const char code[MW_PAKE_CODE_LEN + 1]) {
    if (!link_restart(p, 0) || !hello_v2(p, code)) {
        wipe_session(p);
        p->ss = SS_ABORTED; p->abort_reason = 6;      // no randomness: nothing usable
        return;
    }
    p->ss = SS_WAIT_HELLO_R;
}

static cpa1_pc_t* pc_alloc(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name) {
    cpa1_pc_port_t pt;
    memset(&pt, 0, sizeof pt);
    if (port) pt = *port;
    if (!cpa1_modem_init()) return NULL;
    cpa1_pc_t* p = (cpa1_pc_t*)(pt.alloc ? pt.alloc(sizeof(cpa1_pc_t)) : malloc(sizeof(cpa1_pc_t)));
    if (!p) return NULL;
    memset(p, 0, sizeof *p);
    p->port = pt;
    p->max_level = max_level_dbfs(max_vol_pct);
    size_t bw0 = cpa1_tx_work(0, 0, CPA1_MAX_BLOCKS), bw9 = cpa1_tx_work(9, 2, CPA1_MAX_BLOCKS);
    p->tbuf = (uint8_t*)palloc(p, TX_CAP);
    p->obuf = (uint8_t*)palloc(p, RX_CAP + 1);
    p->bits_work = (uint8_t*)palloc(p, bw0 > bw9 ? bw0 : bw9);
    p->rx_work = palloc(p, cpa1_rx_work_size());
    if (!p->tbuf || !p->obuf || !p->bits_work || !p->rx_work) { cpa1_pc_destroy(p); return NULL; }
    memset(p->tbuf, 0, TX_CAP);
    memset(p->obuf, 0, RX_CAP + 1);
    p->rx.blk_data = p->rx_data;
    clean_name(p, name);
    return p;
}

static bool first_link_id(cpa1_pc_t* p, uint32_t* link_id) {
    while (!*link_id) {
        uint8_t r[4];
        if (!prandom(p, r, 4)) return false;
        *link_id = get32(r);
    }
    link_init(p, *link_id);
    return true;
}

cpa1_pc_t* cpa1_pc_create_ex(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name,
                             uint32_t link_id) {
    cpa1_pc_t* p = pc_alloc(port, max_vol_pct, name);
    if (!p) return NULL;
    if (!first_link_id(p, &link_id) || !start_v1(p)) { cpa1_pc_destroy(p); return NULL; }
    return p;
}

cpa1_pc_t* cpa1_pc_create_v2(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name,
                             uint32_t link_id, const char* code) {
    char c[MW_PAKE_CODE_LEN + 1];
    if (!take_code(code, c)) return NULL;
    cpa1_pc_t* p = pc_alloc(port, max_vol_pct, name);
    if (!p) { mw_memzero(c, sizeof c); return NULL; }
    p->v2_only = true;
    bool ok = first_link_id(p, &link_id) && hello_v2(p, c);
    mw_memzero(c, sizeof c);
    if (!ok) { cpa1_pc_destroy(p); return NULL; }
    return p;
}

// v6.0 (§7.1): level of CALL number k, -36, -30 ... up to V_MAX_PRE.
static float r_level(const cpa1_pc_t* p, unsigned k) {
    float vmax = p->max_level < CPA1_V_MAX_PRE ? p->max_level : CPA1_V_MAX_PRE;
    float lv = CPA1_V_START + CPA1_V_STEP * (float)k;
    return lv < vmax ? lv : vmax;
}

cpa1_pc_t* cpa1_pc_create_call(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name,
                               uint32_t link_id) {
    cpa1_pc_t* p = pc_alloc(port, max_vol_pct, name);
    if (!p) return NULL;
    if (!first_link_id(p, &link_id)) { cpa1_pc_destroy(p); return NULL; }
    p->ss = SS_CALLING;
    p->call_try = 0;
    p->level = r_level(p, 0);
    return p;
}

cpa1_pc_t* cpa1_pc_create(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name) {
    return cpa1_pc_create_call(port, max_vol_pct, name, 0);
}

void cpa1_pc_destroy(cpa1_pc_t* p) {
    if (!p) return;
    wipe_session(p);
    for (unsigned i = 0; i < p->noutq; ++i) msg_free(p, &p->outq[i]);
    for (unsigned i = 0; i < CPA1_PC_INBOX_MAX; ++i) msg_free(p, &p->inbox[i]);
    if (p->tbuf) { mw_memzero(p->tbuf, TX_CAP); pfree(p, p->tbuf); }
    if (p->obuf) { mw_memzero(p->obuf, RX_CAP + 1); pfree(p, p->obuf); }
    pfree(p, p->bits_work);
    pfree(p, p->rx_work);
    void (*fr)(void*) = p->port.free;
    mw_memzero(p, sizeof *p);
    if (fr) fr(p); else free(p);
}

bool cpa1_pc_send(cpa1_pc_t* p, const uint8_t* msg, size_t n) {
    if (p->lost || p->ss == SS_ABORTED || p->ss == SS_CLOSED) return false;
    if (n + 1 + SEALED_LINK_OVERHEAD > CPA1_REC_MAX) return false;
    if (PC_READY(p) && p->noutq == 0) {
        if (!seal(p, IN_LINK, msg, n)) return false;
    } else {
        if (p->noutq == OUTQ_MAX) return false;
        uint8_t* c = (uint8_t*)palloc(p, n ? n : 1);
        if (!c) return false;
        memcpy(c, msg, n);
        p->outq[p->noutq].p = c; p->outq[p->noutq].n = (uint32_t)n;
        p->noutq++;
    }
    p->outstanding++;
    return true;
}

size_t cpa1_pc_peek(const cpa1_pc_t* p) {
    return p->in_count ? p->inbox[p->in_head].n : 0;
}

size_t cpa1_pc_recv(cpa1_pc_t* p, uint8_t* out, size_t cap) {
    if (!p->in_count) return 0;
    msg_t* m = &p->inbox[p->in_head];
    if (m->n > cap) return 0;
    size_t n = m->n;
    memcpy(out, m->p, n);
    msg_free(p, m);
    p->in_head = (p->in_head + 1) % CPA1_PC_INBOX_MAX;
    p->in_count--;
    return n;
}

cpa1_code_res_t cpa1_pc_enter_code(cpa1_pc_t* p, const char* typed) {
    if (p->lost || p->ss == SS_CALLING) return CPA1_CODE_NOT_NOW;
    char d[MW_PAKE_CODE_LEN + 1];
    if (p->ss == SS_NEED_CODE) {
        // v2 (§10.4): anything but 6 digits - ask again, send nothing
        if (!take_code(typed, d)) return CPA1_CODE_FORMAT;
        start_v2(p, d);
        mw_memzero(d, sizeof d);
        return p->ss == SS_ABORTED ? CPA1_CODE_NOT_NOW : CPA1_CODE_CHECKING;
    }
    // v1 (§10.7): compare with the SAS of this session
    if (p->hs != 1 || !p->keys || p->code_ok || (p->ss != SS_WAIT_CONFIRM && p->ss != SS_CONFIRMED))
        return CPA1_CODE_NOT_NOW;
    if (!take_code(typed, d)) return CPA1_CODE_FORMAT;
    uint8_t diff = 0;                                 // constant time
    for (unsigned i = 0; i < MW_PAKE_CODE_LEN; ++i) diff |= (uint8_t)(d[i] ^ p->sas[i]);
    mw_memzero(d, sizeof d);
    if (diff == 0) {
        p->code_ok = true;
        p->code_bad = 0;
        if (p->ss == SS_CONFIRMED && p->noutq) flush_outq(p);
        return CPA1_CODE_OK;
    }
    if (++p->code_bad < CPA1_PC_CODE_TRIES) return CPA1_CODE_WRONG;
    // §10.7: after 3 wrong codes in a row - ABORT(2). Once the device has sent
    // CONFIRMED it ignores plain records, so the session is closed sealed then.
    p->code_failed = true;
    cpa1_pc_close(p, 2);
    return CPA1_CODE_FAILED;
}

void cpa1_pc_close(cpa1_pc_t* p, uint8_t reason) {
    if (p->ss == SS_CONFIRMED) {
        seal(p, IN_CLOSE, &reason, 1);
        p->ss = SS_CLOSED;
        p->closing = true;
        p->abort_reason = reason;      // keys stay until the CLOSE burst is built
        p->end_out = 1;
    } else if (p->ss == SS_WAIT_CONFIRM && p->hs == 2 && p->tcut > p->confirm_at) {
        // v2: CONFIRM is on the air, the device takes it before anything after it
        // and then ignores a plain ABORT (§10.4). So wait for CONFIRMED and close
        // it sealed; no SEALED before CONFIRMED. Ends within CPA1_PC_ABORT_TRIES turns.
        if (!p->cancel) { p->cancel = (uint8_t)(reason + 1); p->cancel_turns = 0; }
    } else if (p->ss == SS_WAIT_HELLO_R || p->ss == SS_WAIT_CONFIRM) {
        if (p->ss == SS_WAIT_CONFIRM && p->hs == 2) {
            // v2, CONFIRM not sent yet: take it back, the device gets only the ABORT
            mw_memzero(p->tbuf + (p->confirm_at - p->tbase), p->tlen - p->confirm_at);
            p->tlen = p->confirm_at;
            if (p->nrec && p->recs[p->nrec - 1].a == p->confirm_at) p->nrec--;
        }
        abort_session(p, reason);      // before CONFIRMED: plain ABORT (§10.2)
        p->end_out = 1;
    } else if (p->ss == SS_ABORT9) {
        // ABORT(9) is queued already: one more burst carries it, no other record
        p->ss = SS_ABORTED; p->abort_reason = reason;
        p->end_out = tx_has_data(p) ? 1 : 0;
    } else if (p->ss == SS_NEED_CODE || p->ss == SS_CALLING) {
        p->ss = SS_ABORTED; p->abort_reason = reason;   // no session on the device: nothing to send
    }
}

const uint8_t* const* cpa1_pc_rx_masks(const cpa1_pc_t* p) { return p->rx_mask_ptr; }

size_t cpa1_pc_max_burst(void) {
    // worst case: A0/C0 with an 8 s data section (an R burst is shorter)
    size_t n = cpa1_burst_len(0, 0, 0, CPA1_NDATA) + (CPA1_RX_MAX_DATA_SYMS + 2) * CPA1_NSYM;
    return n > CPA1_R_BURST_LEN ? n : CPA1_R_BURST_LEN;
}

// v6.0 (§6.7, §7.1): CALL number call_try at its level; b8 bit 0 = "A0/C0 start,
// smooth rate" (this PC).
static size_t build_call(cpa1_pc_t* p, int16_t* out, size_t cap) {
    uint8_t f[CPA1_R_LEN];
    p->level = r_level(p, p->call_try);
    cpa1_r_frame(f, CPA1_R_CALL, p->link_id, (uint8_t)p->call_try, (int8_t)lrintf(p->level), 1, 0);
    size_t got = cpa1_r_burst(f, powf(10.0f, p->level / 20.0f), out, cap);
    p->called = true;
    p->bursts_tx++;
    return got;
}

size_t cpa1_pc_build(cpa1_pc_t* p, int16_t* out, size_t cap) {
    if (p->lost || p->ss == SS_NEED_CODE) return 0;
    if (p->ss == SS_CALLING) return build_call(p, out, cap);
    if (PC_READY(p) && p->noutq) flush_outq(p);
    cpa1_prof_t pr = cpa1_data_prof[p->data_prof];
    const uint8_t* mask = p->tx_mask_id ? p->tx_masks[p->tx_mask_id] : NULL;
    uint16_t bins[CPA1_NDATA];
    size_t nb = cpa1_mask_bins(mask, bins);
    size_t per = cpa1_coded_len(CPA1_DATA_CW, pr.rate) * pr.rep;
    size_t capb = (size_t)(int)(p->max_data_s * 37.5f) * nb * pr.m;
    size_t maxn = capb / per;
    if (maxn < 1) maxn = 1;
    if (maxn > CPA1_MAX_BLOCKS) maxn = CPA1_MAX_BLOCKS;
    while (maxn > 1 && cpa1_burst_len(p->data_prof, p->ctrl_prof, (unsigned)maxn, nb) > cap) maxn--;
    uint16_t idx[CPA1_MAX_BLOCKS]; uint32_t off[CPA1_MAX_BLOCKS]; uint8_t len[CPA1_MAX_BLOCKS];
    unsigned n = tx_has_data(p) ? tx_blocks(p, (unsigned)maxn, idx, off, len) : 0;
    uint8_t flags = 0;                                    // direction PC -> device
    if (tx_has_data(p) && (p->npend + (p->tlen - p->tcut)) > n) flags |= CPA1_F_MORE;
    if (p->retx) flags |= CPA1_F_RETX;                    // §7.3: the turn before timed out
    uint8_t hdr[CPA1_HDR_LEN], ack[CPA1_ACK_LEN], ctrl[CPA1_CTRL_CW];
    int att = (int)(-p->level);
    cpa1_burst_header(hdr, flags, p->data_prof, p->ctrl_prof, p->tx_mask_id, p->seq, p->link_id,
                      (uint8_t)n, (uint8_t)(att < 0 ? 0 : att > 255 ? 255 : att));
    p->seq++;
    ack_bytes(p, hdr, ack);
    cpa1_ctrl_block(ack, ctrl);
    for (unsigned i = 0; i < n; ++i)
        cpa1_data_block(idx[i], p->tbuf + (off[i] - p->tbase), len[i], i, 0, p->blocks[i]);
    cpa1_tx_t t;
    t.header = hdr; t.ctrl = ctrl; t.blocks = &p->blocks[0][0]; t.nblk = n;
    t.data_prof = p->data_prof; t.ctrl_prof = p->ctrl_prof; t.mask = mask;
    t.gain = powf(10.0f, p->level / 20.0f);
    size_t got = cpa1_tx_burst(&t, out, cap, p->bits_work);
    p->heard_bad = 0;
    p->sent_any = true;
    p->bursts_tx++;
    if (p->ss == SS_CLOSED && p->keys) wipe_session(p);   // the CLOSE burst is out
    if (p->end_out == 1) p->end_out = 2;                  // our ABORT/CLOSE is in this burst
    return got;
}

void cpa1_pc_scan_begin(cpa1_scan_t* s) { memset(s, 0, sizeof *s); }

static void scan_peak(cpa1_pc_t* p, cpa1_scan_t* s, const int16_t* x, size_t n) {
    int m = 0;
    for (size_t i = s->seen; i < n; ++i) {
        int v = x[i] < 0 ? -(int)x[i] : x[i];
        if (v > m) m = v;
    }
    if (s->seen < n) {
        float db = m ? 20.0f * log10f((float)m / 32768.0f) : -120.0f;
        if (!s->seen || db > s->peak_dbfs) s->peak_dbfs = db;
        s->seen = n;
    }
    p->turn_peak = s->peak_dbfs;
}

// v6.0: the CALL phase listens for an R frame (§6.7) only.
static cpa1_scan_res_t scan_call(cpa1_pc_t* p, cpa1_scan_t* s, const int16_t* x, size_t n) {
    for (;;) {
        if (!s->found) {
            size_t pos = 0, next = s->search;
            if (s->search >= n) return CPA1_SCAN_MORE;
            if (!cpa1_find_burst(x, n, s->search, 0.25f, &pos, &next)) {
                s->search = next;
                return CPA1_SCAN_MORE;
            }
            s->found = true; s->pos = pos; s->need = CPA1_R_BURST_LEN + 400; s->chirps++;
        }
        if (n < s->pos + s->need) return CPA1_SCAN_MORE;
        cpa1_r_t r;
        bool ok = cpa1_r_receive(x, n, s->pos, &r);
        s->r_snr = r.snr;
        if (ok && r.type == CPA1_R_ANSWER && r.link_id == p->link_id) {
            p->r_ans = r;
            p->r_have = true;
            return CPA1_SCAN_ANSWER;
        }
        if (ok && r.type == CPA1_R_CALL) s->echoes++;      // my own CALL heard back
        else if (ok) p->foreign++;                         // an ANSWER to another PC
        else s->bad++;
        s->search = ok && r.end > s->pos ? r.end : s->pos + CPA1_CHIRP_UP;
        s->found = false;
    }
}

cpa1_scan_res_t cpa1_pc_scan(cpa1_pc_t* p, cpa1_scan_t* s, const int16_t* x, size_t n,
                             const cpa1_rx_t** rx) {
    scan_peak(p, s, x, n);
    if (p->ss == SS_CALLING) { *rx = NULL; return scan_call(p, s, x, n); }
    for (;;) {
        if (!s->found) {
            size_t pos = 0, next = s->search;
            if (s->search >= n) return CPA1_SCAN_MORE;
            if (!cpa1_find_burst(x, n, s->search, 0.25f, &pos, &next)) {
                s->search = next;
                return CPA1_SCAN_MORE;
            }
            s->found = true; s->pos = pos; s->need = 0; s->chirps++;
        }
        if (!s->need) {
            if (n < s->pos + cpa1_rx_header_need()) return CPA1_SCAN_MORE;
            size_t len = cpa1_rx_peek_len(x, n, s->pos, cpa1_pc_rx_masks(p), p->rx_work);
            if (!len) {
                // Not an OFDM header: a false chirp (a clap, noise, digital silence next to
                // sound), an R frame (my CALL echo) or a burst too weak to read. Keep looking
                // while the caller's T_REPLY runs instead of giving up the turn here; the
                // caller says "heard but not decoded" when the window ends with s->bad > 0.
                s->bad++;
                s->search = s->pos + CPA1_CHIRP_UP / 2;
                s->found = false;
                continue;
            }
            s->need = len + 1500;
        }
        if (n < s->pos + s->need) return CPA1_SCAN_MORE;
        cpa1_receive(x, n, s->pos, cpa1_pc_rx_masks(p), p->rx_work, &p->rx);
        if (p->rx.ok && !(p->rx.flags & CPA1_F_DEV)) {       // our own echo: keep searching
            s->echoes++;
            s->search = p->rx.end > s->pos ? p->rx.end : s->pos + CPA1_CHIRP_UP;
            s->found = false; s->need = 0;
            continue;
        }
        if (!p->rx.ok) s->bad++;
        *rx = &p->rx;
        return CPA1_SCAN_BURST;
    }
}

float cpa1_pc_chirp_peak(const int16_t* x, size_t n) {
    static const float thr[] = {0.25f, 0.18f, 0.12f, 0.08f, 0.05f};
    for (unsigned i = 0; i < sizeof thr / sizeof thr[0]; ++i) {
        size_t pos, next;
        if (n > CPA1_CHIRP_UP && cpa1_find_burst(x, n, 0, thr[i], &pos, &next)) return thr[i];
    }
    return 0.0f;
}

// v6.0 (§7.1): end of a CALL turn.
static int call_turn_end(cpa1_pc_t* p) {
    if (p->r_have) {
        // ANSWER heard: the device hears me at this level. Code next, HELLO v2 at this
        // level and A0/C0 (no probe: firmware 0.3.42+ does handshake v2).
        p->r_have = false;
        p->answered = true;
        p->bursts_rx++;
        p->call_level = r_level(p, p->r_ans.try_no);
        p->level = p->call_level;
        p->answer_snr = p->r_ans.snr;
        p->call_snr = (float)(int8_t)p->r_ans.b8 / 2.0f;
        p->dev_max = p->r_ans.b9 > CPA1_MAX_PROFILE ? CPA1_MAX_PROFILE : p->r_ans.b9;
        p->hs_dev = 2;
        p->ss = SS_NEED_CODE;
        return CPA1_PC_WAIT_CODE;
    }
    p->timeouts++;
    if (++p->call_try < CPA1_PC_R_TRIES) return 0;
    // 7 CALLs without an ANSWER: firmware before 0.3.42 (or not heard). The old start:
    // probe HELLO v1 with the quiet start of §8.4 (same link_id, §7.1 allows it).
    p->call_fallback = true;
    p->level = CPA1_V_START;
    p->ss = SS_WAIT_HELLO_R;
    if (!start_v1(p)) { p->ss = SS_ABORTED; p->abort_reason = 6; p->lost = true;
                        p->lost_reason = CPA1_PC_LOST_SESSION; return -1; }
    return 0;
}

int cpa1_pc_turn_end(cpa1_pc_t* p, const cpa1_rx_t* rx, bool hdr_fail) {
    if (p->lost) return -1;
    if (p->ss == SS_NEED_CODE) return CPA1_PC_WAIT_CODE;
    if (p->ss == SS_CALLING) return call_turn_end(p);
    bool ok;
    if (rx) {
        ok = on_burst(p, rx);
    } else {
        if (hdr_fail) p->heard_bad = 1;
        ok = false;
    }
    if (ok) {
        p->consec_to = 0;
        p->hs_extra = 0;
        p->retx = false;
    } else {
        on_timeout(p);
        p->retx = true;
        if (!p->heard_any) {
            bool at_floor = p->data_prof == 0 && p->level >= vmax_of(p, false);
            if (at_floor && ++p->hs_extra > CPA1_PC_HS_EXTRA_TRIES) {
                p->lost = true; p->lost_reason = CPA1_PC_LOST_NOT_HEARD;
                return -1;
            }
        }
    }
    if (p->ss == SS_ABORT9) {
        // §10.4: repeat the ABORT(9) burst until the device acknowledged the block
        if ((ok && !tx_has_data(p)) || ++p->abort9_tries >= CPA1_PC_ABORT_TRIES) to_need_code(p);
        else return 0;
    }
    if (p->ss == SS_NEED_CODE) return CPA1_PC_WAIT_CODE;
    if (p->cancel && p->ss == SS_WAIT_CONFIRM) {
        if (++p->cancel_turns < CPA1_PC_ABORT_TRIES) return 0;
        // CONFIRMED never came: a plain ABORT is the last thing left to say
        uint8_t why = (uint8_t)(p->cancel - 1);
        p->cancel = 0;
        abort_session(p, why);
        p->end_out = 1;
        return 0;
    }
    if (p->ss == SS_ABORTED || p->ss == SS_CLOSED) {
        // cpa1_pc_close() during this turn: send the ABORT/CLOSE burst first
        if (p->end_out == 1) return 0;
        p->lost = true; p->lost_reason = CPA1_PC_LOST_SESSION;
        return -1;
    }
    // N_LOST: no new confirmed block either way while there is data (§7.3)
    bool moving = tx_has_data(p) || p->olen > 0 || rx_nooo(p) || p->peer_more || p->noutq;
    uint32_t acked = tx_acked_total(p);
    unsigned nooo = rx_nooo(p);
    if (moving && p->prog_valid && acked == p->prog_acked && p->ne == p->prog_ne && nooo == p->prog_ooo) {
        if (++p->lost_count >= CPA1_PC_N_LOST) {
            p->lost = true; p->lost_reason = CPA1_PC_LOST_NO_PROGRESS;
            return -1;
        }
    } else {
        p->lost_count = 0;
    }
    p->prog_acked = acked; p->prog_ne = p->ne; p->prog_ooo = nooo; p->prog_valid = true;
    if (rx && rx->ok && p->level >= p->max_level && rx->sig_dbfs < -40.0f) p->hint_quiet = true;
    // pacing (§7.2): data waiting -> right away; else poll
    if (!ok || moving) return 0;
    bool fast = p->peer_busy || p->peer_more || p->outstanding || !PC_READY(p);
    return (int)(fast ? CPA1_PC_POLL_FAST_MS : CPA1_PC_POLL_SLOW_MS);
}

void cpa1_pc_status(const cpa1_pc_t* p, cpa1_pc_status_t* st) {
    memset(st, 0, sizeof *st);
    switch (p->ss) {
    case SS_WAIT_HELLO_R: st->state = CPA1_PC_HELLO; break;
    case SS_WAIT_CONFIRM: st->state = p->hs == 2 ? CPA1_PC_HELLO : CPA1_PC_SAS; break;
    case SS_CONFIRMED:    st->state = p->code_ok ? CPA1_PC_READY : CPA1_PC_SAS; break;
    case SS_NEED_CODE:    st->state = CPA1_PC_NEED_CODE; break;
    case SS_ABORT9:       st->state = CPA1_PC_HELLO; break;   // code_wrong: «Код неверный», telling the device
    case SS_CALLING:      st->state = CPA1_PC_CALLING; break;
    case SS_ABORTED:      st->state = CPA1_PC_ABORTED; break;
    default:              st->state = CPA1_PC_CLOSED; break;
    }
    if (p->lost) st->state = CPA1_PC_LOST;
    st->lost_reason = p->lost_reason;
    st->abort_reason = p->abort_reason;
    if (p->hs == 1 && p->code_ok && (p->ss == SS_WAIT_CONFIRM || p->ss == SS_CONFIRMED))
        memcpy(st->sas, p->sas, sizeof st->sas);      // v1: never before a correct entry
    st->link_id = p->link_id;
    st->dev_max_prof = p->dev_max;
    st->prof_tx = p->data_prof; st->ctrl_tx = p->ctrl_prof;
    st->prof_rx = p->last_rx_prof; st->ctrl_rx = p->last_rx_ctrl;
    st->level_dbfs = p->level;
    st->snr_db = p->last_snr_da;
    st->sig_dbfs = p->last_sig;
    st->heard_any = p->heard_any;
    st->peer_busy = p->peer_busy; st->peer_more = p->peer_more;
    st->transferring = tx_has_data(p) || p->olen > 0 || rx_nooo(p) || p->peer_more || p->noutq;
    st->outstanding = p->outstanding;
    st->inbox = p->in_count;
    st->rx_prog = rx_progress(p, &st->rx_done, &st->rx_total);
    st->tx_prog = tx_progress(p, &st->tx_done, &st->tx_total);
    st->bursts_tx = p->bursts_tx; st->bursts_rx = p->bursts_rx; st->timeouts = p->timeouts;
    st->blocks_rx = p->blocks_rx; st->blocks_bad = p->blocks_bad;
    st->acks_bad_tag = p->acks_bad_tag; st->foreign = p->foreign;
    st->lost_count = p->lost_count;
    st->hint_quiet = p->hint_quiet;
    st->hs = p->hs_dev;
    st->code_ok = p->code_ok;
    st->checking = p->hs == 2 && !p->cancel && (p->ss == SS_WAIT_HELLO_R || p->ss == SS_WAIT_CONFIRM);
    st->closing = p->cancel != 0 || p->end_out == 1;
    st->code_wrong = p->code_wrong;
    st->code_attempt = (uint8_t)(p->code_bad >= CPA1_PC_CODE_TRIES ? CPA1_PC_CODE_TRIES : p->code_bad + 1);
    st->last_burst = p->end_out == 2;
    st->dev_confirmed = p->ss == SS_CONFIRMED || (p->ss == SS_CLOSED && p->closing);
    st->code_failed = p->code_failed;
    st->code_tries_left = (uint8_t)(p->code_bad >= CPA1_PC_CODE_TRIES ? 0 : CPA1_PC_CODE_TRIES - p->code_bad);
    st->call_try = (uint8_t)(p->called ? (p->call_try < CPA1_PC_R_TRIES ? p->call_try + 1 : CPA1_PC_R_TRIES) : 0);
    st->answered = p->answered;
    st->call_fallback = p->call_fallback;
    st->call_level = p->call_level;
    st->answer_snr = p->answer_snr;
    st->call_snr = p->call_snr;
    st->turn_peak_dbfs = p->turn_peak;
}

size_t cpa1_pc_debug_unsent(const cpa1_pc_t* p, const uint8_t** data) {
    *data = p->tbuf + (p->tcut - p->tbase);
    return p->tlen - p->tcut;
}
