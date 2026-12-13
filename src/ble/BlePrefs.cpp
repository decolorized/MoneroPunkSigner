// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "BlePrefs.h"

#include <QCoreApplication>

#include <mutex>

#include "BleLink.h"
#include "HelperBleRadio.h"
#ifdef FEATHER_HAVE_WINRTBLE
#include "WinRtBleRadio.h"
#endif
#ifdef FEATHER_HAVE_QTBLUETOOTH
#include "QtBleRadio.h"
#endif

namespace MwBle {

namespace {
std::mutex s_mx;
BlePrefs s_prefs;
std::function<void(const BlePrefs &)> s_save;
QString trc(const char *s) { return QCoreApplication::translate("MwBle", s); }
}

BlePrefs blePrefs()
{
    std::lock_guard<std::mutex> lk(s_mx);
    return s_prefs;
}

void setBlePrefs(const BlePrefs &prefs)
{
    std::function<void(const BlePrefs &)> save;
    {
        std::lock_guard<std::mutex> lk(s_mx);
        s_prefs = prefs;
        save = s_save;
    }
    if (save)
        save(prefs);
}

void setBlePrefsStore(const std::function<BlePrefs()> &load, const std::function<void(const BlePrefs &)> &save)
{
    const BlePrefs p = load ? load() : BlePrefs{};
    std::lock_guard<std::mutex> lk(s_mx);
    s_prefs = p;
    s_save = save;
}

bool haveSystemBluetooth()
{
#if defined(FEATHER_HAVE_WINRTBLE) || defined(FEATHER_HAVE_QTBLUETOOTH)
    return true;
#else
    return false;
#endif
}

std::unique_ptr<BleRadio> makeRadio(const BlePrefs &prefs, QString *error)
{
    auto helper = [&]() -> std::unique_ptr<BleRadio> {
        QString program;
        QStringList args;
        if (!HelperBleRadio::splitCommand(prefs.helperCommand, &program, &args)) {
            if (error)
                *error = trc("Set the Bluetooth helper command in Settings → ColdPunk "
                             "(for example: python3 cpb1_courier.py helper).");
            return nullptr;
        }
        return std::make_unique<HelperBleRadio>(program, args);
    };
#if defined(FEATHER_HAVE_WINRTBLE)
    if (prefs.backend != Backend::Helper)
        return std::make_unique<WinRtBleRadio>(prefs.fastWrites);
    return helper();
#elif defined(FEATHER_HAVE_QTBLUETOOTH)
    if (prefs.backend == Backend::System)
        return std::make_unique<QtBleRadio>(prefs.fastWrites);
    if (prefs.backend == Backend::Auto) {
        if (QtBleRadio::available() || prefs.helperCommand.trimmed().isEmpty())
            return std::make_unique<QtBleRadio>(prefs.fastWrites);
    }
    return helper();
#else
    if (prefs.backend == Backend::System) {
        if (error)
            *error = trc("This build has no system Bluetooth support. Choose the helper in Settings → ColdPunk.");
        return nullptr;
    }
    return helper();
#endif
}

QString bleFormatKb(quint32 bytes)
{
    const double kb = bytes / 1024.0;
    return kb < 10.0 ? QStringLiteral("%1 KB").arg(kb, 0, 'f', 1) : QStringLiteral("%1 KB").arg(int(kb));
}

QString bleProgressText()
{
    const BleLink::Stats s = BleLink::instance()->stats();
    if (s.state != BleLink::Ready)
        return {};
    if (s.txProgress && s.txTotal)
        return QStringLiteral("Sending by Bluetooth: %1 of %2").arg(bleFormatKb(s.txDone), bleFormatKb(s.txTotal));
    if (s.rxProgress && s.rxTotal)
        return QStringLiteral("Receiving by Bluetooth: %1 of %2").arg(bleFormatKb(s.rxDone), bleFormatKb(s.rxTotal));
    return {};
}

} // namespace MwBle
