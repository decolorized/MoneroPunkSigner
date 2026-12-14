// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Настройки Bluetooth-линка (ble_client.md §13): какое радио, команда
// помощника, быстрая запись, привязка без кода. Хранение подключает приложение через
// setBlePrefsStore() (src/utils/BleConfig.cpp), как у звука.

#ifndef FEATHER_MWBLEPREFS_H
#define FEATHER_MWBLEPREFS_H

#include <QString>

#include <functional>
#include <memory>

namespace MwBle {

class BleRadio;

// System — Bluetooth ОС в самой программе: на Windows WinRtBleRadio (WinRT),
// на Linux/macOS QtBleRadio (Qt Bluetooth: BlueZ / Core Bluetooth). Значение 1
// раньше называлось Qt — в настройках хранится число, оно не менялось.
enum class Backend { Auto = 0, System = 1, Helper = 2, Qt = System };

struct BlePrefs {
    Backend backend = Backend::Auto;
    // Команда помощника (ble_client.md §5.6), например
    //   python3 "C:\tools\ble-courier\cpb1_courier.py" helper --coldpunk "C:\…\ColdPunk"
    QString helperCommand;
    bool    fastWrites = true;     // Write Without Response (только System; ble_link.md §6.6)
    // Привязка ПК без кода (прошивка 0.3.41, ble_client.md §7.5, §13): предлагать
    // устройству запомнить ПК и подключаться к привязанным без кода (BlePairing).
    bool    pairing = true;
};

BlePrefs blePrefs();
void     setBlePrefs(const BlePrefs &prefs);
void     setBlePrefsStore(const std::function<BlePrefs()> &load,
                          const std::function<void(const BlePrefs &)> &save);

// Есть ли в этой сборке системный Bluetooth (FEATHER_HAVE_WINRTBLE на Windows,
// FEATHER_HAVE_QTBLUETOOTH на Linux/macOS). Без него — только помощник.
bool haveSystemBluetooth();
inline bool haveQtBluetooth() { return haveSystemBluetooth(); }
// Радио по настройкам. Auto: на Windows всегда WinRT; на Linux/macOS Qt
// Bluetooth, если он видит адаптер или помощник не задан, иначе помощник.
// nullptr + error — ничего не подходит.
std::unique_ptr<BleRadio> makeRadio(const BlePrefs &prefs, QString *error);

// Строка прогресса текущей передачи по Bluetooth: «Sending by Bluetooth: 12 KB of 30 KB».
QString bleProgressText();
QString bleFormatKb(quint32 bytes);   // < 10 KB — один знак, иначе целое (§7.2)

} // namespace MwBle

#endif // FEATHER_MWBLEPREFS_H
