// ============================================================================
// CPA1 - the sound (speaker / microphone) link, PC side.
//
// Normative description: ColdPunk tools/docs/audio_link.md (v6.0). This is a
// C port of the PC role of tools/audio_link/cpa1_proto.py (Endpoint +
// Session, role "pc") plus the rules the model leaves to the program and
// that cpa1_courier.py implements: the version check of HELLO_R, the profile
// cap of HELLO_R, the PC turn loop of §7.2 (poll 1 s / 5 s, T_REPLY, N_LOST,
// four extra tries at the floor of the handshake ladder, §8.4 step 4) and the
// search for the answer burst in the capture.
//
// Platform independent C (C99): no audio, no threads, no clock. The program
// (MoneroPunkSigner: src/audio/AudioLink) plays cpa1_pc_build(), records,
// feeds the capture to cpa1_pc_scan() and calls cpa1_pc_turn_end().
//
// The modem, FEC and crypto are the device's own code, copied unchanged from
// the ColdPunk firmware into transfer/ and crypto/ (see SOURCE.txt).
//
// One cpa1_pc_t = one connection. v6.0 (firmware 0.3.42, §6.7, §7.1): the
// connection starts with the "R2-D2" call: slow whistling CALL frames at
// -36, -30 ... -12 dBFS (up to 7), the device ANSWERs one. Then the user types
// the code and HELLO v2 goes out at the level of the answered CALL, at A0/C0;
// the profile then moves one step per burst (§8.1). No ANSWER after 7 CALLs:
// older firmware, the PC goes on with the version probe below.
// Handshake v2 (firmware 0.3.40, §10.4): the PC sends a version probe (HELLO v1). Firmware 0.3.40 answers ABORT(3):
// state CPA1_PC_NEED_CODE, the user types the code from the device screen
// (cpa1_pc_enter_code), and the PC calls again with HELLO v2 (PAKE) on a new
// link_id inside the same cpa1_pc_t. A wrong code: ABORT(9) is delivered and
// the code is asked again, at most 3 times. Firmware 0.3.38-0.3.39 answers
// the probe with HELLO_R v1 and the v1 handshake goes on (§10.7: code typed
// after REVEAL, «Совпадает» on the device).
// Not thread safe: call everything from one thread.
//
// SPDX-License-Identifier: MIT
// ============================================================================
#ifndef MW_CPA1_PC_H
#define MW_CPA1_PC_H

#include "transfer/cpa1.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------- timing (§7.2, §7.3, §8.4)
#define CPA1_PC_T_REPLY_MS     1500u   // answer up-chirp must start within this after our burst
#define CPA1_PC_T_REPLY_SLACK   300u   // + audio buffer jitter of the PC
#define CPA1_PC_T_BURST_MAX_MS 15000u  // a found answer must be complete within this
#define CPA1_PC_MUTE_TAIL_MS     50u   // do not listen to ourselves, plus 50 ms
#define CPA1_PC_POLL_FAST_MS   1000u   // peer MORE / BUSY / request outstanding / no session yet
#define CPA1_PC_POLL_SLOW_MS   5000u
#define CPA1_PC_N_LOST           20u
#define CPA1_PC_N_RETRY_DOWN      2u
#define CPA1_PC_HS_EXTRA_TRIES    4u
#define CPA1_PC_NAME_MAX         32u
#define CPA1_PC_INBOX_MAX        64u   // protocol-3 messages waiting for the program
#define CPA1_PC_R_TRIES           7u   // CALLs before the version probe (§7.1, R_TRIES)

// Fills `out` with `n` bytes from the OS random generator (cpa1_os_random.c
// gives one for Windows, macOS, Linux and the BSDs). Returns false on failure.
typedef bool (*cpa1_random_fn)(void* out, size_t n);

typedef struct {
    cpa1_random_fn random;     // NULL: cpa1_os_random()
    void* (*alloc)(size_t n);  // NULL: malloc
    void  (*free)(void* p);    // NULL: free
} cpa1_pc_port_t;

bool cpa1_os_random(void* out, size_t n);

