// ============================================================================
// CPB1 - the Bluetooth LE link, PC side.
//
// Normative description: ColdPunk tools/docs/ble_link.md (v2.1) and
// tools/docs/ble_client.md (v2.1). This is a C port of the reference client
// tools/ble_link/cpb1_client.py: transport frames, credits, the record
// stream, the session, SEALED records with protocol 3 inside and the
// progress "X of Y".
//
// Two handshakes, chosen by INFO byte 4 (ble_link.md §5.3):
//   2 (firmware 0.3.40+): the user types the code from the device screen
//     BEFORE HELLO; HELLO / HELLO_R / CONFIRM run a PAKE with it (CPace on
//     X25519, crypto/pake.h) and the DEVICE checks the PC's confirmation.
//     A wrong code ends the connection (ABORT 9); the program reconnects for
//     the next try (client §7.2).
//   2 + pairing (firmware 0.3.41, ble_link.md §8.8, optional): after a code
//     session the PC offers its static key (PAIR_OFFER); when the user ticks
//     «Запомнить этот ПК» the device answers PAIRED with its static key. Later
//     connections send a paired HELLO instead of asking for the code
//     (cpb1_pc_use_pairing), both sides prove their static keys.
//   1 (firmware 0.3.39): commit + SAS, the code typed on the PC is compared
//     here, «Совпадает» on the device (ble_link.md §8.7).
//
// Platform independent C (C99): no radio, no threads, no clock. The program
// (MoneroPunkSigner: src/ble/BleLink) gives it every TX notification
// (cpb1_pc_on_frame), writes what cpb1_pc_next_frame() returns to RX, calls
// cpb1_pc_tick() now and then and drops the connection when
// cpb1_pc_drop_wanted() says so.
//
// The crypto is the device's own code (src/cpa1/crypto, copied from the
// ColdPunk firmware): X25519 + Elligator2 (PAKE), ChaCha20-Poly1305,
// HKDF-SHA256, SHA-256/512.
//
// One cpb1_pc_t = one connection = one session (ble_link.md §8.4).
// Not thread safe: call everything from one thread or under one lock.
//
// SPDX-License-Identifier: MIT
// ============================================================================
#ifndef MW_CPB1_PC_H
#define MW_CPB1_PC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------- constants (ble_link.md, ble_client.md)
#define CPB1_PC_W0            4096u      // both sides may send this before the first CREDIT (§6.3)
#define CPB1_PC_MAX_BODY      300000u    // record body limit (§7.1)
#define CPB1_PC_RX_WINDOW     (CPB1_PC_MAX_BODY + 64u)   // what the PC grants the device (§6.3)
#define CPB1_PC_MTU_MIN       23u
#define CPB1_PC_MTU_MAX       517u
#define CPB1_PC_T_HELLO_R_MS  10000u     // HELLO -> HELLO_R (client §3.3)
#define CPB1_PC_T_CODE_MS     115000u    // v2: connected -> code typed (device waits 120 s)
#define CPB1_PC_T_CONFIRMED_MS 10000u    // v2: CONFIRM -> CONFIRMED (client §3.3)
#define CPB1_PC_T_CODE1_MS    125000u    // v1: REVEAL -> code typed AND CONFIRMED
#define CPB1_PC_CODE_TRIES    3          // v1: wrong codes before ABORT(2); v2: connections (§7.2)
#define CPB1_PC_PROG_MAX      32         // program name bytes in HELLO
#define CPB1_PC_NAME_MAX      24         // device name in HELLO_R
#define CPB1_PC_INBOX_MAX     64         // protocol-3 messages waiting for the program
#define CPB1_PC_PROGRESS_MIN  1024u      // progress only for messages from 1 KiB (§7.2)

// GATT (ble_link.md §5.1)
#define CPB1_PC_UUID_SVC  "ac44b99c-f74b-4a07-8bda-81662550edd8"
#define CPB1_PC_UUID_RX   "ac44b99c-f74b-4a07-8bda-81662550edd9"   // write / write without response
#define CPB1_PC_UUID_TX   "ac44b99c-f74b-4a07-8bda-81662550edda"   // notify
#define CPB1_PC_UUID_INFO "ac44b99c-f74b-4a07-8bda-81662550eddb"   // read

