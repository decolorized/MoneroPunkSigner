// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Связывает настройки Bluetooth-линка (MwBle::BlePrefs) с Config Feather.
// Без FEATHER_HAVE_BLE функция ничего не делает.

#ifndef FEATHER_BLECONFIG_H
#define FEATHER_BLECONFIG_H

// Вызывать до первого использования Bluetooth (MainWindow, Settings, мастер).
// Повторные вызовы безопасны.
void installBleConfig();

#endif // FEATHER_BLECONFIG_H
