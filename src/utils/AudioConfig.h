// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Связывает настройки звукового линка (MwAudio::AudioPrefs) с Config Feather.
// Без FEATHER_HAVE_AUDIO функция ничего не делает.

#ifndef FEATHER_AUDIOCONFIG_H
#define FEATHER_AUDIOCONFIG_H

// Вызывать до первого использования звука (MainWindow, Settings, мастер).
// Повторные вызовы безопасны.
void installAudioConfig();

#endif // FEATHER_AUDIOCONFIG_H