// ABORT / CLOSE reasons (§8.2)
#define CPB1_PC_R_NORMAL   0
#define CPB1_PC_R_COMMIT   1
#define CPB1_PC_R_USER     2
#define CPB1_PC_R_VERSION  3
#define CPB1_PC_R_SCREEN   4
#define CPB1_PC_R_TIMEOUT  5
#define CPB1_PC_R_CRYPTO   6
#define CPB1_PC_R_FORMAT   7
#define CPB1_PC_R_NAME     8
#define CPB1_PC_R_CODE     9          // v2: wrong code (tag_dev / tag_pc did not match)
#define CPB1_PC_R_PAIR    10          // 0.3.41: paired HELLO unknown / not proved (§8.8)

// INFO flags (byte 5) and CONFIRMED features (byte after the ID), 0.3.41
#define CPB1_PC_INFO_PAIR    0x02     // the device takes paired HELLOs and PAIR_OFFER
#define CPB1_PC_FEAT_PAIR    0x01     // this session may send PAIR_OFFER
#define CPB1_PC_FEAT_PAIRED  0x02     // this session was opened with the pairing keys
#define CPB1_PC_PAIR_DEVS    8        // device keys tried with one paired HELLO
#define CPB1_PC_PC_NAME_MAX  32

// Fills `out` with `n` bytes from the OS random generator (src/cpa1/cpa1_os_random.c).
typedef bool (*cpb1_random_fn)(void* out, size_t n);

typedef struct {
    cpb1_random_fn random;     // NULL: cpa1_os_random()
    void* (*alloc)(size_t n);  // NULL: malloc
    void  (*free)(void* p);    // NULL: free
} cpb1_pc_port_t;

typedef enum {
    CPB1_PC_HELLO = 0,         // HELLO queued, waiting for HELLO_R (v1: right after create;
                               // v2: after the code was typed: «Проверка кода…»)
    CPB1_PC_CODE,              // the user types the code from the device screen (cpb1_pc_enter_code).
                               // v2: right after create, nothing but CREDIT sent yet.
                               // v1: REVEAL sent; then «Совпадает» on the device
    CPB1_PC_READY,             // session confirmed: protocol 3 runs
    CPB1_PC_ENDED,             // the session is over (status.error says why)
    CPB1_PC_CONFIRM            // v2: tag_dev was right, CONFIRM sent, waiting for CONFIRMED
} cpb1_pc_state_t;

// Why the session ended (client §8). The UI text belongs to the program.
typedef enum {
    CPB1_PC_OK = 0,            // not ended / closed by us normally
    CPB1_PC_E_TRANSPORT,       // bad frame, seq, credit, record (CLOSE(7) frame sent, §6.5)
    CPB1_PC_E_ABORT,           // the device sent ABORT (status.reason)
    CPB1_PC_E_WRONG_DEVICE,    // HELLO_R name or CONFIRMED ID is not the chosen device
    CPB1_PC_E_REJECTED,        // «Не совпадает» on the device (ABORT 2)
    CPB1_PC_E_CRYPTO,          // tag / counter / bad key / plain record after CONFIRMED
    CPB1_PC_E_TIMEOUT,         // T_HELLO_R or T_CODE
    CPB1_PC_E_CLOSED,          // the device closed (CLOSE frame or SEALED{CLOSE}, status.reason)
    CPB1_PC_E_CODE,            // the code was typed wrong 3 times (ABORT 2 sent)
    CPB1_PC_E_CANCELLED,       // cpb1_pc_close() before READY (ABORT 2 sent)
    CPB1_PC_E_LOST,            // cpb1_pc_link_lost(): the radio link dropped
    CPB1_PC_E_VERSION,         // the device speaks another CPB1 / protocol version (ABORT 3)
    CPB1_PC_E_WRONG_CODE,      // v2: wrong code (tag_dev did not match: ABORT 9 sent, or the
                               // device sent ABORT 9). A new connection = a new code (§7.2)
    CPB1_PC_E_UNPAIRED,        // paired HELLO: the device does not know this PC (ABORT 10, or
                               // ABORT 3 from 0.3.40): forget it, connect again with the code
    CPB1_PC_E_PAIR_FAIL        // paired HELLO: tag_dev matched none of the kept device keys
                               // (ABORT 10 sent): NOT the paired device, no fallback to the code
} cpb1_pc_error_t;

