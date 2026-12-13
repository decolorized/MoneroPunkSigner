// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Проверка родного Bluetooth LE Windows без Signer, с подробным журналом:
//   winrt_ble_smoke.exe [адрес] [--wwr]
// 1. 15 с поиска ColdPunk (или сразу адрес), соединение: MTU, INFO, подписка TX.
// 2. Сессия CPB1 (C-ядро Signer), версия по INFO:
//    2 (0.3.40+): введите здесь код с экрана устройства -> HELLO -> HELLO_R
//      -> CONFIRM (код проверяет устройство);
//    1 (0.3.39): HELLO -> HELLO_R -> REVEAL, код с экрана + «Совпадает».
// 3. После READY — PING по протоколу 3 и «Отключить».
// Каждый кадр печатается со временем от начала соединения: видно, на каком
// шаге оборвалось (код 5 на устройстве = таймаут или обрыв до кода).

#include "WinRtBle.h"

extern "C" {
#include "cpb1_pc.h"
#include "crypto/hash.h"
}

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace MwBle::winrt_ble;
using Clock = std::chrono::steady_clock;

static const char *errName(Err e)
{
    switch (e) {
    case Err::None: return "none";
    case Err::NoWinRt: return "no WinRT Bluetooth (Windows 10+ needed)";
    case Err::ScanStart: return "scan did not start";
    case Err::NotFound: return "device not found";
    case Err::Unreachable: return "unreachable";
    case Err::AccessDenied: return "access denied";
    case Err::NoService: return "no CPB1 service";
    case Err::NoCharacteristics: return "CPB1 characteristics missing";
    case Err::Gatt: return "GATT error";
    case Err::Lost: return "connection lost";
    }
    return "?";
}

static const char *pcStateName(cpb1_pc_state_t s)
{
    switch (s) {
    case CPB1_PC_HELLO: return "HELLO (waiting for HELLO_R)";
    case CPB1_PC_CODE: return "CODE (device shows the code)";
    case CPB1_PC_CONFIRM: return "CONFIRM (code accepted here, waiting for CONFIRMED)";
    case CPB1_PC_READY: return "READY";
    case CPB1_PC_ENDED: return "ENDED";
    }
    return "?";
}

static Clock::time_point g_t0 = Clock::now();
static std::mutex g_print;
static void logf(const char *fmt, ...)
{
    std::lock_guard<std::mutex> lk(g_print);
    const double t = std::chrono::duration<double>(Clock::now() - g_t0).count();
    std::printf("[%7.3f] ", t);
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
    std::fflush(stdout);
}
static std::string hexHead(const std::vector<uint8_t> &v, size_t max = 12)
{
    std::string s;
    char b[4];
    for (size_t i = 0; i < v.size() && i < max; ++i) {
        std::snprintf(b, sizeof b, "%02x", v[i]);
        s += b;
    }
    if (v.size() > max) s += "..";
    return s;
}
static uint32_t nowMs()
{
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_t0).count());
}

// События из пула потоков -> главный поток.
struct Ev {
    enum Kind { Opened, Notify, Written, Mtu, Closed, Code } kind = Opened;
    int mtu = 0;
    std::vector<uint8_t> data;
    Err err = Err::None;
    long hr = 0;
    std::string text;
};
static std::mutex g_mx;
static std::condition_variable g_cv;
static std::deque<Ev> g_q;
static void push(Ev e)
{
    { std::lock_guard<std::mutex> lk(g_mx); g_q.push_back(std::move(e)); }
    g_cv.notify_all();
}

static void put32(std::vector<uint8_t> &b, size_t off, uint32_t v)
{
    for (int i = 0; i < 4; ++i) b[off + i] = uint8_t(v >> (8 * i));
}
static std::vector<uint8_t> p3(uint8_t cmd, uint8_t arg, const std::string &payload)
{
    std::vector<uint8_t> m(20, 0);
    const uint8_t magic[8] = {0x4D, 0x57, 0x50, 0x4B, 0xC7, 0x3A, 0x5E, 0x91};
    std::memcpy(m.data(), magic, 8);
    m[8] = 3; m[9] = cmd; m[10] = arg;
    put32(m, 12, uint32_t(payload.size()));
    put32(m, 16, mw_crc32(m.data(), 16));
    m.insert(m.end(), payload.begin(), payload.end());
    std::vector<uint8_t> c(4);
    put32(c, 0, mw_crc32(m.data(), m.size()));
    m.insert(m.end(), c.begin(), c.end());
    return m;
}

