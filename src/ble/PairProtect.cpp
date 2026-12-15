// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// PairProtect: реестр защит и выбор (pairing.py choose_protection). См. PairProtect.h.

#include "PairProtect.h"

#include <QCoreApplication>
#include <QMap>

#include <mutex>

namespace MwBle {

namespace detail {
#ifndef FEATHER_PAIRPROTECT_WIN
std::shared_ptr<PairProtect> makeDpapi() { return nullptr; }
std::shared_ptr<PairProtect> makeTpm(std::shared_ptr<PairProtect>) { return nullptr; }
#endif
#if !defined(FEATHER_PAIRPROTECT_DBUS) && !defined(FEATHER_PAIRPROTECT_MAC)
std::shared_ptr<PairProtect> makeKeyring() { return nullptr; }
#endif
}

namespace {

std::recursive_mutex s_mx;
QMap<QString, std::shared_ptr<PairProtect>> s_real;
QMap<QString, std::shared_ptr<PairProtect>> s_override;
bool s_made = false;

void makeAll()
{
    if (s_made)
        return;
    s_made = true;
    auto dpapi = detail::makeDpapi();
    if (dpapi) {
        s_real.insert(QStringLiteral("dpapi"), dpapi);
        if (auto tpm = detail::makeTpm(dpapi))
            s_real.insert(QStringLiteral("tpm"), tpm);
    }
    if (auto kr = detail::makeKeyring())
        s_real.insert(QStringLiteral("keyring"), kr);
}

} // namespace

PairProtect *pairProtect(const QString &name)
{
    std::lock_guard<std::recursive_mutex> lk(s_mx);
    if (s_override.contains(name))
        return s_override.value(name).get();
    makeAll();
    return s_real.value(name).get();
}

void setPairProtectOverride(const QString &name, std::shared_ptr<PairProtect> p)
{
    std::lock_guard<std::recursive_mutex> lk(s_mx);
    if (p)
        s_override.insert(name, p);
    else
        s_override.remove(name);
}

int pairProtectRank(const QString &name)
{
    if (name == QLatin1String("none")) return 0;
    if (name == QLatin1String("keyring") || name == QLatin1String("dpapi")) return 1;
    if (name == QLatin1String("tpm")) return 2;
    return -1;
}

QString pairProtectTitle(const QString &name)
{
    if (name == QLatin1String("tpm")) return QStringLiteral("TPM + DPAPI");
    if (name == QLatin1String("dpapi")) return QStringLiteral("DPAPI");
    if (name == QLatin1String("keyring"))
#ifdef Q_OS_MACOS
        return QStringLiteral("macOS Keychain");
#else
        return QStringLiteral("OS keyring");
#endif
    if (name == QLatin1String("none")) return QStringLiteral("none");
    return name;
}

QString choosePairProtection(const QString &wantIn, QString *error)
{
    const QString want = wantIn.trimmed().isEmpty() ? QStringLiteral("auto") : wantIn.trimmed().toLower();
    if (want == QLatin1String("none"))
        return want;
    if (want != QLatin1String("auto")) {
        if (pairProtectRank(want) < 1) {
            if (error) *error = QStringLiteral("COLDPUNK_PAIRING_PROTECT=%1: use auto, tpm, dpapi, keyring or none").arg(want);
            return {};
        }
        PairProtect *p = pairProtect(want);
        if (!p || !p->available()) {
            if (error) *error = QStringLiteral("pairing protection %1 is not available on this PC").arg(want);
            return {};
        }
        return want;
    }
#ifdef Q_OS_WIN
    const char *order[] = {"tpm", "dpapi"};
#else
    const char *order[] = {"keyring"};
#endif
    for (const char *n : order) {
        PairProtect *p = pairProtect(QString::fromLatin1(n));
        if (p && p->available())
            return QString::fromLatin1(n);
    }
    return QStringLiteral("none");
}

} // namespace MwBle