typedef struct {
    cpb1_pc_state_t state;
    cpb1_pc_error_t error;
    uint8_t  reason;           // ABORT / CLOSE code from the device, or the one we sent
    uint8_t  hs_version;       // 1 or 2
    char     sas[8];           // v1: "791840" only after the code was typed correctly, else ""
    char     device_name[CPB1_PC_NAME_MAX + 1];   // from HELLO_R
    char     device_id[17];    // from CONFIRMED ("1A2B-3C4D", "" without an eFuse key)
    bool     code_ok;          // typed correctly (v2: tag_dev matched)
    // pairing (0.3.41, §8.8)
    uint8_t  features;         // CONFIRMED features byte (0 before 0.3.41)
    bool     paired;           // this session was opened with the pairing keys (no code)
    int      paired_dev;       // index of the device key that matched (-1: none)
    bool     pair_offered;     // PAIR_OFFER went out in this session
    bool     pair_new;         // PAIRED arrived: cpb1_pc_take_paired() gives the key
    bool     dev_confirmed;    // SEALED{CONFIRMED} opened (v1: held until the code is typed)
    uint8_t  code_tries_left;  // v1 only
    uint32_t link_id;
    uint16_t mtu;
    // progress of the record moving now (§7.2), bytes of the protocol-3 message
    bool     rx_prog;  uint32_t rx_done, rx_total;
    bool     tx_prog;  uint32_t tx_done, tx_total;
    // counters for the diagnostics line
    uint64_t bytes_tx, bytes_rx;      // stream bytes
    uint32_t frames_tx, frames_rx;
    unsigned outstanding;             // protocol-3 requests without an answer yet
    unsigned inbox;                   // messages waiting in cpb1_pc_recv()
    bool     waiting_credit;          // data queued but the device's window is full
} cpb1_pc_status_t;

typedef struct cpb1_pc cpb1_pc_t;

// A new connection to `chosen_name` (the name picked in the scan list, it is
// compared with HELLO_R exactly; in v2 it is also part of the PAKE).
// `hs_version` = INFO byte 4 (1 or 2, cpb1_pc_info_parse). `program` = the
// program name shown on the device (printable ASCII recommended, cut to 32
// bytes). `mtu` = negotiated ATT MTU (23..517). Call it right after the TX
// notifications were switched on (§5.2). Queues CREDIT(0, RX_WINDOW); v1
// also HELLO, v2 waits in CPB1_PC_CODE for cpb1_pc_enter_code(). About 1 MB
// of buffers. NULL: no memory / no randomness / bad arguments.
cpb1_pc_t* cpb1_pc_create(const cpb1_pc_port_t* port, uint8_t hs_version, const char* chosen_name,
                          const char* program, uint16_t mtu, uint32_t now_ms);
// Tests (appendix A.0 / A.1): fixed secret (v2 y_pc, v1 sk_pc), nonce_pc,
// link_id. NULLs / 0 = random.
cpb1_pc_t* cpb1_pc_create_ex(const cpb1_pc_port_t* port, uint8_t hs_version, const char* chosen_name,
                             const char* program, uint16_t mtu, uint32_t now_ms,
                             const uint8_t secret[32], const uint8_t nonce_pc[16], uint32_t link_id);
void       cpb1_pc_destroy(cpb1_pc_t* p);     // wipes keys and buffers

// ---- pairing (0.3.41, ble_link.md §8.8, client §7.5)
typedef struct {
    const uint8_t* pc_priv;                 // this PC's static X25519 secret (32); NULL: no pairing
    const char*    pc_name;                 // shown with the offer on the device (ASCII, <= 32)
    bool           offer;                   // code session: PAIR_OFFER when CONFIRMED has FEAT_PAIR
    const uint8_t (*dev_pubs)[32];          // paired connect: kept device keys to try
    int            n_devs;                  // 0: ask for the code; > 0: paired HELLO now
} cpb1_pc_pairing_t;
// Right after cpb1_pc_create (v2, INFO has CPB1_PC_INFO_PAIR, state CODE).
// n_devs > 0: the paired HELLO is queued at once (state HELLO, no code).
// The secret given to cpb1_pc_create_ex is used as e_pc then (tests).
// False: not now / bad arguments (nothing changes).
bool       cpb1_pc_use_pairing(cpb1_pc_t* p, const cpb1_pc_pairing_t* pair);
// The device sent PAIRED (status.pair_new): its static key, once. False: none.
bool       cpb1_pc_take_paired(cpb1_pc_t* p, uint8_t dev_pub[32]);
// INFO byte 5 (flags), 0 when the value is too short.
uint8_t    cpb1_pc_info_flags(const uint8_t* v, size_t n);
// This PC's public key and the pc_id the device shows (first bytes).
void       cpb1_pc_pair_pub(const uint8_t pc_priv[32], uint8_t pc_pub[32], uint8_t pc_id[8]);

