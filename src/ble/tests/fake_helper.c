// A fake Bluetooth helper for test_ble_link (ble_client.md §5.6 protocol on
// stdin/stdout) with the DEVICE code of the firmware (src/cpb1/tests/device)
// instead of a radio (firmware 0.3.41, handshake v2). On every connection
// it writes the device's NEW code (the one on the device screen) to the file
// argv[1]; the test types it into the program.
//
// argv[2] = "pair=<file>": the device keeps paired PCs (§8.8) in <file> (its
// static key and the table, kept between helper processes) and the user
// "ticks «Запомнить этот ПК»" at once for every offer. If <file>.forget
// exists when a connection opens, the device forgets every PC first (and the
// marker goes).
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device/cpb1.h"
#include "device/link.h"

static const char* g_sas_file;
static cpb1_dev_t* g_dev;
static const char* g_pair_file;      // NULL: pairing off
static mw_pair_table_t g_pairs;

static void pairs_save(void) {
    FILE* f = fopen(g_pair_file, "wb");
    if (f) { fwrite(&g_pairs, sizeof g_pairs, 1, f); fclose(f); }
}
static void pairs_load(void);

static void dev_random(void* out, size_t n) {
    static unsigned s = 777;
    unsigned char* p = (unsigned char*)out;
    for (size_t i = 0; i < n; i++) { s = s * 1103515245u + 12345u; p[i] = (unsigned char)(s >> 16); }
}
static size_t dev_handle(const uint8_t* msg, size_t len, uint8_t* out, size_t cap) {
    size_t n = 0;
    if (len < 24) { mw_link_msg_build(0xFF, 7, NULL, 0, out, cap, &n); return n; }
    uint8_t cmd = msg[9], arg = msg[10];
    uint32_t pl = (uint32_t)msg[12] | ((uint32_t)msg[13] << 8) | ((uint32_t)msg[14] << 16) | ((uint32_t)msg[15] << 24);
    if (cmd == 0x01) mw_link_msg_build(0x81, arg, msg + 20, pl, out, cap, &n);
    else if (cmd == 0x03) mw_link_msg_build(0x83, 2, NULL, 0, out, cap, &n);
    else if (cmd == 0x04) {
        uint32_t k = 200000;
        uint8_t* tmp = (uint8_t*)malloc(k);
        for (uint32_t i = 0; i < k; i++) tmp[i] = (uint8_t)(i * 31);
        mw_link_msg_build(0x84, arg, tmp, k, out, cap, &n);
        free(tmp);
    } else mw_link_msg_build(0xFF, 1, NULL, 0, out, cap, &n);
    return n;
}

static void pairs_load(void) {
    FILE* f = fopen(g_pair_file, "rb");
    if (!f || fread(&g_pairs, sizeof g_pairs, 1, f) != 1) {
        memset(&g_pairs, 0, sizeof g_pairs);
        mw_pair_new_dev_key(&g_pairs, dev_random);
        pairs_save();
    }
    if (f) fclose(f);
    char marker[1024];
    snprintf(marker, sizeof marker, "%s.forget", g_pair_file);
    FILE* m = fopen(marker, "rb");
    if (m) { fclose(m); remove(marker); g_pairs.n = 0; pairs_save(); }
}

static void hexout(const uint8_t* b, size_t n) { for (size_t i = 0; i < n; i++) printf("%02x", b[i]); }
static size_t unhex(const char* h, uint8_t* out, size_t cap) {
    size_t n = 0;
    while (h[0] && h[1] && n < cap) {
        unsigned v; if (sscanf(h, "%2x", &v) != 1) break;
        out[n++] = (uint8_t)v; h += 2;
    }
    return n;
}

static void flush(void) {
    static uint8_t f[600];
    size_t n;
    if (g_pair_file) {               // the user ticks the box at once
        cpb1_status_t ps; cpb1_dev_status(g_dev, &ps);
        if (ps.pair_offer && !ps.pair_sent
            && mw_pair_add(&g_pairs, ps.pair_offer_pub, (const uint8_t*)ps.pair_offer_name, strlen(ps.pair_offer_name))) {
            pairs_save();
            cpb1_dev_set_pairs(g_dev, &g_pairs);
            cpb1_dev_pair_accept(g_dev, g_pairs.dev_pub);
        }
    }
    while ((n = cpb1_dev_next_frame(g_dev, f, 182)) > 0) {
        printf("{\"ev\":\"notify\",\"frame\":\""); hexout(f, n); printf("\"}\n");
    }
    cpb1_status_t st; cpb1_dev_status(g_dev, &st);
    if (cpb1_dev_drop_wanted(g_dev) && st.state != CPB1_S_IDLE) {
        cpb1_dev_disconnect(g_dev);
        printf("{\"ev\":\"closed\",\"why\":\"device ended (%u)\"}\n", st.end_reason);
    }
    fflush(stdout);
}

int main(int argc, char** argv) {
    g_sas_file = argc > 1 ? argv[1] : "sas.txt";
    if (argc > 2 && strncmp(argv[2], "pair=", 5) == 0) g_pair_file = argv[2] + 5;
    cpb1_port_t p; memset(&p, 0, sizeof p);
    p.handle = dev_handle; p.random = dev_random;
    g_dev = cpb1_dev_create(&p, CPB1_RX_WINDOW);
    const char* name = "ColdPunk 1A2B-3C4D";
    cpb1_dev_set_identity(g_dev, name, "1A2B-3C4D");
    printf("{\"ev\":\"hello\",\"version\":1,\"acks\":true}\n"); fflush(stdout);
    static char line[1 << 16];
    static uint8_t fr[600];
    while (fgets(line, sizeof line, stdin)) {
        if (strstr(line, "\"op\":\"scan\"")) {
            printf("{\"ev\":\"dev\",\"name\":\"%s\",\"handle\":\"AA:BB:CC:DD:EE:01\",\"rssi\":-55}\n", name);
        } else if (strstr(line, "\"op\":\"open\"")) {
            if (g_pair_file) { pairs_load(); cpb1_dev_set_pairs(g_dev, &g_pairs); }
            cpb1_dev_connect(g_dev, 185, 1000);
            cpb1_dev_subscribe(g_dev, true);
            cpb1_status_t st; cpb1_dev_status(g_dev, &st);   // the new code on the screen
            FILE* fp = fopen(g_sas_file, "w"); if (fp) { fputs(st.code, fp); fclose(fp); }
            uint8_t info[64]; size_t k = cpb1_info_value(name, false, info, sizeof info);
            printf("{\"ev\":\"open\",\"mtu\":185,\"info\":\""); hexout(info, k); printf("\"}\n");
        } else if (strstr(line, "\"op\":\"write\"")) {
            const char* h = strstr(line, "\"frame\":\"");
            if (h) {
                size_t n = unhex(h + 9, fr, sizeof fr);
                cpb1_dev_on_frame(g_dev, fr, n, 2000);
            }
            printf("{\"ev\":\"wrote\"}\n");
            flush();
        } else if (strstr(line, "\"op\":\"close\"")) {
            cpb1_dev_disconnect(g_dev);
        }
        fflush(stdout);
    }
    cpb1_dev_destroy(g_dev);
    return 0;
}
