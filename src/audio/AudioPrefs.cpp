// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "AudioPrefs.h"

#include <QtGlobal>

#include <mutex>

#include "AudioLink.h"

namespace MwAudio {

namespace {
std::mutex s_mx;
AudioPrefs s_prefs;
std::function<void(const AudioPrefs &)> s_save;

int clampVolume(int pct)
{
    pct = qBound(10, pct, 100);
    return (pct + 5) / 10 * 10;
}
}

AudioPrefs audioPrefs()
{
    std::lock_guard<std::mutex> lk(s_mx);
    return s_prefs;
}

void setAudioPrefs(const AudioPrefs &prefs)
{
    std::function<void(const AudioPrefs &)> save;
    AudioPrefs p = prefs;
    p.maxVolumePct = clampVolume(p.maxVolumePct);
    {
        std::lock_guard<std::mutex> lk(s_mx);
        s_prefs = p;
        save = s_save;
    }
    if (save)
        save(p);
}

void setAudioPrefsStore(const std::function<AudioPrefs()> &load,
                        const std::function<void(const AudioPrefs &)> &save)
{
    AudioPrefs p = load ? load() : AudioPrefs{};
    p.maxVolumePct = clampVolume(p.maxVolumePct);
    std::lock_guard<std::mutex> lk(s_mx);
    s_prefs = p;
    s_save = save;
}

QString audioFormatKb(quint32 bytes)
{
    const double kb = bytes / 1024.0;
    return kb < 10.0 ? QStringLiteral("%1 KB").arg(kb, 0, 'f', 1)
                     : QStringLiteral("%1 KB").arg(int(kb));
}

QString audioProgressText()
{
    const AudioLink::Stats s = AudioLink::instance()->stats();
    if (s.state != AudioLink::Ready)
        return {};
    if (s.txProgress && s.txTotal)
        return QStringLiteral("Sending by sound: %1 of %2")
            .arg(audioFormatKb(s.txDone), audioFormatKb(s.txTotal));
    if (s.rxProgress && s.rxTotal)
        return QStringLiteral("Receiving by sound: %1 of %2")
            .arg(audioFormatKb(s.rxDone), audioFormatKb(s.rxTotal));
    return {};
}

} // namespace MwAudio
