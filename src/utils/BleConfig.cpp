// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "BleConfig.h"

#ifdef FEATHER_HAVE_BLE

#include "BlePrefs.h"
#include "utils/config.h"

void installBleConfig()
{
    static bool installed = false;
    if (installed)
        return;
    installed = true;

    MwBle::setBlePrefsStore(
        [] {
            MwBle::BlePrefs p;
            const int b = conf()->get(Config::bleBackend).toInt();
            p.backend = (b >= 0 && b <= 2) ? MwBle::Backend(b) : MwBle::Backend::Auto;
            p.helperCommand = conf()->get(Config::bleHelperCommand).toString();
            p.fastWrites = !conf()->get(Config::bleSafeWrites).toBool();   // default: fast (ble_link.md §6.6)
            p.pairing = conf()->get(Config::blePairing).toBool();           // ble_client.md §7.5, §13
            return p;
        },
        [](const MwBle::BlePrefs &p) {
            conf()->set(Config::bleBackend, int(p.backend));
            conf()->set(Config::bleHelperCommand, p.helperCommand);
            conf()->set(Config::bleSafeWrites, !p.fastWrites);
            conf()->set(Config::blePairing, p.pairing);
        });
}

#else

void installBleConfig() {}

#endif
