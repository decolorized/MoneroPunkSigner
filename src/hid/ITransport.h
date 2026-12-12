// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Транспорт протокола mwlink (протокол 3): целые сообщения туда и обратно.
// Две реализации: Hid (USB HID, MwHid.h) и AudioTransport (звуковой линк
// CPA1, src/audio/AudioTransport.h). MwLink::Wallet работает с любой из них.
//
// Все методы вызываются из одного (фонового) потока, как и Wallet.

#ifndef FEATHER_MWITRANSPORT_H
#define FEATHER_MWITRANSPORT_H

#include <QByteArray>
#include <QString>

#include <atomic>

namespace MwLink {

// Результат приёма.
enum class RecvStatus {
    Ok,
    Timeout,
    Error,       // см. lastError()
    Cancelled,   // выставлен флаг отмены
};

class ITransport
{
public:
    virtual ~ITransport() = default;

    virtual bool isOpen() const = 0;
    virtual void close() = 0;
    virtual QString describe() const = 0;

    // Одно целое сообщение (заголовок протокола 3 + payload + CRC).
    virtual bool send(const QByteArray &msg) = 0;
    // Принять одно сообщение целиком. Проверяет флаг отмены каждые ~250 мс.
    virtual RecvStatus recv(QByteArray *out, int timeoutMs) = 0;
    // Выбросить всё, что уже лежит во входной очереди.
    virtual void drain() = 0;

    // Флаг отмены (не владеем указателем). nullptr — отмена отключена.
    virtual void setCancelFlag(const std::atomic_bool *flag) = 0;

    virtual void setVerbose(bool on) = 0;
    virtual QString lastError() const = 0;

    // Медленный транспорт (звук): таймауты Wallet считаются от последнего
    // прогресса, а не от начала (см. AudioTransport::recv).
    virtual bool isSlow() const { return false; }
};

} // namespace MwLink

#endif // FEATHER_MWITRANSPORT_H
