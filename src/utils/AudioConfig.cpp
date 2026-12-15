// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "AudioConfig.h"

#ifdef FEATHER_HAVE_AUDIO

#include "AudioLink.h"
#include "AudioPrefs.h"
#include "utils/config.h"

void installAudioConfig()
{
    static bool installed = false;
    if (installed)
        return;
    installed = true;

    // журнал отладки звука и записи WAV — рядом с settings.json
    MwAudio::AudioLink::instance()->setDebugDir(Config::defaultConfigDir().path());

    MwAudio::setAudioPrefsStore(
        [] {
            MwAudio::AudioPrefs p;
            p.inputId = conf()->get(Config::audioInputDevice).toString().toUtf8();
            p.outputId = conf()->get(Config::audioOutputDevice).toString().toUtf8();
            p.maxVolumePct = conf()->get(Config::audioMaxVolume).toInt();
            return p;
        },
        [](const MwAudio::AudioPrefs &p) {
            conf()->set(Config::audioInputDevice, QString::fromUtf8(p.inputId));
            conf()->set(Config::audioOutputDevice, QString::fromUtf8(p.outputId));
            conf()->set(Config::audioMaxVolume, p.maxVolumePct);
        });
}

#else

void installAudioConfig() {}

#endif
