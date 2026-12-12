// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Настройки звукового линка: микрофон, динамик, «Макс. громкость».
//
// Модуль feather_audio не знает про Config Feather: хранение подключает
// приложение через setAudioPrefsStore() (см. src/utils/AudioConfig.cpp).
// Без хранилища настройки живут до выхода из программы.

#ifndef FEATHER_MWAUDIOPREFS_H
#define FEATHER_MWAUDIOPREFS_H

#include <QByteArray>
#include <QString>

#include <functional>

namespace MwAudio {

struct AudioPrefs {
    QByteArray inputId;          // QAudioDevice::id(), пусто — системный по умолчанию
    QByteArray outputId;
    int        maxVolumePct = 70;   // 10..100 шагом 10, 70 % = −9 dBFS (§8.3)
};

AudioPrefs audioPrefs();
void       setAudioPrefs(const AudioPrefs &prefs);   // и сохранить через хранилище

// load — вызывается один раз сейчас; save — при каждом setAudioPrefs().
void setAudioPrefsStore(const std::function<AudioPrefs()> &load,
                        const std::function<void(const AudioPrefs &)> &save);

// Строка прогресса текущей передачи по звуку (§9.1): «Sending: 12 KB of 30 KB»
// или «Receiving: …»; пусто, если сейчас файл не идёт.
QString audioProgressText();
// «12 KB»: < 10 KB — один знак после запятой, иначе целое (§9.1).
QString audioFormatKb(quint32 bytes);

} // namespace MwAudio

#endif // FEATHER_MWAUDIOPREFS_H
