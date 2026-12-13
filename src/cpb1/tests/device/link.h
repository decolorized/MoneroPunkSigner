// Test stand-in for the firmware's transfer/link.h: only what cpb1_link.c
// uses (building a protocol-3 LOG message). The real header pulls in the whole
// wallet; the PC program does not need it. Implementation: link_stub.c.
// SPDX-License-Identifier: MIT
#ifndef MW_LINK_STUB_H
#define MW_LINK_STUB_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
typedef enum { MW_OK = 0, MW_ERR_TOO_MANY = 1 } mw_err_t;
#define MW_LINK_EVT_LOG   0x90
#define MW_LINK_OVERHEAD  24
mw_err_t mw_link_msg_build(uint8_t cmd, uint8_t arg, const uint8_t* payload,
                           uint32_t len, uint8_t* out, size_t cap, size_t* out_len);
#endif
