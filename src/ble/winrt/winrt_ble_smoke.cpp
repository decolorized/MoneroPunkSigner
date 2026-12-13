// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Проверка родного Bluetooth LE Windows без Signer:
//   winrt_ble_smoke.exe            — 15 с поиска ColdPunk, затем соединение с
//                                    первым найденным: MTU, INFO, подписка TX
//   winrt_ble_smoke.exe AA:BB:…    — сразу соединение с этим адресом
// Сессию CPB1 не начинает (ничего не пишет в RX): на экране ColdPunk
// ничего не меняется, только соединение и разрыв.

#include "WinRtBle.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

using namespace MwBle::winrt_ble;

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

int main(int argc, char **argv)
{
    Uuid svc{}, rx{}, tx{}, info{};
    parseUuid("ac44b99c-f74b-4a07-8bda-81662550edd8", &svc);
    parseUuid("ac44b99c-f74b-4a07-8bda-81662550edd9", &rx);
    parseUuid("ac44b99c-f74b-4a07-8bda-81662550edda", &tx);
    parseUuid("ac44b99c-f74b-4a07-8bda-81662550eddb", &info);

    uint64_t addr = 0;
    std::mutex mx;
    if (argc > 1) {
        if (!addressFromString(argv[1], &addr)) {
            std::printf("bad address: %s\n", argv[1]);
            return 2;
        }
    } else {
        Scanner sc;
        Err e = Err::None;
        long hr = 0;
        std::atomic<int> stopped{-1};
        const bool ok = sc.start(svc,
            [&](const Advert &a) {
                const bool ours = a.hasService || a.name.rfind("ColdPunk ", 0) == 0;
                std::lock_guard<std::mutex> lk(mx);
                std::printf("%s %-24s rssi %4d%s\n", addressToString(a.address).c_str(), a.name.c_str(), a.rssi,
                            ours ? "  <- ColdPunk" : "");
                if (ours && !addr)
                    addr = a.address;
            },
            [&](int btError) { stopped = btError; }, &e, &hr);
        if (!ok) {
            std::printf("scan failed: %s (0x%08lx)\n", errName(e), (unsigned long)hr);
            return 1;
        }
        for (int i = 0; i < 150 && stopped < 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::lock_guard<std::mutex> lk(mx);
            if (addr && i > 20)
                break;
        }
        sc.stop();
        if (stopped >= 0) {
            std::printf("scan stopped by Windows, BluetoothError %d (1 = radio off)\n", stopped.load());
            return 1;
        }
        if (!addr) {
            std::printf("no ColdPunk found\n");
            return 1;
        }
    }

    std::printf("connecting to %s ...\n", addressToString(addr).c_str());
    std::atomic<int> result{0};
    Link::Callbacks cb;
    cb.opened = [&](int mtu, std::vector<uint8_t> v) {
        std::printf("opened: MTU %d, INFO %zu bytes:", mtu, v.size());
        for (uint8_t b : v) std::printf(" %02x", b);
        std::printf("\n  as text: %.*s\n", int(v.size()), reinterpret_cast<const char *>(v.data()));
        result = 1;
    };
    cb.notified = [&](std::vector<uint8_t> f) { std::printf("notify %zu bytes\n", f.size()); };
    cb.written = [] {};
    cb.mtuChanged = [](int m) { std::printf("MTU now %d\n", m); };
    cb.closed = [&](Err e, long hr) {
        std::printf("closed: %s (0x%08lx)\n", errName(e), (unsigned long)hr);
        result = 2;
    };
    Link link(cb);
    link.open(addr, svc, rx, tx, info, false);
    for (int i = 0; i < 300 && result == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (result == 1)
        std::this_thread::sleep_for(std::chrono::seconds(2));   // увидеть смену MTU
    link.close();
    std::printf(result == 1 ? "OK\n" : result == 0 ? "timeout\n" : "FAILED\n");
    return result == 1 ? 0 : 1;
}
