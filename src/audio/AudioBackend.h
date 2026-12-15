// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Звук для линка CPA1: непрерывная запись микрофона в кольцевой буфер и
// блокирующее воспроизведение пачки. Всё в отсчётах 48 кГц, моно, int16
// (audio_link.md §2.2), пересэмплирование и формат устройства — забота
// реализации.
//
// Реализации: QtAudioBackend (Qt Multimedia: WASAPI на Windows, CoreAudio
// на macOS, PulseAudio/PipeWire на Linux) и тестовый SimBackend
// (tests/test_audio_link.cpp: устройство из прошивки за моделью канала).
//
// Методы, кроме start()/stop(), потокобезопасны: их зовёт поток AudioLink.

#ifndef FEATHER_MWAUDIOBACKEND_H
#define FEATHER_MWAUDIOBACKEND_H

#include <QString>
#include <QtGlobal>

#include <atomic>
#include <cstdint>
#include <vector>

namespace MwAudio {

constexpr int kSampleRate = 48000;

class AudioBackend
{
public:
    virtual ~AudioBackend() = default;

    virtual bool start(QString *error) = 0;
    virtual void stop() = 0;
    // «вход: …, выход: …» для интерфейса и журнала.
    virtual QString describe() const = 0;

    // Сколько отсчётов записано с начала (абсолютный счётчик).
    virtual quint64 captured() const = 0;
    // Отсчёты [from, captured()) в out. Если часть уже вытеснена из кольца,
    // копирует с самого старого и возвращает его индекс (>= from).
    virtual quint64 read(quint64 from, std::vector<int16_t> &out) const = 0;

    // Проигрывает x и возвращается, когда пачка отзвучала (плюс задержка
    // вывода и 50 мс, §7.3). Вход НЕ глушится и не содержит точных нулей.
    // Возвращает индекс записи, с которого можно слушать ответ: отсчёт
    // начала воспроизведения + n (ответ раньше конца нашей пачки не
    // начнётся; хвост своего эха приёмник узнаёт и пропускает).
    // stop == true прерывает ожидание.
    virtual quint64 play(const int16_t *x, size_t n, const std::atomic_bool &stop) = 0;

    // Уровень входа за последние ~100 мс, dBFS (индикатор уровня).
    virtual float inputLevelDbfs() const { return -100.0f; }
};

} // namespace MwAudio

#endif // FEATHER_MWAUDIOBACKEND_H
