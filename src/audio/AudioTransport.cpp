// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "AudioTransport.h"

#include <QDebug>
#include <QElapsedTimer>

#include "AudioLink.h"

namespace MwAudio {

namespace {
constexpr int kSliceMs = 100;          // проверка флага отмены
constexpr int kActivityMs = 3000;      // «устройство недавно отвечало»
constexpr int kExtendMs = 1000;
}

AudioTransport::AudioTransport(AudioLink *link)
    : m_link(link ? link : AudioLink::instance())
{
}

bool AudioTransport::isOpen() const
{
    return m_attached && m_link->isReady();
}

QString AudioTransport::describe() const
{
    return QStringLiteral("ColdPunk over sound (%1)").arg(m_link->describe());
}

bool AudioTransport::send(const QByteArray &msg)
{
    m_lastError.clear();
    if (!isOpen()) {
        m_lastError = m_link->lastError().isEmpty()
            ? QStringLiteral("ColdPunk is not connected over sound")
            : m_link->lastError();
        return false;
    }
    if (m_verbose)
        qDebug() << "[AudioTransport] TX" << msg.size() << "bytes";
    if (!m_link->sendMessage(msg)) {
        m_lastError = QStringLiteral("the sound link is closed");
        return false;
    }
    return true;
}

MwLink::RecvStatus AudioTransport::recv(QByteArray *out, int timeoutMs)
{
    m_lastError.clear();
    QElapsedTimer clock;
    clock.start();
    qint64 deadline = timeoutMs;
    for (;;) {
        if (m_cancel && m_cancel->load())
            return MwLink::RecvStatus::Cancelled;
        const qint64 left = deadline - clock.elapsed();
        const int slice = int(std::max<qint64>(0, std::min<qint64>(kSliceMs, left)));
        const MwLink::RecvStatus st = m_link->takeMessage(out, slice);
        if (st == MwLink::RecvStatus::Ok) {
            if (m_verbose)
                qDebug() << "[AudioTransport] RX" << out->size() << "bytes";
            return st;
        }
        if (st == MwLink::RecvStatus::Error) {
            m_lastError = m_link->lastError().isEmpty()
                ? QStringLiteral("the sound link is closed")
                : m_link->lastError();
            return st;
        }
        if (clock.elapsed() >= deadline) {
            // Короткие опросы (flushPending, pumpEvents) не продлеваем.
            if (timeoutMs >= 1000 && m_link->outstanding() > 0
                && (m_link->busy() || m_link->msSinceActivity() < kActivityMs)) {
                deadline = clock.elapsed() + kExtendMs;
                continue;
            }
            return MwLink::RecvStatus::Timeout;
        }
    }
}

void AudioTransport::drain()
{
    m_link->dropMessages();
}

} // namespace MwAudio
