// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// AudioBackend на Qt Multimedia (Qt 6): QAudioSource + QAudioSink.
// Windows — WASAPI, macOS — CoreAudio, Linux — PulseAudio / PipeWire.
//
// Просим у устройства 48 кГц моно int16. Если не даёт (частая ситуация:
// 44,1 кГц или только стерео / float) — открываем его родной формат и
// пересэмплируем в коде (окно Кайзера, 32 отвода), не полагаясь на ОС.
//
// Объекты Qt Multimedia живут в собственном потоке с циклом событий;
// наружу — только потокобезопасные методы AudioBackend.
//
// macOS: в Info.plist приложения нужен ключ NSMicrophoneUsageDescription,
// иначе система молча отдаёт тишину. Qt >= 6.5: перед start() стоит
// запросить QMicrophonePermission (это делает AudioConnectDialog).

#ifndef FEATHER_MWQTAUDIOBACKEND_H
#define FEATHER_MWQTAUDIOBACKEND_H

#include <QAudioDevice>
#include <QList>
#include <QString>

#include <memory>

#include "AudioBackend.h"

namespace MwAudio {

class QtAudioEngine;

class QtAudioBackend : public AudioBackend
{
public:
    // Пустые QAudioDevice — устройства по умолчанию.
    QtAudioBackend(const QAudioDevice &input, const QAudioDevice &output);
    ~QtAudioBackend() override;

    bool start(QString *error) override;
    void stop() override;
    QString describe() const override;

    quint64 captured() const override;
    quint64 read(quint64 from, std::vector<int16_t> &out) const override;
    quint64 play(const int16_t *x, size_t n, const std::atomic_bool &stop) override;
    float inputLevelDbfs() const override;

    static QList<QAudioDevice> inputs();
    static QList<QAudioDevice> outputs();
    // Похоже на Bluetooth (SBC/AAC, гарнитурный режим 16 кГц ломают линк).
    static bool looksBluetooth(const QString &name);

private:
    std::unique_ptr<QtAudioEngine> m_engine;
};

// Пересэмплирование со скользящим окном (sinc × Кайзер), потоковое.
class Resampler
{
public:
    void setup(double rateIn, double rateOut);
    bool isBypass() const { return m_bypass; }
    void reset();
    // Дописывает результат в out.
    void process(const float *in, size_t n, std::vector<float> &out);

private:
    static constexpr int kHalf = 16;          // отводов с каждой стороны
    static constexpr int kPhases = 512;
    bool   m_bypass = true;
    double m_step = 1.0;                      // входных отсчётов на выходной
    double m_t = kHalf - 1;
    std::vector<float> m_buf;
    std::vector<float> m_table;               // (2*kHalf) * (kPhases + 1)
};

} // namespace MwAudio

#endif // FEATHER_MWQTAUDIOBACKEND_H