typedef enum {
    CPA1_PC_HELLO = 0,         // HELLO sent, waiting for HELLO_R (status.hs 0: version probe;
                               // 2: «Проверка кода…»); v2 also while CONFIRM is out
    CPA1_PC_SAS,               // v1 only: REVEAL sent, keys derived: the user types the code from
                               // the device screen (cpa1_pc_enter_code) and presses on the device
    CPA1_PC_READY,             // CONFIRMED opened AND the code is right: protocol 3 runs
    CPA1_PC_ABORTED,           // ABORT sent or received (abort_reason)
    CPA1_PC_CLOSED,            // cipher / counter failure, CLOSE received or sent
    CPA1_PC_LOST,              // cpa1_pc_turn_end() gave up (lost_reason)
    CPA1_PC_NEED_CODE,         // v2: nothing to send until the user types the code from the
                               // device screen (cpa1_pc_enter_code). status.code_wrong: the last
                               // code was wrong (attempt status.code_attempt of 3)
    CPA1_PC_CALLING            // v6.0: CALL frames out, waiting for the ANSWER (status.call_try
                               // of CPA1_PC_R_TRIES: «Вызываю устройство… (попытка N из 7)»)
} cpa1_pc_state_t;

// Why the loop gave up (CPA1_PC_LOST).
typedef enum {
    CPA1_PC_LOST_NONE = 0,
    CPA1_PC_LOST_NOT_HEARD,    // §8.4 step 4: the device never answered
    CPA1_PC_LOST_NO_PROGRESS,  // N_LOST bursts without a new confirmed block
    CPA1_PC_LOST_SESSION       // the session ended (state ABORTED / CLOSED before)
} cpa1_pc_lost_t;

typedef struct {
    cpa1_pc_state_t state;
    cpa1_pc_lost_t  lost_reason;
    uint8_t  abort_reason;     // ABORT / CLOSE code, §10.2
    char     sas[8];           // v1: "891803" only after the code was typed correctly, else ""
    uint32_t link_id;
    uint8_t  dev_max_prof;     // from HELLO_R (9 before it)
    uint8_t  prof_tx, ctrl_tx; // my profiles for the next burst
    uint8_t  prof_rx, ctrl_rx; // of the last device burst
    float    level_dbfs;       // my transmit level
    float    snr_db;           // data-aided SNR of the last device burst
    float    sig_dbfs;         // its level in my microphone
    bool     heard_any;        // a device burst of this link was decoded
    bool     peer_busy, peer_more;
    bool     transferring;     // bytes in flight in either direction
    unsigned outstanding;      // protocol-3 requests without an answer yet
    unsigned inbox;            // messages waiting in cpa1_pc_recv()
    bool     rx_prog;  uint32_t rx_done, rx_total;   // §9.1, bytes of the file
    bool     tx_prog;  uint32_t tx_done, tx_total;
    uint32_t bursts_tx, bursts_rx, timeouts;
    uint32_t blocks_rx, blocks_bad, acks_bad_tag, foreign;
    unsigned lost_count;       // turns without progress so far (of N_LOST)
    bool     hint_quiet;       // §14 p.9: at max volume the device hears us very quietly
    // the code typed on the PC (§10.4; v1: §10.7)
    uint8_t  hs;               // handshake of the device: 0 = not known yet (probe out),
                               // 1 = firmware 0.3.38-0.3.39, 2 = 0.3.40+ (PAKE)
    bool     code_ok;          // v1: typed correctly; v2: tag_dev was right
    bool     checking;         // v2: a code is being checked («Проверка кода…»)
    bool     code_wrong;       // the last code was wrong (v2: «Код неверный…»)
    uint8_t  code_attempt;     // number of the next / current try, 1..3
    bool     dev_confirmed;    // SEALED{CONFIRMED} opened
    bool     code_failed;      // 3 wrong codes in a row: the link is over (v2: ABORT(9),
                               // the device stops answering; v1: ABORT(2) / CLOSE(2))
    uint8_t  code_tries_left;  // wrong codes still allowed (3 at the start)
    bool     last_burst;       // the burst just built carries our ABORT/CLOSE: no answer expected
    bool     closing;          // cpa1_pc_close() was called, the ending is not on the air yet:
                               // keep running turns until last_burst (v2: cancel while CONFIRM
                               // is out waits for CONFIRMED, then SEALED{CLOSE})
    // the "R2-D2" call (v6.0, §6.7, §7.1)
    uint8_t  call_try;         // number of the CALL on the air, 1..7 (0: no call made)
    bool     answered;         // the device ANSWERed a CALL («Устройство ответило»)
    bool     call_fallback;    // 7 CALLs without an ANSWER: firmware before 0.3.42, probe HELLO v1
    float    call_level;       // level of the answered CALL, dBFS (the handshake starts there)
    float    answer_snr;       // my SNR of the ANSWER, dB
    float    call_snr;         // the device's SNR of my CALL, dB (ANSWER byte 8)
    float    turn_peak_dbfs;   // debug: peak of the last answer window (cpa1_pc_scan), dBFS
} cpa1_pc_status_t;

