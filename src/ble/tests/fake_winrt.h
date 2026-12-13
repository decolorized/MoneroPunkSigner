// SPDX-License-Identifier: BSD-3-Clause
// Управление подделкой winrt_ble (fake_winrt.cpp) из test_winrt_radio.
#pragma once
#include <atomic>
void fakeWinRtConfigure(const char *sasFile, bool reject);
void fakeWinRtDropAfterWrites(int n);     // после n записей — «соединение пропало»