// The MTU changed (some stacks report it after the connection).
void       cpb1_pc_set_mtu(cpb1_pc_t* p, uint16_t mtu);

// ---- radio side
// One TX notification = one frame (§6.1).
void       cpb1_pc_on_frame(cpb1_pc_t* p, const uint8_t* f, size_t n, uint32_t now_ms);
// The next frame to write to RX (CREDIT, DATA or CLOSE), 0 = nothing now
// (nothing queued or the device's credit is used up). `cap` >= MTU - 3.
size_t     cpb1_pc_next_frame(cpb1_pc_t* p, uint8_t* out, size_t cap);
// Timeouts (T_CODE, T_HELLO_R, T_CONFIRMED; v1 T_CODE1). Call every 100..500 ms.
void       cpb1_pc_tick(cpb1_pc_t* p, uint32_t now_ms);
// The radio link dropped.
void       cpb1_pc_link_lost(cpb1_pc_t* p);
// The session ended and everything that could be sent was handed out by
// cpb1_pc_next_frame(): disconnect now.
bool       cpb1_pc_drop_wanted(const cpb1_pc_t* p);

// ---- the code (§8.1, §8.4): typed from the DEVICE screen; spaces and other
// non-digits are ignored.
//   v2: the code goes into the PAKE and HELLO is queued: CPB1_CODE_SENT,
//       state HELLO («Проверка кода…»). Whether it was right shows later:
//       READY, or ENDED with CPB1_PC_E_WRONG_CODE.
//   v1: compared here in constant time with the SAS.
typedef enum {
    CPB1_CODE_OK = 0,          // v1 correct: «Код верный. Нажмите „Совпадает“ на устройстве»
    CPB1_CODE_WRONG,           // v1 wrong, another try (status.code_tries_left)
    CPB1_CODE_FAILED,          // v1 3rd wrong in a row: ABORT(2) queued, session ended
    CPB1_CODE_FORMAT,          // not 6 digits: not counted as a try, nothing sent
    CPB1_CODE_NOT_NOW,         // not waiting for a code / session over
    CPB1_CODE_SENT             // v2: HELLO queued, the device checks the code
} cpb1_code_res_t;
cpb1_code_res_t cpb1_pc_enter_code(cpb1_pc_t* p, const char* typed);

// ---- protocol 3 (§9): whole messages, as over USB
// Queues one message (header + payload + CRC). Before READY it waits in the
// queue (no SEALED before CONFIRMED and the right code, §8.4). False:
// session over / message too long / no room.
bool       cpb1_pc_send(cpb1_pc_t* p, const uint8_t* msg, size_t n);
size_t     cpb1_pc_peek(const cpb1_pc_t* p);              // length of the next message, 0 = none
size_t     cpb1_pc_recv(cpb1_pc_t* p, uint8_t* out, size_t cap);   // 0 = none or cap too small

// Ends the session: before READY ABORT(reason) (Cancel = 2), after READY
// SEALED{CLOSE(reason)} (0 = «Отключить»). Hand out the frames, then drop.
void       cpb1_pc_close(cpb1_pc_t* p, uint8_t reason);

void       cpb1_pc_status(const cpb1_pc_t* p, cpb1_pc_status_t* st);

// ---- helpers
// "ColdPunk XXXX-XXXX" / "ColdPunk XXXX" / "ColdPunk ?XXXX" (§4.2).
bool       cpb1_pc_name_valid(const char* name);
// The ID part of a name with ID ("1A2B-3C4D"), "" for the other two kinds.
// False: not a ColdPunk name.
bool       cpb1_pc_name_id(const char* name, char out[10]);
// The INFO characteristic (§5.3). `name` (may be NULL) gets the name,
// `hs` the handshake version (1 or 2). Pointers may be NULL.
#define CPB1_INFO_OK        0
#define CPB1_INFO_NOT_CPB1 -1     // «Это не ColdPunk»
#define CPB1_INFO_NEWER    -2     // handshake version not 1 or 2: «Обновите программу»
int        cpb1_pc_info_parse(const uint8_t* v, size_t n, char* name, size_t cap,
                           uint16_t* w0, uint16_t* mtu, uint8_t* proto, uint8_t* hs);
const char* cpb1_pc_error_text(cpb1_pc_error_t e);   // short English text for logs

#ifdef __cplusplus
}
#endif
#endif