typedef struct cpa1_pc cpa1_pc_t;

// A new connection: random link_id, the "R2-D2" call first (v6.0, §7.1);
// without an ANSWER after 7 CALLs the version probe (HELLO v1) follows.
// `name` = program name shown on the device (ASCII, up to 32 bytes).
// max_vol_pct = setting "Макс. громкость" 10..100 (70 = -9 dBFS).
// About 1.3 MB (stream buffers). NULL when out of memory / no randomness.
cpa1_pc_t* cpa1_pc_create(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name);
// No call: the version probe (HELLO v1) right away, with a given link_id
// (tests, appendix A.10). 0 = random.
cpa1_pc_t* cpa1_pc_create_ex(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name,
                             uint32_t link_id);
// Firmware 0.3.40+ only: no probe, HELLO v2 with the code typed already
// (6 digits, as cpa1_pc_enter_code). link_id 0 = random. Random bytes are
// taken in the order link_id (if 0), nonce_pc (16), y_pc (32) - appendix A.10a.
// NULL also when `code` is not 6 digits.
// The call with a given link_id (tests). 0 = random.
cpa1_pc_t* cpa1_pc_create_call(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name,
                               uint32_t link_id);
cpa1_pc_t* cpa1_pc_create_v2(const cpa1_pc_port_t* port, unsigned max_vol_pct, const char* name,
                             uint32_t link_id, const char* code);
void       cpa1_pc_destroy(cpa1_pc_t* p);     // wipes keys and buffers

// ---- protocol 3 (§11): whole messages, as over USB
// Queues one message (header + payload + CRC). Until CONFIRMED is opened AND
// the code is typed correctly it waits in the queue (no SEALED before both, §10.4 v4.4). False: session ended / too long / no room.
bool   cpa1_pc_send(cpa1_pc_t* p, const uint8_t* msg, size_t n);
// Length of the next received message (0 = none).
size_t cpa1_pc_peek(const cpa1_pc_t* p);
// Takes the next message; returns its length, 0 = none or cap too small.
size_t cpa1_pc_recv(cpa1_pc_t* p, uint8_t* out, size_t cap);
// Ends the session. Before CONFIRMED: plain ABORT(reason) (Cancel = 2).
// After CONFIRMED (the device ignores plain records then): SEALED{CLOSE reason}.
// Play cpa1_pc_build() bursts until status.last_burst (usually one; v2 with
// CONFIRM on the air: until CONFIRMED is opened, at most CPA1_PC_ABORT_TRIES
// turns). In CPA1_PC_NEED_CODE nothing is sent: the device has no session then.
void   cpa1_pc_close(cpa1_pc_t* p, uint8_t reason);

// ---- the session code: the user types the 6 digits from the device screen.
// Spaces and other non-digits are ignored.
//   v2 (CPA1_PC_NEED_CODE, §10.4): starts HELLO v2 with this code on a new
//      link_id (CPA1_CODE_CHECKING); the device and the PAKE check it. The
//      answer comes with the turns: READY, or NEED_CODE with code_wrong, or
//      code_failed after 3 wrong codes in a row. While ABORT(9) of a wrong
//      try is being delivered the state is HELLO with code_wrong set: the
//      device shows its new code only once it has the ABORT, so the code is
//      asked (NEED_CODE) only after that.
//   v1 (CPA1_PC_SAS, §10.7): compared in constant time with the SAS.
#define CPA1_PC_CODE_TRIES 3
#define CPA1_PC_ABORT_TRIES 6  // bursts that try to deliver ABORT(9) (§10.4)
typedef enum {
    CPA1_CODE_OK = 0,          // v1 correct: say «Код верный. Нажмите „Совпадает“ на устройстве»
    CPA1_CODE_WRONG,           // v1 wrong, another try (status.code_tries_left)
    CPA1_CODE_FAILED,          // v1 3rd wrong in a row: session aborted (ABORT(2), or CLOSE(2)
                               // after CONFIRMED); play one more burst to deliver it
    CPA1_CODE_FORMAT,          // not 6 digits: not counted as a try, nothing sent
    CPA1_CODE_NOT_NOW,         // no code is asked now (probe out / already typed / over)
    CPA1_CODE_CHECKING         // v2: HELLO v2 queued, say «Проверка кода…»
} cpa1_code_res_t;
cpa1_code_res_t cpa1_pc_enter_code(cpa1_pc_t* p, const char* typed);

