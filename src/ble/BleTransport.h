// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Транспорт mwlink (ITransport) поверх общего Bluetooth-линка
// (BleLink::instance()). Не владеет линком: close() только отцепляет
// Wallet, сессия и введённый код остаются для следующих операций.
//
// Таймауты: срок ожидания ответа продлевается, пока линк что-то передаёт
// (busy) или устройство отвечало за последние 3 с, а запрос ещё без ответа
// (ожидание кнопки на устройстве, PUT/GET по 300 КБ на MTU 23). Обрыв ловит
// сам линк — тогда recv() сразу возвращает Error.

#ifndef FEATHER_MWBLETRANSPORT_H
#define FEATHER_MWBLETRANSPORT_H

#include "ITransport.h"

namespace MwBle {

class BleLink;

class BleTransport : public MwLink::ITransport
{
public:
    explicit BleTransport(BleLink *link = nullptr);   // nullptr — BleLink::instance()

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
    BleLink *m_link;
    bool m_attached = true;
    bool m_verbose = false;
    const std::atomic_bool *m_cancel = nullptr;
    QString m_lastError;
};

} // namespace MwBle

#endif // FEATHER_MWBLETRANSPORT_H