int main(int argc, char **argv)
{
    Uuid svc{}, rx{}, tx{}, info{};
    parseUuid("ac44b99c-f74b-4a07-8bda-81662550edd8", &svc);
    parseUuid("ac44b99c-f74b-4a07-8bda-81662550edd9", &rx);
    parseUuid("ac44b99c-f74b-4a07-8bda-81662550edda", &tx);
    parseUuid("ac44b99c-f74b-4a07-8bda-81662550eddb", &info);

    uint64_t addr = 0;
    bool wwr = false;
    std::string advName;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--wwr") == 0)
            wwr = true;
        else if (!addressFromString(argv[i], &addr)) {
            std::printf("usage: winrt_ble_smoke [AA:BB:CC:DD:EE:FF] [--wwr]\n");
            return 2;
        }
    }
    if (!addr) {
        Scanner sc;
        Err e = Err::None;
        long hr = 0;
        std::atomic<int> stopped{-1};
        std::mutex mx;
        const bool ok = sc.start(svc,
            [&](const Advert &a) {
                const bool ours = a.hasService || cpb1_pc_name_valid(a.name.c_str());
                if (!ours)
                    return;
                std::lock_guard<std::mutex> lk(mx);
                if (!addr) {
                    logf("found %s \"%s\" rssi %d", addressToString(a.address).c_str(), a.name.c_str(), a.rssi);
                    addr = a.address;
                }
                if (a.address == addr && !a.name.empty())
                    advName = a.name;
            },
            [&](int btError) { stopped = btError; }, &e, &hr);
        if (!ok) {
            logf("scan failed: %s (0x%08lx)", errName(e), (unsigned long)hr);
            return 1;
        }
        logf("searching (open the Bluetooth screen on ColdPunk)...");
        for (int i = 0; i < 150 && stopped < 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::lock_guard<std::mutex> lk(mx);
            if (addr && !advName.empty())
                break;
        }
        sc.stop();
        if (stopped >= 0) {
            logf("scan stopped by Windows, BluetoothError %d (1 = radio off)", stopped.load());
            return 1;
        }
        if (!addr) {
            logf("no ColdPunk found");
            return 1;
        }
    }

    g_t0 = Clock::now();
    logf("connecting to %s (%s)...", addressToString(addr).c_str(), wwr ? "write without response" : "write with response");
    Link::Callbacks cb;
    cb.opened = [](int mtu, std::vector<uint8_t> v) { Ev e; e.kind = Ev::Opened; e.mtu = mtu; e.data = std::move(v); push(std::move(e)); };
    cb.notified = [](std::vector<uint8_t> f) { Ev e; e.kind = Ev::Notify; e.data = std::move(f); push(std::move(e)); };
    cb.written = [] { Ev e; e.kind = Ev::Written; push(std::move(e)); };
    cb.mtuChanged = [](int m) { Ev e; e.kind = Ev::Mtu; e.mtu = m; push(std::move(e)); };
    cb.trace = [](std::string t) { logf("   . %s", t.c_str()); };
    cb.closed = [](Err er, long hr) { Ev e; e.kind = Ev::Closed; e.err = er; e.hr = hr; push(std::move(e)); };
    Link link(cb);
    link.open(addr, svc, rx, tx, info, wwr);

    // Код с клавиатуры — отдельный поток.
    std::thread([] {
        char line[64];
        while (std::fgets(line, sizeof line, stdin)) {
            Ev e; e.kind = Ev::Code;
            e.text = line;
            push(std::move(e));
        }
    }).detach();

    cpb1_pc_t *pc = nullptr;
    int inFlight = 0;
    const int maxInFlight = wwr ? 6 : 1;
    cpb1_pc_state_t lastState = CPB1_PC_ENDED;
    bool pingSent = false, done = false, ok = false;
    uint8_t frame[600];
    std::function<void()> pump;
    pump = [&] {
        if (!pc) return;
        while (inFlight < maxInFlight) {
            const size_t n = cpb1_pc_next_frame(pc, frame, sizeof frame);
            if (!n) break;
            std::vector<uint8_t> v(frame, frame + n);
            logf("-> RX  %3zu B  %s", n, hexHead(v).c_str());
            if (!link.write(frame, n)) {
                logf("write failed to start");
                break;
            }
            ++inFlight;
        }
        cpb1_pc_status_t st;
        cpb1_pc_status(pc, &st);
        if (st.state != lastState) {
            lastState = st.state;
            logf("session: %s", pcStateName(st.state));
            if (st.state == CPB1_PC_CODE && st.hs_version == 2)
                logf(">>> TYPE THE 6-DIGIT CODE FROM THE DEVICE SCREEN HERE + Enter");
            else if (st.state == CPB1_PC_CODE)
                logf(">>> device \"%s\": press «Совпадает» there and TYPE THE 6-DIGIT CODE HERE + Enter", st.device_name);
            if (st.state == CPB1_PC_ENDED) {
                logf("session ended: %s, reason %u", cpb1_pc_error_text(st.error), st.reason);
            }
        }
        if (st.state == CPB1_PC_READY && !pingSent) {
            pingSent = true;
            const std::vector<uint8_t> m = p3(0x01, 7, "ping");
            logf("READY (device ID %s). Sending PING...", st.device_id);
            cpb1_pc_send(pc, m.data(), m.size());
            pump();
            return;
        }
        if (cpb1_pc_drop_wanted(pc) && inFlight == 0)
            done = true;
    };

    const auto deadline = Clock::now() + std::chrono::minutes(5);
    while (!done && Clock::now() < deadline) {
        Ev e;
        {
            std::unique_lock<std::mutex> lk(g_mx);
            if (!g_cv.wait_for(lk, std::chrono::milliseconds(200), [] { return !g_q.empty(); })) {
                if (pc) { cpb1_pc_tick(pc, nowMs()); pump(); }
                continue;
            }
            e = std::move(g_q.front());
            g_q.pop_front();
        }
        switch (e.kind) {
        case Ev::Opened: {
            char name[40] = {0};
            uint16_t w0 = 0, imtu = 0;
            uint8_t proto = 0, hs = 0;
            const int r = cpb1_pc_info_parse(e.data.data(), e.data.size(), name, sizeof name, &w0, &imtu, &proto, &hs);
            logf("opened: ATT MTU %d, INFO %zu B (%s): name \"%s\" handshake v%u W0 %u mtu %u proto %u", e.mtu, e.data.size(),
                 r == CPB1_INFO_OK ? "ok" : r == CPB1_INFO_NEWER ? "NEWER VERSION" : "NOT CPB1", name, hs, w0, imtu, proto);
            if (r != CPB1_INFO_OK) { done = true; break; }
            const std::string chosen = advName.empty() ? std::string(name) : advName;
            pc = cpb1_pc_create(nullptr, hs, chosen.c_str(), "smoke test", uint16_t(e.mtu), nowMs());
            if (!pc) { logf("cpb1_pc_create failed"); done = true; break; }
            pump();
            break;
        }
        case Ev::Notify:
            logf("<- TX  %3zu B  %s", e.data.size(), hexHead(e.data).c_str());
            if (pc) {
                cpb1_pc_on_frame(pc, e.data.data(), e.data.size(), nowMs());
                while (cpb1_pc_peek(pc)) {
                    std::vector<uint8_t> m(cpb1_pc_peek(pc));
                    cpb1_pc_recv(pc, m.data(), m.size());
                    if (m.size() >= 24 && m[9] == 0x81) {
                        logf("PING answered: \"%.*s\" -> OK, closing", int(m.size() - 24), reinterpret_cast<const char *>(m.data() + 20));
                        ok = true;
                        cpb1_pc_close(pc, 0);
                    } else if (m.size() >= 24) {
                        logf("protocol-3 message 0x%02x, %zu B", m[9], m.size());
                    }
                }
                pump();
            }
            break;
        case Ev::Written:
            if (inFlight > 0) --inFlight;
            pump();
            break;
        case Ev::Mtu:
            logf("MTU now %d", e.mtu);
            if (pc) cpb1_pc_set_mtu(pc, uint16_t(e.mtu));
            break;
        case Ev::Closed:
            logf("LINK CLOSED: %s (hr 0x%08lx)", errName(e.err), (unsigned long)e.hr);
            if (pc) cpb1_pc_link_lost(pc);
            done = true;
            break;
        case Ev::Code: {
            if (!pc) break;
            const cpb1_code_res_t r = cpb1_pc_enter_code(pc, e.text.c_str());
            cpb1_pc_status_t st;
            cpb1_pc_status(pc, &st);
            logf("code: %s", r == CPB1_CODE_OK ? "correct" : r == CPB1_CODE_WRONG ? "WRONG" :
                 r == CPB1_CODE_FAILED ? "wrong 3 times" : r == CPB1_CODE_FORMAT ? "need 6 digits" :
                 r == CPB1_CODE_SENT ? "sent, the device checks it" : "not now");
            if (r == CPB1_CODE_OK && !st.dev_confirmed)
                logf("now press «Совпадает» on the device");
            pump();
            break;
        }
        }
    }
    if (!done)
        logf("timeout (5 min)");
    link.close();
    if (pc) cpb1_pc_destroy(pc);
    logf(ok ? "RESULT: OK" : "RESULT: FAILED");
    std::printf("Press Enter to exit.\n");
    std::getchar();
    return ok ? 0 : 1;
}