// ---- one turn of §7.2
// Upper bound of a PC burst in samples (output buffer size).
size_t cpa1_pc_max_burst(void);
// My next burst, int16 mono 48 kHz. Returns the samples written (0 = no room
// or the session ended).
size_t cpa1_pc_build(cpa1_pc_t* p, int16_t* out, size_t cap);

// Search for the answer in the capture that starts right after my burst
// (x[0] = first sample after the mute). Call again with the same `scan` and
// a longer x while it returns CPA1_SCAN_MORE.
typedef enum {
    CPA1_SCAN_MORE = 0,        // need more samples (the caller watches T_REPLY / T_BURST_MAX)
    CPA1_SCAN_BURST,           // *rx holds a device burst (rx->ok may be false: not decodable)
    CPA1_SCAN_HDR_FAIL,        // not returned since v6.0 (an undecodable chirp only counts in
                               // scan.bad and the search goes on; at the end of the window
                               // pass hdr_fail = scan.bad > 0 to cpa1_pc_turn_end)
    CPA1_SCAN_ANSWER           // v6.0: the device's ANSWER to my CALL (call cpa1_pc_turn_end
                               // with rx = NULL, hdr_fail = false)
} cpa1_scan_res_t;

typedef struct {
    size_t search;             // where the chirp search continues
    bool   found;              // an up-chirp at pos
    size_t pos;
    size_t need;               // samples after pos for the whole burst (0 = header not read yet)
    // debug: what the search saw in this window
    unsigned chirps;           // up-chirps found (own echo and undecodable ones included)
    unsigned echoes;           // own bursts heard back (direction PC, or my CALL)
    unsigned bad;              // chirps whose frame / header did not decode
    float    r_snr;            // CALL phase: tone SNR of the last R frame tried, dB
    float    peak_dbfs;        // loudest sample of the window so far
    size_t   seen;             // samples of the window looked at
} cpa1_scan_t;

// Masks this receiver proposed to the device (for cpa1_receive()).
const uint8_t* const* cpa1_pc_rx_masks(const cpa1_pc_t* p);

void            cpa1_pc_scan_begin(cpa1_scan_t* s);
cpa1_scan_res_t cpa1_pc_scan(cpa1_pc_t* p, cpa1_scan_t* s, const int16_t* x, size_t n,
                             const cpa1_rx_t** rx);
// The caller's view of the deadline: true when nothing was found yet (then
// T_REPLY applies), false once a chirp is being received (T_BURST_MAX).
// The capture should never hold runs of exact digital zeros: the chirp search
// of firmware 0.3.42 (cpa1_find_burst) takes an all-zero window next to sound
// for a chirp. QtAudioBackend adds +-1 LSB dither and does not zero the input.
static inline bool cpa1_pc_scan_waiting(const cpa1_scan_t* s) { return !s->found; }

// Debug: how well the window x[0, n) matches the up-chirp. Returns the highest
// of the thresholds 0.25 (the one the scan uses), 0.18, 0.12, 0.08, 0.05 at
// which a chirp is found, 0 = none even at 0.05 (no device sound at all).
float cpa1_pc_chirp_peak(const int16_t* x, size_t n);

// End of a turn. `rx` = the answer (CPA1_SCAN_BURST), or NULL: nothing heard
// within T_REPLY. `hdr_fail` = a burst was heard but not decoded. Returns the
// pause before the next burst in ms (0 = right away), or -1 when the link is
// over (state LOST / ABORTED / CLOSED: see cpa1_pc_status()), or
// CPA1_PC_WAIT_CODE: state NEED_CODE, send nothing until cpa1_pc_enter_code()
// (then build the next burst right away).
#define CPA1_PC_WAIT_CODE (-2)
int    cpa1_pc_turn_end(cpa1_pc_t* p, const cpa1_rx_t* rx, bool hdr_fail);

void   cpa1_pc_status(const cpa1_pc_t* p, cpa1_pc_status_t* st);

// ---- tests only: the bytes written to the outgoing stream and not yet cut
// into blocks (records HELLO, REVEAL / CONFIRM, SEALED...).
size_t cpa1_pc_debug_unsent(const cpa1_pc_t* p, const uint8_t** data);

#ifdef __cplusplus
}
#endif
#endif
