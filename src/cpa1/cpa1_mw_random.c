// mw_random_bytes() for the PC build of the firmware crypto: crypto/pake.c
// (mw_pake_random_code with rnd = NULL) needs it. The PC never makes a code
// itself (the device shows it), but the symbol must link. OS generator via
// cpa1_os_random(). Its own file on purpose: a test that defines its own
// mw_random_bytes simply does not pull this object out of the library.
//
// SPDX-License-Identifier: MIT
#include "cpa1_pc.h"
#include "crypto/random.h"

#include <stdlib.h>

void mw_random_bytes(void* out, size_t len) {
    if (!cpa1_os_random(out, len)) abort();   // no randomness: never go on with zeros
}
