// Test only: the 0.3.38-0.3.39 device (dev_v1.c), without its header.
// cpa1_rx_t is the same in both firmware versions.
// SPDX-License-Identifier: MIT
#ifndef DEV_V1_H
#define DEV_V1_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { DEV_V1_LISTEN, DEV_V1_HANDSHAKE, DEV_V1_SAS, DEV_V1_READY, DEV_V1_ABORTED, DEV_V1_CLOSED };
void*  dev_v1_create(size_t (*handle)(const uint8_t*, size_t, uint8_t*, size_t));
void   dev_v1_destroy(void* d);
bool   dev_v1_on_burst(void* d, const cpa1_rx_t* r, uint32_t now_ms);
size_t dev_v1_build(void* d, int16_t* out, size_t cap);
const uint8_t* const* dev_v1_rx_masks(void* d);
void   dev_v1_answer(void* d, bool match);
int    dev_v1_state(void* d, char sas[8], uint8_t* abort_reason);
#ifdef __cplusplus
}
#endif
#endif
