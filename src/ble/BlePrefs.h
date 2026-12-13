// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Настройки Bluetooth-линка (ble_client.md §13): какое радио, команда
// помощника, быстрая запись. Хранение подключает приложение через
// setBlePrefsStore() (src/utils/BleConfig.cpp), как у звука.

#ifndef FEATHER_MWBLEPREFS_H
#define FEATHER_MWBLEPREFS_H

#include <QString>

#include <functional>
#include <memory>

namespace MwBle {

class BleRadio;

enum class Backend { Auto = 0, Qt = 1, Helper = 2 };

struct BlePrefs {
    Backend backend = Backend::Auto;
    // Команда помощника (ble_client.md §5.6), например
    //   python3 "C:\tools\ble-courier\cpb1_courier.py" helper --coldpunk "C:\…\ColdPunk"
    QString helperCommand;
    bool    fastWrites = false;    // Write Without Response (только Qt Bluetooth)
};

BlePrefs blePrefs();
void     setBlePrefs(const BlePrefs &prefs);
void     setBlePrefsStore(const std::function<BlePrefs()> &load,
                          const std::function<void(const BlePrefs &)> &save);

// Есть ли в этой сборке Qt Bluetooth (FEATHER_HAVE_QTBLUETOOTH).
bool haveQtBluetooth();
// Радио по настройкам. Auto: Qt Bluetooth, если он есть и видит адаптер,
// иначе помощник, если задана команда. nullptr + error — ничего не подходит.
std::unique_ptr<BleRadio> makeRadio(const BlePrefs &prefs, QString *error);

// Строка прогресса текущей передачи по Bluetooth: «Sending by Bluetooth: 12 KB of 30 KB».
QString bleProgressText();
QString bleFormatKb(quint32 bytes);   // < 10 KB — один знак, иначе целое (§7.2)

} // namespace MwBle

#endif // FEATHER_MWBLEPREFS_H
