// A fake Bluetooth helper for test_ble_link (ble_client.md §5.6 protocol on
// stdin/stdout) with the DEVICE code of the firmware (src/cpb1/tests/device)
// instead of a radio. It writes the device's code to the file argv[1] and
// presses «Совпадает» at once, so the program must hold CONFIRMED until the
// code is typed (ble_link.md §8.4). argv[2] = "reject": «Не совпадает».
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device/cpb1.h"
#include "device/link.h"

static const char* g_sas_file;
static int g_reject;
static cpb1_dev_t* g_dev;
static int g_sas_done;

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
    while ((n = cpb1_dev_next_frame(g_dev, f, 182)) > 0) {
        printf("{\"ev\":\"notify\",\"frame\":\""); hexout(f, n); printf("\"}\n");
    }
    cpb1_status_t st; cpb1_dev_status(g_dev, &st);
    if (st.state == CPB1_S_SAS && !g_sas_done) {
        g_sas_done = 1;
        FILE* fp = fopen(g_sas_file, "w"); if (fp) { fputs(st.sas, fp); fclose(fp); }
        cpb1_dev_user_answer(g_dev, !g_reject);
        flush();
        return;
    }
    if (cpb1_dev_drop_wanted(g_dev) && st.state != CPB1_S_IDLE) {
        cpb1_dev_disconnect(g_dev);
        printf("{\"ev\":\"closed\",\"why\":\"device ended (%u)\"}\n", st.end_reason);
    }
    fflush(stdout);
}

int main(int argc, char** argv) {
    g_sas_file = argc > 1 ? argv[1] : "sas.txt";
    g_reject = argc > 2 && strcmp(argv[2], "reject") == 0;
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
            g_sas_done = 0;
            cpb1_dev_connect(g_dev, 185, 1000);
            cpb1_dev_subscribe(g_dev, true);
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
