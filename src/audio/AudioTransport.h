// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Транспорт mwlink (ITransport) поверх общего звукового линка
// (AudioLink::instance()). Не владеет линком: close() только отцепляет
// Wallet, сессия и сверенный код остаются для следующих операций.
//
// Таймауты: по звуку 256 КиБ идут минуты, поэтому срок ожидания ответа
// продлевается, пока линк что-то передаёт (busy) или был ответ устройства
// за последние 3 с, а запрос ещё без ответа. Потерю связи ловит сам линк
// (N_LOST, §7.3) — тогда recv() сразу возвращает Error.

#ifndef FEATHER_MWAUDIOTRANSPORT_H
#define FEATHER_MWAUDIOTRANSPORT_H

#include "ITransport.h"

namespace MwAudio {

class AudioLink;

class AudioTransport : public MwLink::ITransport
{
public:
    explicit AudioTransport(AudioLink *link = nullptr);   // nullptr — AudioLink::instance()

    bool isOpen() const override;
    void close() override { m_attached = false; }
    QString describe() const override;

    bool send(const QByteArray &msg) override;
    MwLink::RecvStatus recv(QByteArray *out, int timeoutMs) override;
    void drain() override;

    void setCancelFlag(const std::atomic_bool *flag) override { m_cancel = flag; }
    void setVerbose(bool on) override { m_verbose = on; }
    QString lastError() const override { return m_lastError; }
    bool isSlow() const override { return true; }

private:
    AudioLink *m_link;
    bool m_attached = true;
    bool m_verbose = false;
    const std::atomic_bool *m_cancel = nullptr;
    QString m_lastError;
};

} // namespace MwAudio

#endif // FEATHER_MWAUDIOTRANSPORT_H
